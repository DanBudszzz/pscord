// PSCord - Direct-call integration tests against a scripted Discord gateway.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "dc/client.hpp"
#include "dc/net/websocket.hpp"
#include "third_party/yyjson/yyjson.h"
#include "voice/bg_client.hpp"
#include "voice/engine.hpp"

#include <algorithm>
#include <mutex>
#include <thread>
#include <gtest/gtest.h>

namespace
{
struct Request
{
    std::string method, path, body;
};
struct VoiceState
{
    std::string guild, channel;
    bool null_guild, null_channel, mute, deaf;
};
std::vector<Request> requests;
std::vector<VoiceState> states;
std::vector<voice::JoinInfo> starts;
bool ringable;
int ring_status, stops, daemon_joins;
std::vector<std::pair<int, std::string>> watch_commands;
std::mutex media_lock;
std::vector<dc::stream::WatchTarget> assignments;

bool wait_for_picture(std::uint8_t sample)
{
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    do
    {
        const auto frame = dc::stream::WatchSession::instance().snapshot().frame;
        if (frame && frame->rgba.front() == sample)
            return true;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

int posts(const std::string &path)
{
    return static_cast<int>(std::count_if(requests.begin(), requests.end(), [&](const Request &r)
                                          { return r.method == "POST" && r.path == path; }));
}
} // namespace

namespace dc::stream
{
std::string run_watch_media(const WatchTarget &target, const WatchCallbacks &callbacks)
{
    using namespace std::chrono_literals;
    {
        std::lock_guard hold(media_lock);
        assignments.push_back(target);
    }
    const auto sample = target.token == "new-test-key" ? std::uint8_t(83) : std::uint8_t(24);
    callbacks.picture({2, 1, std::vector<std::uint8_t>(8, sample)});
    while (callbacks.current())
        std::this_thread::sleep_for(1ms);
    callbacks.picture({2, 1, std::vector<std::uint8_t>(8, 255)}); // Cancelled work cannot repaint.
    return {};
}
} // namespace dc::stream

namespace dc::net
{
TlsStream::~TlsStream() = default;
bool WebSocket::send_text(const std::string &text)
{
    yyjson_doc *doc = yyjson_read(text.data(), text.size(), 0);
    EXPECT_NE(doc, nullptr);
    auto *root = yyjson_doc_get_root(doc);
    const auto op = yyjson_get_int(yyjson_obj_get(root, "op"));
    if (op == 4)
    {
        auto *d = yyjson_obj_get(root, "d");
        auto *g = yyjson_obj_get(d, "guild_id"), *c = yyjson_obj_get(d, "channel_id");
        states.push_back({yyjson_is_str(g) ? yyjson_get_str(g) : "",
                          yyjson_is_str(c) ? yyjson_get_str(c) : "", yyjson_is_null(g),
                          yyjson_is_null(c), yyjson_get_bool(yyjson_obj_get(d, "self_mute")),
                          yyjson_get_bool(yyjson_obj_get(d, "self_deaf"))});
    }
    if (op == 19 || op == 20)
    {
        const char *key = yyjson_get_str(yyjson_obj_get(yyjson_obj_get(root, "d"), "stream_key"));
        EXPECT_NE(key, nullptr);
        watch_commands.emplace_back(int(op), key ? key : "");
    }
    yyjson_doc_free(doc);
    return true;
}
Response request(const std::string &method, const std::string &url, const Headers &,
                 const std::string &body)
{
    const auto start = url.find("/channels/");
    if (start == std::string::npos)
    {
        ADD_FAILURE() << "Unexpected non-channel request";
        return {404, {}, {}};
    }
    const std::string path = url.substr(start);
    requests.push_back({method, path, body});
    if (path.ends_with("/call"))
        return {200, ringable ? R"({"ringable":true})" : R"({"ringable":false})", {}};
    if (path.ends_with("/ring"))
        return {ring_status, {}, {}};
    return {204, {}, {}};
}
} // namespace dc::net

extern "C" int sceKernelSendNotificationRequest(int, void *, size_t, int)
{
    return 0;
}
namespace voice
{
struct Engine::Impl
{
};
Engine::Engine() = default;
Engine::~Engine() = default;
Engine &Engine::instance()
{
    static Engine engine;
    return engine;
}
void Engine::start(const JoinInfo &i)
{
    starts.push_back(i);
}
void Engine::stop()
{
    ++stops;
}
void Engine::set_muted(bool)
{
}
void Engine::set_deafened(bool)
{
}
void Engine::set_master_gain(float)
{
}
namespace bg
{
bool available()
{
    return false;
}
bool ensure_running(const std::string &, std::string *)
{
#ifdef PSCORD_FOREGROUND_ONLY
    ADD_FAILURE() << "Foreground voice must not try to start a background service";
#endif
    return false;
}
bool join(const JoinInfo &, bool, std::string *)
{
    ++daemon_joins;
    return false;
}
bool leave(std::string *)
{
    return true;
}
bool set_muted(bool, std::string *)
{
    return true;
}
bool set_deafened(bool, std::string *)
{
    return true;
}
bool set_presence_yield(bool, std::string *)
{
    return true;
}
bool set_stream_auto(bool, std::string *)
{
    return true;
}
std::string status_line()
{
    return {};
}
} // namespace bg
} // namespace voice

namespace dc
{
struct DirectCallFixture : testing::Test
{
    Client client;
    net::WebSocket wire;

    void event(const char *type, const std::string &data)
    {
        auto *doc = yyjson_read(data.data(), data.size(), 0);
        ASSERT_NE(doc, nullptr);
        client.handle_dispatch(type, yyjson_doc_get_root(doc));
        yyjson_doc_free(doc);
    }
    void flush()
    {
        client.process_commands();
    }
    void SetUp() override
    {
        stream::WatchSession::instance().close();
        {
            std::lock_guard hold(media_lock);
            assignments.clear();
        }
        watch_commands.clear();
        requests.clear();
        states.clear();
        starts.clear();
        stops = daemon_joins = 0;
        ringable = true;
        ring_status = 204;
        client.gateway_ = &wire;
        event(
            "READY",
            R"({"user":{"id":"1","username":"Me"},"users":[{"id":"3","username":"B"}],"private_channels":[{"id":"10","type":1,"recipients":[{"id":"2","username":"A"}]},{"id":"11","type":1,"recipient_ids":["3"]},{"id":"12","type":3}]})");
        flush();
        requests.clear();
        states.clear();
    }
    void TearDown() override
    {
        client.stop_watching();
        flush();
    }
    Snapshot view()
    {
        Snapshot s;
        EXPECT_TRUE(client.snapshot_if_newer(0, s));
        return s;
    }
    bool offered(const std::string &id)
    {
        for (const auto &g : view().guilds)
            for (const auto &c : g.channels)
                if (c.id == id)
                    return c.call.incoming();
        return false;
    }
    void incoming()
    {
        event(
            "CALL_CREATE",
            R"({"channel_id":"10","message_id":"100","ringing":["1"],"voice_states":[{"user_id":"2","channel_id":"10"}]})");
    }
    void outgoing()
    {
        client.call_dm("10");
        flush();
    }
    void created()
    {
        event(
            "CALL_CREATE",
            R"({"channel_id":"10","message_id":"100","ringing":[],"voice_states":[{"user_id":"1","channel_id":"10"}]})");
    }
    void server(const std::string &id)
    {
        event("VOICE_SERVER_UPDATE",
              "{\"guild_id\":null,\"channel_id\":\"" + id +
                  "\",\"token\":\"fixture\",\"endpoint\":\"voice.invalid\"}");
    }
    void self(const std::string &id)
    {
        event("VOICE_STATE_UPDATE", "{\"user_id\":\"1\",\"guild_id\":null,\"channel_id\":\"" + id +
                                        "\",\"session_id\":\"sample-session\"}");
    }
    void timeout()
    {
        client.dm_answer_by_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        client.voice_watchdog();
    }
    void check_viewer()
    {
        client.watch_watchdog();
    }
    void viewer_timeout()
    {
        client.watch_deadline_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        check_viewer();
    }
    bool waiting_for_answer() const
    {
        return client.dm_answer_by_ != std::chrono::steady_clock::time_point{};
    }
    void add_phone_rooms()
    {
        client.update(
            [](Snapshot &s)
            {
                Guild g;
                g.id = "80";
                Channel voice;
                voice.id = "81";
                voice.type = 2;
                g.channels.push_back(voice);
                Channel text;
                text.id = "82";
                text.type = 0;
                g.channels.push_back(text);
                s.guilds.push_back(g);
            });
    }
    PhoneVoiceIntent phone_join(const std::shared_ptr<std::atomic<bool>> &lease)
    {
        const auto s = view();
        PhoneVoiceIntent cmd;
        cmd.op = PhoneVoiceOp::join;
        cmd.account = s.me_id;
        cmd.generation = s.session_generation;
        cmd.guild = "80";
        cmd.channel = "81";
        cmd.lease = lease;
        return cmd;
    }
};

TEST_F(DirectCallFixture, PhoneJoinNeedsVisibleOrdinaryRoomAndCurrentPairingAtExecution)
{
    add_phone_rooms();
    auto lease = std::make_shared<std::atomic<bool>>(true);
    auto cmd = phone_join(lease);
    client.request_phone_voice(cmd);
    lease->store(false);
    flush();
    EXPECT_TRUE(states.empty());
    lease = std::make_shared<std::atomic<bool>>(true);
    cmd.lease = lease;
    cmd.channel = "82";
    client.request_phone_voice(cmd);
    flush();
    EXPECT_TRUE(states.empty());
    cmd.channel = "81";
    client.request_phone_voice(cmd);
    flush();
    ASSERT_EQ(states.size(), 1u);
    EXPECT_EQ(states.back().channel, "81");
}

TEST_F(DirectCallFixture, PhoneCommandsCannotActOnNewSessionOrDifferentCall)
{
    add_phone_rooms();
    auto lease = std::make_shared<std::atomic<bool>>(true);
    auto cmd = phone_join(lease);
    client.request_phone_voice(cmd);
    event("READY", R"({"user":{"id":"1","username":"Me"}})");
    add_phone_rooms();
    flush();
    EXPECT_NE(view().session_generation, cmd.generation);
    EXPECT_TRUE(states.empty());
    client.join_voice("80", "81");
    flush();
    ASSERT_EQ(states.size(), 1u);
    cmd = phone_join(lease);
    cmd.op = PhoneVoiceOp::leave;
    cmd.expected_call = "previous";
    client.request_phone_voice(cmd);
    flush();
    EXPECT_EQ(view().voice_channel_id, "81");
    cmd.expected_call = "81";
    client.request_phone_voice(cmd);
    lease.reset();
    flush();
    EXPECT_EQ(view().voice_channel_id, "81");
}

TEST_F(DirectCallFixture, DialRingsOnlySelectedPeerOnceAfterCallExists)
{
    outgoing();
    outgoing();
    ASSERT_EQ(states.size(), 1u);
    EXPECT_TRUE(states[0].null_guild);
    EXPECT_EQ(states[0].channel, "10");
    EXPECT_EQ(posts("/channels/10/call/ring"), 0);
    created();
    created();
    ASSERT_EQ(posts("/channels/10/call/ring"), 1);
    EXPECT_EQ(requests.back().body, R"({"recipients":["2"]})");
}
TEST_F(DirectCallFixture, DecliningAndRepeatedInvitesNeverOpenTheMic)
{
    incoming();
    EXPECT_TRUE(offered("10"));
    client.respond_to_call("10", "100", false);
    flush();
    incoming();
    EXPECT_FALSE(offered("10"));
    EXPECT_EQ(posts("/channels/10/call/stop-ringing"), 1);
    EXPECT_EQ(requests.back().body, "{}");
    EXPECT_TRUE(states.empty());
    EXPECT_TRUE(starts.empty());
    event("CALL_DELETE", R"({"channel_id":"10"})");
    incoming();
    EXPECT_TRUE(offered("10"));
}
TEST_F(DirectCallFixture, AnswerMatchesCallIdentityAndAcceptsServerFirst)
{
    incoming();
    client.respond_to_call("10", "old", true);
    flush();
    EXPECT_TRUE(states.empty());
    client.respond_to_call("10", "100", true);
    flush();
    ASSERT_EQ(states.size(), 1u);
    server("11");
    self("11");
    EXPECT_TRUE(starts.empty());
    EXPECT_EQ(view().voice_channel_id, "10");
    server("10");
    EXPECT_TRUE(starts.empty());
    self("10");
    self("10");
    ASSERT_EQ(starts.size(), 1u);
    EXPECT_EQ(starts[0].server_id, "10");
    EXPECT_EQ(starts[0].channel_id, "10");
    EXPECT_EQ(posts("/channels/10/call/ring"), 0);
    EXPECT_EQ(daemon_joins, 0);
}
TEST_F(DirectCallFixture, SelfFirstMuteAndHangUpUseNullGuild)
{
    outgoing();
    self("10");
    server("10");
    ASSERT_EQ(starts.size(), 1u);
    client.set_voice_flags(true, true);
    flush();
    EXPECT_TRUE(states.back().null_guild);
    EXPECT_TRUE(states.back().mute);
    EXPECT_TRUE(states.back().deaf);
    client.leave_voice();
    flush();
    EXPECT_TRUE(states.back().null_guild);
    EXPECT_TRUE(states.back().null_channel);
    EXPECT_TRUE(view().voice_channel_id.empty());
    created();
    server("10");
    self("10");
    EXPECT_EQ(starts.size(), 1u);
    EXPECT_EQ(posts("/channels/10/call/ring"), 0);
}
TEST_F(DirectCallFixture, LateServerFromPreviousDmCannotStartNewCall)
{
    outgoing();
    client.leave_voice();
    flush();
    client.call_dm("11");
    flush();
    self("11");
    server("10");
    EXPECT_TRUE(starts.empty());
    server("11");
    ASSERT_EQ(starts.size(), 1u);
    EXPECT_EQ(starts[0].server_id, "11");
    event("CALL_CREATE", R"({"channel_id":"11","message_id":"101","ringing":[]})");
    ASSERT_EQ(posts("/channels/11/call/ring"), 1);
    EXPECT_EQ(requests.back().body, R"({"recipients":["3"]})");
}
TEST_F(DirectCallFixture, DoesNotDialGroupsUnknownDmsOrIneligibleUsers)
{
    client.call_dm("12");
    client.call_dm("unknown");
    flush();
    EXPECT_TRUE(requests.empty());
    ringable = false;
    outgoing();
    EXPECT_TRUE(states.empty());
    EXPECT_EQ(posts("/channels/10/call/ring"), 0);
}
TEST_F(DirectCallFixture, NoAnswerOrRejectedRingReleasesVoice)
{
    outgoing();
    created();
    timeout();
    EXPECT_TRUE(view().voice_channel_id.empty());
    event("CALL_DELETE", R"({"channel_id":"10"})");
    ring_status = 403;
    outgoing();
    created();
    EXPECT_TRUE(view().voice_channel_id.empty());
    EXPECT_TRUE(states.back().null_channel);
}
TEST_F(DirectCallFixture, RemoteHangupClearsAnAnsweredCall)
{
    incoming();
    client.respond_to_call("10", "100", true);
    flush();
    self("10");
    server("10");
    ASSERT_EQ(starts.size(), 1u);
    const int before = stops;
    event("CALL_DELETE", R"({"channel_id":"10"})");
    EXPECT_GT(stops, before);
    EXPECT_TRUE(view().voice_channel_id.empty());
}
TEST_F(DirectCallFixture, NewlyOpenedDmCanReceiveAndWithdrawAnInvitation)
{
    event("CHANNEL_CREATE", R"({"id":"19","type":1,"recipients":[{"id":"9","username":"C"}]})");
    event("CALL_CREATE", R"({"channel_id":"19","message_id":"190","ringing":["1"]})");
    EXPECT_TRUE(offered("19"));
    event("CALL_UPDATE", R"({"channel_id":"19","message_id":"190","ringing":[]})");
    client.respond_to_call("19", "190", true);
    flush();
    EXPECT_FALSE(offered("19"));
    EXPECT_TRUE(states.empty());
}
TEST_F(DirectCallFixture, GuildVoiceStillRoutesByGuildAndIgnoresPrivateServerEvents)
{
    client.join_voice("80", "81");
    flush();
    self("10");
    server("10");
    ASSERT_EQ(states.size(), 1u);
    EXPECT_EQ(states[0].guild, "80");
    EXPECT_TRUE(starts.empty());
    event("VOICE_STATE_UPDATE",
          R"({"guild_id":"80","channel_id":"81","user_id":"1","session_id":"gs"})");
    event("VOICE_SERVER_UPDATE",
          R"({"guild_id":"80","endpoint":"guild.invalid","token":"fixture"})");
    ASSERT_EQ(starts.size(), 1u);
    EXPECT_EQ(starts.back().server_id, "80");
}

TEST_F(DirectCallFixture, SameGuildMoveNeedsAFreshServerAssignment)
{
    client.join_voice("80", "81");
    flush();
    event("VOICE_SERVER_UPDATE", R"({"guild_id":"80","endpoint":"guild.invalid","token":"first"})");
    event("VOICE_STATE_UPDATE",
          R"({"guild_id":"80","channel_id":"81","user_id":"1","session_id":"gs"})");
    ASSERT_EQ(starts.size(), 1u);

    client.join_voice("80", "82");
    flush();
    event("VOICE_STATE_UPDATE",
          R"({"guild_id":"80","channel_id":"82","user_id":"1","session_id":"gs"})");
    ASSERT_EQ(starts.size(), 1u) << "The old token is for room 81, not room 82";
    event("VOICE_SERVER_UPDATE",
          R"({"guild_id":"80","endpoint":"guild.invalid","token":"second"})");
    ASSERT_EQ(starts.size(), 2u);
    EXPECT_EQ(starts.back().channel_id, "82");
    EXPECT_EQ(starts.back().token, "second");
}

TEST_F(DirectCallFixture, WatchingDmRequiresStreamingPeerAndBothMatchingAssignments)
{
    using Phase = stream::WatchPhase;
    outgoing();
    self("10");
    server("10");
    client.watch_stream("2");
    flush();
    EXPECT_TRUE(watch_commands.empty());
    event("VOICE_STATE_UPDATE", R"({"channel_id":"10","user_id":"2","self_stream":true})");
    client.watch_stream("1");
    client.watch_stream("3");
    client.watch_stream("2");
    flush();
    ASSERT_EQ(watch_commands.size(), 1u);
    EXPECT_EQ(watch_commands[0], (std::pair<int, std::string>{20, "call:10:2"}));
    EXPECT_EQ(client.watched_stream().phase, Phase::waiting);
    event("STREAM_SERVER_UPDATE",
          R"({"stream_key":"call:10:2","endpoint":"first.discord.media","token":"test-key"})");
    event("STREAM_CREATE",
          R"({"stream_key":"call:10:3","rtc_server_id":"700","rtc_channel_id":"702"})");
    EXPECT_FALSE(client.watched_stream().frame);
    event("STREAM_CREATE",
          R"({"stream_key":"call:10:2","rtc_server_id":"701","rtc_channel_id":"702"})");
    ASSERT_TRUE(wait_for_picture(24));
    ASSERT_EQ(starts.size(), 1u);
    EXPECT_EQ(client.watched_stream().phase, Phase::playing);
    {
        std::lock_guard hold(media_lock);
        ASSERT_EQ(assignments.size(), 1u);
        EXPECT_EQ(assignments.front().publisher, "2");
        EXPECT_EQ(assignments.front().rtc_server, "701");
        EXPECT_EQ(assignments.front().session, "sample-session");
    }
    event("STREAM_DELETE", R"({"stream_key":"call:10:2","reason":"stream_ended"})");
    EXPECT_EQ(client.watched_stream().phase, Phase::ended);
    EXPECT_FALSE(client.watched_stream().frame);
    EXPECT_EQ(view().voice_channel_id, "10");
    EXPECT_EQ(watch_commands.size(), 1u);
}

TEST_F(DirectCallFixture, GuildWatchReassignsAndStopsWithoutLeavingTheCall)
{
    using Phase = stream::WatchPhase;
    add_phone_rooms();
    client.join_voice("80", "81");
    flush();
    event("VOICE_STATE_UPDATE",
          R"({"guild_id":"80","channel_id":"81","user_id":"1","session_id":"guild-session"})");
    event("VOICE_SERVER_UPDATE",
          R"({"guild_id":"80","endpoint":"voice.invalid","token":"voice-key"})");
    event("VOICE_STATE_UPDATE",
          R"({"guild_id":"80","channel_id":"81","user_id":"7","self_stream":true})");
    client.watch_stream("7");
    flush();
    ASSERT_EQ(watch_commands.size(), 1u);
    EXPECT_EQ(watch_commands[0], (std::pair<int, std::string>{20, "guild:80:81:7"}));
    event("STREAM_CREATE",
          R"({"stream_key":"guild:80:81:7","rtc_server_id":"901","rtc_channel_id":"902"})");
    event("STREAM_SERVER_UPDATE",
          R"({"stream_key":"guild:80:81:7","endpoint":"first.discord.media","token":"test-key"})");
    ASSERT_TRUE(wait_for_picture(24));
    event("STREAM_SERVER_UPDATE", R"({"stream_key":"guild:80:81:7","endpoint":null})");
    EXPECT_EQ(client.watched_stream().phase, Phase::waiting);
    EXPECT_FALSE(client.watched_stream().frame);
    event("STREAM_SERVER_UPDATE",
          R"({"stream_key":"guild:80:81:7","endpoint":"second.discord.media"})");
    EXPECT_EQ(client.watched_stream().phase, Phase::waiting);
    event(
        "STREAM_SERVER_UPDATE",
        R"({"stream_key":"guild:80:81:7","endpoint":"second.discord.media","token":"new-test-key"})");
    ASSERT_TRUE(wait_for_picture(83));
    client.stop_watching();
    flush();
    event("STREAM_SERVER_UPDATE",
          R"({"stream_key":"guild:80:81:7","endpoint":"first.discord.media","token":"test-key"})");
    EXPECT_EQ(client.watched_stream().phase, Phase::idle);
    EXPECT_FALSE(client.watched_stream().frame);
    EXPECT_EQ(view().voice_channel_id, "81");
    EXPECT_EQ(starts.size(), 1u);
    ASSERT_EQ(watch_commands.size(), 2u);
    EXPECT_EQ(watch_commands[1], (std::pair<int, std::string>{19, "guild:80:81:7"}));
}

TEST_F(DirectCallFixture, WatchingTimesOutOrEndsWhenThePeerStopsStreaming)
{
    using Phase = stream::WatchPhase;
    outgoing();
    self("10");
    server("10");
    event("VOICE_STATE_UPDATE", R"({"channel_id":"10","user_id":"2","self_stream":true})");
    client.watch_stream("2");
    flush();
    viewer_timeout();
    EXPECT_EQ(client.watched_stream().phase, Phase::failed);
    EXPECT_FALSE(client.watched_stream().frame);
    client.watch_stream("2");
    flush();
    event("VOICE_STATE_UPDATE", R"({"channel_id":"10","user_id":"2","self_stream":false})");
    check_viewer();
    EXPECT_EQ(client.watched_stream().phase, Phase::ended);
    EXPECT_EQ(view().voice_channel_id, "10");
}

TEST_F(DirectCallFixture, GuildServerWithdrawalWaitsForACompleteReplacement)
{
    client.join_voice("80", "81");
    flush();
    event("VOICE_STATE_UPDATE",
          R"({"guild_id":"80","channel_id":"81","user_id":"1","session_id":"gs"})");
    event("VOICE_SERVER_UPDATE", R"({"guild_id":"80","endpoint":"old.invalid","token":"old"})");
    ASSERT_EQ(starts.size(), 1u);

    const int before = stops;
    event("VOICE_SERVER_UPDATE", R"({"guild_id":"80","endpoint":null,"token":"pending"})");
    EXPECT_EQ(stops, before + 1);
    EXPECT_EQ(view().voice_channel_id, "81");
    EXPECT_EQ(starts.size(), 1u) << "A null endpoint is not an assignment";
    event("VOICE_SERVER_UPDATE", R"({"guild_id":"80","endpoint":"new.invalid"})");
    ASSERT_EQ(starts.size(), 1u) << "Incomplete updates must not be combined";
    event("VOICE_SERVER_UPDATE", R"({"guild_id":"80","endpoint":"new.invalid","token":"new"})");
    ASSERT_EQ(starts.size(), 2u);
    EXPECT_EQ(starts.back().endpoint, "new.invalid");
    EXPECT_EQ(starts.back().token, "new");
    EXPECT_EQ(starts.back().session_id, "gs");
}

TEST_F(DirectCallFixture, IncompletePrivateAssignmentDoesNotDropAnAnsweredCall)
{
    incoming();
    client.respond_to_call("10", "100", true);
    flush();
    self("10");
    server("10");
    ASSERT_EQ(starts.size(), 1u);

    const int before = stops;
    event("VOICE_SERVER_UPDATE", R"({"channel_id":"10","endpoint":"other.invalid"})");
    event("VOICE_SERVER_UPDATE", R"({"channel_id":"10","token":"incomplete"})");
    server("10");
    EXPECT_EQ(stops, before);
    EXPECT_EQ(starts.size(), 1u);
    EXPECT_EQ(view().voice_channel_id, "10");
}

TEST_F(DirectCallFixture, AnswerCanArriveAfterRingingStops)
{
    outgoing();
    created();
    event("CALL_UPDATE", R"({"channel_id":"10","message_id":"100","ringing":["2"]})");
    event("CALL_UPDATE", R"({"channel_id":"10","message_id":"100","ringing":[]})");
    EXPECT_TRUE(waiting_for_answer());
    event("VOICE_STATE_UPDATE", R"({"channel_id":"10","user_id":"2","session_id":"peer"})");
    EXPECT_FALSE(waiting_for_answer());
    EXPECT_EQ(view().voice_channel_id, "10");
    event("VOICE_STATE_UPDATE", R"({"channel_id":null,"user_id":"2","session_id":"peer"})");
    EXPECT_TRUE(view().voice_channel_id.empty());
    EXPECT_TRUE(states.back().null_channel);
}
TEST_F(DirectCallFixture, AnsweringDuringGuildVoiceExplicitlyLeavesTheOldChannel)
{
    client.join_voice("80", "81");
    flush();
    incoming();
    EXPECT_EQ(view().voice_channel_id, "81");
    client.respond_to_call("10", "100", true);
    flush();
    ASSERT_EQ(states.size(), 3u);
    EXPECT_EQ(states[1].guild, "80");
    EXPECT_TRUE(states[1].null_channel);
    EXPECT_TRUE(states[2].null_guild);
    EXPECT_EQ(states[2].channel, "10");
    EXPECT_EQ(posts("/channels/10/call/ring"), 0);
}
TEST_F(DirectCallFixture, JoiningAnExistingCallNeverRingsThePeerAgain)
{
    event(
        "CALL_CREATE",
        R"({"channel_id":"10","message_id":"100","ringing":[],"voice_states":[{"channel_id":"10","user_id":"2"}]})");
    outgoing();
    self("10");
    server("10");
    ASSERT_EQ(starts.size(), 1u);
    EXPECT_TRUE(requests.empty());
    EXPECT_FALSE(waiting_for_answer());
}
} // namespace dc
