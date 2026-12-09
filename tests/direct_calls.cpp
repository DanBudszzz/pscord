// PSCord - Direct-call integration tests against a scripted Discord gateway.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "dc/client.hpp"
#include "dc/net/websocket.hpp"
#include "third_party/yyjson/yyjson.h"
#include "voice/bg_client.hpp"
#include "voice/engine.hpp"

#include <algorithm>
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

int posts(const std::string &path)
{
    return static_cast<int>(std::count_if(requests.begin(), requests.end(), [&](const Request &r)
                                          { return r.method == "POST" && r.path == path; }));
}
} // namespace

namespace dc::net
{
TlsStream::~TlsStream() = default;
bool WebSocket::send_text(const std::string &text)
{
    yyjson_doc *doc = yyjson_read(text.data(), text.size(), 0);
    EXPECT_NE(doc, nullptr);
    auto *root = yyjson_doc_get_root(doc);
    if (yyjson_get_int(yyjson_obj_get(root, "op")) == 4)
    {
        auto *d = yyjson_obj_get(root, "d");
        auto *g = yyjson_obj_get(d, "guild_id"), *c = yyjson_obj_get(d, "channel_id");
        states.push_back({yyjson_is_str(g) ? yyjson_get_str(g) : "",
                          yyjson_is_str(c) ? yyjson_get_str(c) : "", yyjson_is_null(g),
                          yyjson_is_null(c), yyjson_get_bool(yyjson_obj_get(d, "self_mute")),
                          yyjson_get_bool(yyjson_obj_get(d, "self_deaf"))});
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
