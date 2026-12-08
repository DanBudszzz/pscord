// ps5-discord - Presence-only gateway session for the background daemon.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "dc/presence_gateway.hpp"

#include "dc/net/websocket.hpp"
#include "dc/presence.hpp"
#include "dc/stream_policy.hpp"
#include "voice/engine.hpp"

#include "stream/stream_diagnostics.hpp"
#include "dc/stream_route.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace dc::presence
{
namespace
{

using Clock = std::chrono::steady_clock;
using json = nlohmann::json;
namespace diag = dc::stream::diag;

constexpr const char *kGateway = "wss://gateway.discord.gg/?v=9&encoding=json";
constexpr const char *kUserAgent = "PSCord";
constexpr int kPollMs = 5000;     // how often the running title is re-read
constexpr int kRefreshMs = 20000; // re-send even when nothing changed
constexpr int kIdleMs = 2000;     // wait between checks while the app is alive
constexpr int kSessionWaitMs = 3000;
constexpr int kMaxBackoffS = 60;

std::string json_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

// The frames this session reads are Discord's own: the first "op" key is the
// top-level one, whatever order the JSON writer chose.
int frame_op(const std::string &frame)
{
    const auto at = frame.find("\"op\":");
    return at == std::string::npos ? -1 : std::atoi(frame.c_str() + at + 5);
}

int frame_sequence(const std::string &frame)
{
    const auto at = frame.find("\"s\":");
    if (at == std::string::npos)
    {
        return -1;
    }
    return std::atoi(frame.c_str() + at + 4);
}

int heartbeat_interval(const std::string &frame)
{
    const auto at = frame.find("\"heartbeat_interval\":");
    const int value = at == std::string::npos ? 0 : std::atoi(frame.c_str() + at + 21);
    return value > 0 ? value : 41250;
}

std::string identify_frame(const std::string &token)
{
    return "{\"op\":2,\"d\":{\"token\":\"" + json_escape(token) +
           "\",\"properties\":{\"os\":\"PS5\",\"browser\":\"PSCord\",\"device\":\"PSCord\"},"
           "\"presence\":{\"status\":\"online\",\"since\":0,\"activities\":[],\"afk\":false},"
           "\"compress\":false,\"client_state\":{\"guild_versions\":{}}}}";
}

// ---- Go Live --------------------------------------------------------------

// Cross-thread state: the daemon's control loop writes it, the gateway thread
// reads it. Per-connection values (stream key, endpoint) stay local to the
// session loop because only that thread sees the dispatches that set them.
struct StreamState
{
    std::mutex mu;
    std::string guild_id;
    std::string channel_id;
    // The voice connection's own session id: the stream voice websocket must
    // identify with it so Discord ties the video to the call we are in.
    std::string voice_session;
    std::string user_id;
    dc::stream::Options options;
    bool want_start = false;
    bool auto_start = false;
    int preset = 0;
    unsigned viewers = 0;
    std::string gateway_error;
    diag::Ticket trace = 0;
};

StreamState g_stream;

// Both console and phone controls eventually set these knobs. Keep one report
// through automatic retries; a fresh off -> on edge gets a new ticket/file.
void sync_trace_locked()
{
    if (g_stream.auto_start || g_stream.want_start)
    {
        if (!g_stream.trace)
            g_stream.trace = diag::journal().begin(
                g_stream.options, !g_stream.channel_id.empty() && !g_stream.voice_session.empty(),
                g_stream.auto_start);
    }
    else if (g_stream.trace)
    {
        diag::journal().end(g_stream.trace, diag::Stage::stopped);
        g_stream.trace = 0;
    }
}

diag::Ticket trace_ticket()
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    return g_stream.trace;
}
std::mutex g_rejoin_mu;
std::function<void(const VoiceRejoin &)> g_rejoin;

// ---- Voice control --------------------------------------------------------
//
// One slot, not a queue: a second tap from the phone supersedes the first, and
// a stale command applied minutes later would move the call somewhere the
// player never meant to go. `g_voice_command_seq` lets the gateway thread take
// each command exactly once.
constexpr std::int64_t kVoiceCommandTtlMs = 10000;
// The app polls REMOTE every few hundred milliseconds while it runs. If it has
// not taken a join or leave after that long it is too old a build to have the
// remote, and leaving the button dead is worse than moving the call here.
constexpr std::int64_t kAppRelayGraceMs = 3500;
std::mutex g_voice_command_mu;
VoiceCommand g_voice_command;
unsigned g_voice_command_seq = 0;
std::int64_t g_voice_command_at_ms = 0;
// A command older than the TTL is dead. It matters when the app is open with a
// build that does not poll REMOTE: the daemon must not act on the tap minutes
// later, the moment the app closes.
std::atomic<VoiceOwner> g_voice_owner{VoiceOwner::nobody};
std::atomic<bool> g_app_present{false};
// app_running() regardless of the yield flag. Stopping a stream has to reach
// the app even after it has handed voice over, or it would never take voice
// back and the call would stay silent.
std::atomic<bool> g_app_alive{false};
std::mutex g_self_mu;
VoiceSelf g_self_flags;

// ---- Server and channel directory -----------------------------------------
//
// READY/GUILD_CREATE carry the channels and the voice states of every guild
// for a user account, so the phone browser can reuse what presence already
// receives. Only the gateway thread writes; the LAN HTTP threads read a copy.

struct DirectoryState
{
    struct Channel
    {
        std::string id;
        std::string name;
        std::string parent;
        int type = 2;
        int position = 0;
    };
    struct Person
    {
        std::string name;
        bool mute = false;
        bool deaf = false;
        bool streaming = false;
    };
    struct Guild
    {
        std::string id;
        std::string name;
        std::map<std::string, Channel> channels;
        std::map<std::string, Person> people;                 // user id -> display
        std::map<std::string, std::set<std::string>> members; // channel id -> user ids
    };

    std::mutex mu;
    bool ready = false;
    std::string self_id;
    std::string self_name;
    std::string current_guild;
    std::string current_channel;
    std::map<std::string, Guild> guilds;
    // user id -> (guild id, channel id); avoids scanning every channel for the
    // common case, a user moving between voice channels.
    std::map<std::string, std::pair<std::string, std::string>> placement;
};

DirectoryState g_directory;
std::atomic<std::int64_t> g_directory_until_ms{0};

std::string member_name(const json &voice_state)
{
    if (voice_state.contains("member") && voice_state["member"].is_object())
    {
        const json &member = voice_state["member"];
        if (member.contains("user") && member["user"].is_object())
        {
            const json &user = member["user"];
            for (const char *key : {"global_name", "display_name", "username"})
            {
                if (user.contains(key) && user[key].is_string() &&
                    !user[key].get<std::string>().empty())
                {
                    return user[key].get<std::string>();
                }
            }
        }
        if (member.contains("nick") && member["nick"].is_string())
        {
            return member["nick"].get<std::string>();
        }
    }
    return {};
}

// Discord sends null for optional fields: a channel without a category has
// "parent_id": null, and a DM voice state has "guild_id": null. nlohmann's
// value() throws on a type mismatch, so read every field through these.
std::string text_field(const json &object, const char *key)
{
    if (!object.is_object())
    {
        return {};
    }
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
}

int int_field(const json &object, const char *key)
{
    if (!object.is_object())
    {
        return 0;
    }
    const auto it = object.find(key);
    return it != object.end() && it->is_number_integer() ? it->get<int>() : 0;
}

// A payload we mis-read must not terminate the gateway thread: the socket is
// still healthy, and the next event repairs or replaces what was cached.
template <typename Fn> void directory_update(const char *what, Fn &&body)
{
    try
    {
        std::lock_guard<std::mutex> hold(g_directory.mu);
        body();
    }
    catch (const std::exception &e)
    {
        std::printf("[presence] %s update dropped: %s\n", what, e.what());
    }
}

DirectoryState::Guild &directory_guild(const std::string &id)
{
    auto it = g_directory.guilds.try_emplace(id).first;
    it->second.id = id;
    return it->second;
}

// VOICE_STATE_UPDATE and GUILD_CREATE carry the same per-person fields. A
// missing self_mute means the person is not in a call, not that they unmuted.
void directory_take_person(DirectoryState::Guild &guild, const std::string &user_id,
                           const json &state)
{
    DirectoryState::Person &person = guild.people[user_id];
    if (person.name.empty())
    {
        person.name = member_name(state);
        if (person.name.empty() && user_id == g_directory.self_id)
        {
            person.name = g_directory.self_name;
        }
    }
    person.mute = state.value("self_mute", false) || state.value("mute", false);
    person.deaf = state.value("self_deaf", false) || state.value("deaf", false);
    person.streaming = state.value("self_stream", false);
}

void directory_take_guild(const json &guild)
{
    if (!guild.is_object())
    {
        return;
    }
    const std::string id = text_field(guild, "id");
    if (id.empty())
    {
        return;
    }
    DirectoryState::Guild &out = directory_guild(id);
    if (guild.contains("name") && guild["name"].is_string())
    {
        out.name = guild["name"].get<std::string>();
    }
    if (guild.contains("channels") && guild["channels"].is_array())
    {
        for (const json &channel : guild["channels"])
        {
            if (!channel.is_object())
            {
                continue;
            }
            const int type = int_field(channel, "type");
            // 4 is a category: kept so a channel can carry its group name.
            if (type != 2 && type != 4 && type != 13)
            {
                continue;
            }
            DirectoryState::Channel entry;
            entry.id = text_field(channel, "id");
            entry.name = text_field(channel, "name");
            entry.parent = text_field(channel, "parent_id");
            entry.type = type;
            entry.position = int_field(channel, "position");
            if (!entry.id.empty())
            {
                out.channels[entry.id] = std::move(entry);
            }
        }
    }
    if (guild.contains("voice_states") && guild["voice_states"].is_array())
    {
        // A full guild object is authoritative: rebuild this guild's occupants
        // rather than layering them over a stale copy.
        out.members.clear();
        for (auto it = g_directory.placement.begin(); it != g_directory.placement.end();)
        {
            if (it->second.first == id)
            {
                it = g_directory.placement.erase(it);
            }
            else
            {
                ++it;
            }
        }
        for (const json &state : guild["voice_states"])
        {
            if (!state.is_object() || !state.contains("channel_id") ||
                !state["channel_id"].is_string())
            {
                continue;
            }
            const std::string channel = state["channel_id"].get<std::string>();
            const std::string user = text_field(state, "user_id");
            if (channel.empty() || user.empty())
            {
                continue;
            }
            directory_take_person(out, user, state);
            out.members[channel].insert(user);
            g_directory.placement[user] = {id, channel};
            if (user == g_directory.self_id)
            {
                g_directory.current_guild = id;
                g_directory.current_channel = channel;
            }
        }
    }
    if (!out.name.empty() || !out.channels.empty())
    {
        g_directory.ready = true;
    }
}

void directory_take_ready(const json &data)
{
    if (!data.is_object())
    {
        return;
    }
    if (data.contains("user") && data["user"].is_object())
    {
        g_directory.self_id = text_field(data["user"], "id");
        for (const char *key : {"global_name", "display_name", "username"})
        {
            if (data["user"].contains(key) && data["user"][key].is_string() &&
                !data["user"][key].get<std::string>().empty())
            {
                g_directory.self_name = data["user"][key].get<std::string>();
                break;
            }
        }
    }
    if (data.contains("guilds") && data["guilds"].is_array())
    {
        // READY only carries unavailable stubs; GUILD_CREATE fills them in and
        // marks the directory ready.
        for (const json &guild : data["guilds"])
        {
            directory_take_guild(guild);
        }
    }
}

// CHANNEL_CREATE/CHANNEL_UPDATE deliver one channel, not a whole guild.
void directory_take_channel(const json &channel)
{
    if (!channel.is_object())
    {
        return;
    }
    const std::string guild_id = text_field(channel, "guild_id");
    const std::string id = text_field(channel, "id");
    const int type = int_field(channel, "type");
    if (guild_id.empty() || id.empty() || (type != 2 && type != 4 && type != 13))
    {
        return;
    }
    DirectoryState::Guild &guild = directory_guild(guild_id);
    DirectoryState::Channel entry;
    entry.id = id;
    entry.name = text_field(channel, "name");
    entry.parent = text_field(channel, "parent_id");
    entry.type = type;
    entry.position = int_field(channel, "position");
    guild.channels[id] = std::move(entry);
    g_directory.ready = true;
}

void directory_take_voice_state(const json &data)
{
    if (!data.is_object())
    {
        return;
    }
    const std::string guild_id = text_field(data, "guild_id");
    const std::string user_id = text_field(data, "user_id");
    if (guild_id.empty() || user_id.empty())
    {
        return;
    }
    DirectoryState::Guild &guild = directory_guild(guild_id);
    // One voice state per account: drop the old placement before adding the new.
    if (const auto where = g_directory.placement.find(user_id);
        where != g_directory.placement.end())
    {
        if (const auto old = g_directory.guilds.find(where->second.first);
            old != g_directory.guilds.end())
        {
            old->second.members[where->second.second].erase(user_id);
        }
        g_directory.placement.erase(where);
    }
    const bool joined = data.contains("channel_id") && data["channel_id"].is_string();
    const std::string channel = joined ? data["channel_id"].get<std::string>() : std::string();
    if (!channel.empty())
    {
        directory_take_person(guild, user_id, data);
        guild.members[channel].insert(user_id);
        g_directory.placement[user_id] = {guild_id, channel};
    }
    if (user_id == g_directory.self_id)
    {
        {
            std::lock_guard<std::mutex> hold(g_self_mu);
            g_self_flags.mute = data.value("self_mute", false);
            g_self_flags.deaf = data.value("self_deaf", false);
        }
        if (channel.empty())
        {
            g_directory.current_channel.clear();
            g_directory.current_guild.clear();
        }
        else
        {
            g_directory.current_guild = guild_id;
            g_directory.current_channel = channel;
        }
    }
}

// True while someone has the LAN page open. Kept out of the cached struct on
// purpose: it is only ever read by the gateway loop.
bool directory_wanted()
{
    return now_ms() < g_directory_until_ms.load(std::memory_order_relaxed);
}

// A new gateway connection starts from scratch; the old voice states belong to
// a socket Discord has already closed.
void directory_reset()
{
    std::lock_guard<std::mutex> hold(g_directory.mu);
    g_directory.ready = false;
    g_directory.self_id.clear();
    g_directory.self_name.clear();
    g_directory.current_guild.clear();
    g_directory.current_channel.clear();
    g_directory.guilds.clear();
    g_directory.placement.clear();
}

// The app sets this when it hands Go Live to the daemon. It is the difference
// between "the app is in front and owns voice" and "the app is in front but has
// stepped aside so the daemon can stream".
std::atomic<bool> g_presence_yielded{false};

// Whether a gateway session is worth holding for this console state. With a
// title it is (presence is the point); without one it is only worth it when
// Go Live is armed for whole-screen capture.
bool stream_run_wanted(bool game_valid)
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    return stream_should_run(g_stream.auto_start, g_stream.want_start, game_valid,
                             g_stream.options.source == dc::stream::Source::screen);
}

// The card's four choices. Index 0 is the default the daemon already used.
const dc::stream::Options kPresets[] = {
    {1280, 720, 30, 6000000, 128000},
    {1280, 720, 60, 8000000, 128000},
    {1920, 1080, 30, 10000000, 128000},
    {1920, 1080, 60, 12000000, 128000},
};
constexpr int kPresetCount = int(sizeof(kPresets) / sizeof(kPresets[0]));

constexpr int kStreamStartTimeoutS = 15;
constexpr int kStreamPingS = 20;
// A rejected or unanswered STREAM_CREATE is retried with backoff, and the arm
// is dropped after a few refusals so a wrong channel cannot flood the gateway.
constexpr int kStreamRetryMinS = 5;
constexpr int kStreamRetryMaxS = 60;
constexpr int kStreamRetryGiveUp = 3;
constexpr int kVoiceClaimWaitS = 6;

bool send_stream_create(net::WebSocket &ws, const std::string &guild, const std::string &channel)
{
    if (channel.empty())
    {
        return false;
    }
    const json frame = {{"op", 18},
                        {"d",
                         {{"type", guild.empty() ? "call" : "guild"},
                          {"guild_id", guild.empty() ? json(nullptr) : json(guild)},
                          {"channel_id", channel},
                          {"preferred_region", nullptr}}}};
    const bool sent = ws.send_text(frame.dump());
    std::printf("[presence] OP 18 STREAM_CREATE chan=%s\n", channel.c_str());
    return sent;
}

void send_stream_stop(net::WebSocket &ws, const std::string &key)
{
    if (key.empty())
    {
        return;
    }
    ws.send_text(json{{"op", 19}, {"d", {{"stream_key", key}}}}.dump());
    std::printf("[presence] OP 19 STREAM_DELETE\n");
}

// Discord scopes a voice state to the gateway connection that sent OP 4.
// After the app closes, its voice state goes with it, so the daemon claims the
// channel on its own session before asking to stream.
void send_voice_state(net::WebSocket &ws, const std::string &guild, const std::string &channel,
                      bool mute, bool deaf)
{
    const json frame = {{"op", 4},
                        {"d",
                         {{"guild_id", guild.empty() ? json(nullptr) : json(guild)},
                          {"channel_id", channel.empty() ? json(nullptr) : json(channel)},
                          {"self_mute", mute},
                          {"self_deaf", deaf},
                          {"self_video", false}}}};
    ws.send_text(frame.dump());
}

void send_voice_join(net::WebSocket &ws, const std::string &guild, const std::string &channel)
{
    if (channel.empty())
    {
        return;
    }
    send_voice_state(ws, guild, channel, false, false);
    std::printf("[presence] OP 4 claiming voice chan=%s\n", channel.c_str());
}

// One gateway session. Returns true when it stopped because the app came back
// or the token changed (no backoff), false when the connection failed.
bool run_session(const std::function<std::string()> &token_fn,
                 const std::function<bool()> &app_running, const std::string &token,
                 std::string &active_tid, std::int64_t &started_ms)
{
    net::WebSocket ws;
    if (!ws.connect(kGateway, {{"Origin", "https://discord.com"}, {"User-Agent", kUserAgent}}))
    {
        diag::journal().mark(trace_ticket(), diag::Stage::gateway_failed);
        std::printf("[presence] gateway connect failed: %s\n", ws.error().c_str());
        return false;
    }

    bool hello = false;
    bool ready = false;
    int sequence = -1;
    int heartbeat_ms = 41250;
    auto next_beat = Clock::now() + std::chrono::milliseconds(heartbeat_ms / 2);
    auto next_poll = Clock::time_point::max();
    auto next_app_check = Clock::now();
    bool app_here = false;
    std::string sent_tid;
    std::int64_t last_send = 0;

    // Go Live bookkeeping for this connection. The dispatches that fill these
    // arrive on this same thread, so only the shared knobs use g_stream.
    std::string self_id;
    StreamRoute route;
    bool stream_asked = false;
    diag::Ticket claim_trace = 0, create_trace = 0;
    bool stream_paused = false;
    bool game_valid = false;
    auto stream_asked_at = Clock::now();
    auto last_stream_ping = Clock::now();
    auto last_stream_start = Clock::now() - std::chrono::seconds(60);
    auto next_stream_check = Clock::now();
    // The voice state Discord needs before STREAM_CREATE. READY names this
    // connection; only a VOICE_STATE_UPDATE carrying it belongs to us.
    std::string gateway_session;
    bool voice_claimed = false;
    bool voice_claim_sent = false;
    auto voice_claim_at = Clock::now();
    int stream_failures = 0;
    auto next_stream_retry = Clock::now();

    auto retry_handshake = [&](diag::Ticket ticket, const std::string &explanation)
    {
        ++stream_failures;
        const int shift = std::min(stream_failures - 1, 4);
        next_stream_retry = Clock::now() + std::chrono::seconds(std::min(kStreamRetryMinS << shift,
                                                                         kStreamRetryMaxS));
        std::lock_guard<std::mutex> hold(g_stream.mu);
        if (ticket != g_stream.trace || !ticket)
            return;
        g_stream.gateway_error = explanation;
        if (stream_failures >= kStreamRetryGiveUp)
        {
            g_stream.auto_start = g_stream.want_start = false;
            g_stream.gateway_error += ". Press Go Live to try again.";
            diag::journal().end(ticket, diag::Stage::gave_up);
            g_stream.trace = 0;
        }
    };

    // Leaving this connection ends the media session too: the stream key
    // belongs to it and a new session would need a fresh STREAM_CREATE.
    auto leave = [&]
    {
        diag::journal().mark(create_trace ? create_trace : claim_trace, diag::Stage::gateway_end);
        dc::stream::Session::instance().set_game_running(false);
        if (dc::stream::Session::instance().running())
        {
            dc::stream::Session::instance().stop();
        }
        std::lock_guard<std::mutex> hold(g_stream.mu);
        g_stream.viewers = 0;
        voice_claimed = false;
        voice_claim_sent = false;
        directory_reset();
    };

    // A Go Live that is armed needs this session even while the app is in
    // front: the app cannot create a stream itself, and leaving it running is
    // what the player expects. Presence and call audio still belong to the app
    // until it goes away, so the session stays quiet about both.
    VoiceRejoin pending_rejoin;
    bool have_pending_rejoin = false;

    // A command from the phone runs here only when the daemon is the voice
    // state's owner. With the app on screen the same command goes over the LINK
    // socket instead: an OP 4 from this session would move the account but the
    // app would never receive the new voice token, so its audio would go silent.
    auto run_voice_command = [&](const VoiceCommand &command)
    {
        std::string guild;
        std::string channel;
        {
            std::lock_guard<std::mutex> hold(g_directory.mu);
            guild = g_directory.current_guild;
            channel = g_directory.current_channel;
        }
        {
            std::lock_guard<std::mutex> hold(g_stream.mu);
            if (guild.empty())
            {
                guild = g_stream.guild_id;
            }
            if (channel.empty())
            {
                channel = g_stream.channel_id;
            }
        }
        // A move or a leave invalidates a running stream: keeping it would
        // send video to a call the player left. A stream start/stop is left to
        // the stream check below, which owns that lifecycle.
        const bool invalidates_stream =
            command.kind == VoiceCommand::Kind::join || command.kind == VoiceCommand::Kind::leave;
        if (invalidates_stream && !route.expected.empty())
        {
            // The stream publishes to the channel the account is in. A move or
            // a leave invalidates it; keeping it would send video to a call the
            // player left.
            send_stream_stop(ws, route.key);
            dc::stream::Session::instance().stop();
            stream_asked = false;
            route = {};
            create_trace = 0;
        }
        switch (command.kind)
        {
        case VoiceCommand::Kind::join:
        {
            if (command.channel_id.empty())
            {
                return;
            }
            const VoiceSelf flags = voice_self();
            send_voice_state(ws, command.guild_id, command.channel_id, flags.mute, flags.deaf);
            {
                std::lock_guard<std::mutex> hold(g_stream.mu);
                g_stream.guild_id = command.guild_id;
                g_stream.channel_id = command.channel_id;
            }
            voice_claim_sent = true;
            voice_claim_at = Clock::now();
            std::printf("[presence] remote join guild=%s chan=%s\n", command.guild_id.c_str(),
                        command.channel_id.c_str());
            break;
        }
        case VoiceCommand::Kind::leave:
        {
            send_voice_state(ws, guild, std::string(), false, false);
            dc::presence::request_stream(false);
            dc::presence::set_stream_auto(false);
            {
                std::lock_guard<std::mutex> hold(g_stream.mu);
                g_stream.voice_session.clear();
                g_stream.want_start = false;
                g_stream.auto_start = false;
            }
            voice::Engine::instance().stop();
            voice_claimed = false;
            voice_claim_sent = false;
            std::printf("[presence] remote leave guild=%s\n", guild.c_str());
            break;
        }
        case VoiceCommand::Kind::flags:
        {
            if (channel.empty())
            {
                return;
            }
            send_voice_state(ws, guild, channel, command.mute, command.deaf);
            std::lock_guard<std::mutex> hold(g_self_mu);
            g_self_flags.mute = command.mute;
            g_self_flags.deaf = command.deaf;
            break;
        }
        case VoiceCommand::Kind::stream:
        {
            // Only reached if the app took the command and then vanished before
            // applying it. The daemon can still start or stop its own stream,
            // but it cannot give voice back to an app that is gone.
            request_stream(command.start);
            if (!command.start)
            {
                set_stream_auto(false);
            }
            break;
        }
        }
    };

    for (;;)
    {
        const auto now = Clock::now();
        if (now >= next_app_check)
        {
            const bool was_here = app_here;
            // A yielded app is still running, but it has handed voice and
            // presence over: from this session's point of view it may as well
            // have closed.
            const bool running = app_running();
            app_here = running && !g_presence_yielded.load(std::memory_order_relaxed);
            g_app_alive.store(running, std::memory_order_relaxed);
            next_app_check = now + std::chrono::seconds(2);
            g_app_present.store(app_here, std::memory_order_relaxed);
            g_voice_owner.store(voice_claimed ? VoiceOwner::daemon
                                : app_here    ? VoiceOwner::app
                                              : VoiceOwner::nobody,
                                std::memory_order_relaxed);
            if (was_here && !app_here && have_pending_rejoin)
            {
                // The app just left, taking its voice session with it: hand the
                // token this connection was given to the voice engine now.
                std::function<void(const VoiceRejoin &)> handler;
                {
                    std::lock_guard<std::mutex> hold(g_rejoin_mu);
                    handler = g_rejoin;
                }
                if (handler)
                {
                    handler(pending_rejoin);
                    std::printf("[presence] voice rejoined after the app left\n");
                }
                have_pending_rejoin = false;
            }
        }
        if ((app_here && !stream_wanted() && !directory_wanted()) || token_fn() != token)
        {
            std::printf("[presence] background session yields to the app\n");
            leave();
            return true;
        }

        // With no app the daemon is the only session that can answer OP 4, so
        // the command stays queued until the app polls it or this takes it.
        // With the app on screen it takes the command over the LINK socket; if
        // it never does (a build without the remote) apply it here after the
        // grace period instead of leaving the button dead.
        if (ready)
        {
            VoiceCommand command;
            if (!app_here)
            {
                if (take_daemon_voice(0, &command))
                {
                    run_voice_command(command);
                }
            }
            else if (take_daemon_voice(kAppRelayGraceMs, &command) &&
                     command.kind != VoiceCommand::Kind::stream)
            {
                std::printf("[presence] app did not take the tap; applying it here\n");
                run_voice_command(command);
            }
        }

        std::string frame;
        const auto result = ws.receive(frame, 200);
        if (result == net::WebSocket::Result::closed)
        {
            std::printf("[presence] gateway closed (%d %s)\n", ws.close_code(), ws.error().c_str());
            leave();
            return false;
        }
        if (result == net::WebSocket::Result::message)
        {
            const int op = frame_op(frame);
            const int frame_seq = frame_sequence(frame);
            if (frame_seq >= 0)
            {
                sequence = frame_seq;
            }
            if (op == 10)
            {
                hello = true;
                heartbeat_ms = heartbeat_interval(frame);
                next_beat = Clock::now() + std::chrono::milliseconds(heartbeat_ms / 2);
                ws.send_text(identify_frame(token));
                std::printf("[presence] gateway hello, heartbeat %d ms\n", heartbeat_ms);
            }
            else if (op == 1)
            {
                next_beat = Clock::now();
            }
            else if (op == 7)
            {
                std::printf("[presence] gateway asked to reconnect\n");
                leave();
                return false;
            }
            else if (op == 9)
            {
                std::printf("[presence] gateway session invalid\n");
                leave();
                return false;
            }
            else if (op == 0)
            {
                const json message = json::parse(frame, nullptr, false);
                if (message.is_object())
                {
                    const std::string type = message.value("t", std::string());
                    const json &d = message.contains("d") ? message["d"] : json::object();
                    if (type == "READY")
                    {
                        ready = true;
                        next_poll = Clock::now();
                        gateway_session = d.value("session_id", "");
                        self_id = d.contains("user") ? d["user"].value("id", "") : "";
                        {
                            directory_update("ready", [&] { directory_take_ready(d); });
                        }
                        std::printf("[presence] gateway ready\n");
                    }
                    else if (type == "GUILD_CREATE")
                    {
                        directory_update("guild", [&] { directory_take_guild(d); });
                    }
                    else if (type == "GUILD_UPDATE")
                    {
                        directory_update("guild", [&] { directory_take_guild(d); });
                    }
                    else if (type == "GUILD_DELETE")
                    {
                        directory_update("guild delete",
                                         [&]
                                         {
                                             const std::string guild_id = text_field(d, "id");
                                             g_directory.guilds.erase(guild_id);
                                             for (auto it = g_directory.placement.begin();
                                                  it != g_directory.placement.end();)
                                             {
                                                 if (it->second.first == guild_id)
                                                 {
                                                     it = g_directory.placement.erase(it);
                                                 }
                                                 else
                                                 {
                                                     ++it;
                                                 }
                                             }
                                             if (guild_id == g_directory.current_guild)
                                             {
                                                 g_directory.current_guild.clear();
                                                 g_directory.current_channel.clear();
                                             }
                                         });
                    }
                    else if (type == "CHANNEL_CREATE" || type == "CHANNEL_UPDATE")
                    {
                        directory_update("channel", [&] { directory_take_channel(d); });
                    }
                    else if (type == "CHANNEL_DELETE")
                    {
                        directory_update("channel delete",
                                         [&]
                                         {
                                             const std::string guild_id = text_field(d, "guild_id");
                                             const std::string channel_id = text_field(d, "id");
                                             const auto guild = g_directory.guilds.find(guild_id);
                                             if (guild != g_directory.guilds.end())
                                             {
                                                 guild->second.channels.erase(channel_id);
                                                 guild->second.members.erase(channel_id);
                                             }
                                             for (auto it = g_directory.placement.begin();
                                                  it != g_directory.placement.end();)
                                             {
                                                 if (it->second.second == channel_id)
                                                 {
                                                     it = g_directory.placement.erase(it);
                                                 }
                                                 else
                                                 {
                                                     ++it;
                                                 }
                                             }
                                             if (channel_id == g_directory.current_channel)
                                             {
                                                 g_directory.current_channel.clear();
                                             }
                                         });
                    }
                    else if ((type == "STREAM_CREATE" || type == "STREAM_SERVER_UPDATE" ||
                              type == "STREAM_UPDATE" || type == "STREAM_DELETE") &&
                             !route.matches(text_field(d, "stream_key")))
                    {
                        // Other publishers in the channel have their own routes. In particular,
                        // their server assignment or delete must not replace or stop our media.
                        if (stream_asked)
                            diag::journal().mark(create_trace, diag::Stage::other_stream);
                    }
                    else if (type == "STREAM_CREATE")
                    {
                        route.announce(text_field(d, "stream_key"), text_field(d, "rtc_server_id"),
                                       text_field(d, "rtc_channel_id"));
                        diag::journal().mark(create_trace, diag::Stage::created,
                                             route.rtc_server.empty() ? 0 : 1);
                        {
                            std::lock_guard<std::mutex> hold(g_stream.mu);
                            g_stream.gateway_error.clear();
                        }
                        if (d.contains("viewer_ids") && d["viewer_ids"].is_array())
                        {
                            std::lock_guard<std::mutex> hold(g_stream.mu);
                            g_stream.viewers = unsigned(d["viewer_ids"].size());
                            diag::journal().mark(create_trace, diag::Stage::viewers,
                                                 int(g_stream.viewers));
                        }
                        std::printf("[presence] STREAM_CREATE rtc_channel=%s\n",
                                    route.rtc_channel.c_str());
                    }
                    else if (type == "VOICE_SERVER_UPDATE")
                    {
                        // Answer to our OP 4: a new voice session for this
                        // gateway connection. Hand it to the voice engine, or
                        // background audio stays on the app's dead token.
                        const std::string endpoint = d.value("endpoint", "");
                        const std::string token = d.value("token", "");
                        const std::string guild =
                            d.contains("guild_id") && d["guild_id"].is_string()
                                ? d["guild_id"].get<std::string>()
                                : "";
                        std::string target_guild;
                        std::string target_channel;
                        {
                            std::lock_guard<std::mutex> hold(g_stream.mu);
                            target_guild = g_stream.guild_id;
                            target_channel = g_stream.channel_id;
                        }
                        if ((voice_claimed || voice_claim_sent) && !endpoint.empty() &&
                            !token.empty() &&
                            (guild.empty() || target_guild.empty() || guild == target_guild))
                        {
                            VoiceRejoin info;
                            info.endpoint = endpoint;
                            info.token = token;
                            info.session_id = gateway_session;
                            info.server_id = target_guild;
                            info.channel_id = target_channel;
                            info.user_id = self_id;
                            std::function<void(const VoiceRejoin &)> handler;
                            {
                                std::lock_guard<std::mutex> hold(g_rejoin_mu);
                                handler = g_rejoin;
                            }
                            if (handler && !app_here)
                            {
                                handler(info);
                                std::printf("[presence] voice rejoined for background Go Live\n");
                            }
                            else if (app_here)
                            {
                                // The app is playing the call: keep the token so
                                // the voice engine can take over when it leaves.
                                pending_rejoin = info;
                                have_pending_rejoin = true;
                            }
                        }
                    }
                    else if (type == "STREAM_SERVER_UPDATE")
                    {
                        route.assign(text_field(d, "stream_key"), text_field(d, "endpoint"),
                                     text_field(d, "token"));
                        diag::journal().mark(create_trace, diag::Stage::assigned,
                                             !route.endpoint.empty() && !route.token.empty() ? 1
                                                                                             : 0);
                        std::printf("[presence] STREAM_SERVER_UPDATE endpoint=%s\n",
                                    route.endpoint.c_str());
                    }
                    else if (type == "STREAM_UPDATE")
                    {
                        if (d.contains("viewer_ids") && d["viewer_ids"].is_array())
                        {
                            std::lock_guard<std::mutex> hold(g_stream.mu);
                            g_stream.viewers = unsigned(d["viewer_ids"].size());
                            diag::journal().mark(create_trace, diag::Stage::viewers,
                                                 int(g_stream.viewers));
                        }
                    }
                    else if (type == "STREAM_DELETE")
                    {
                        const std::string reason = d.value("reason", std::string("?"));
                        diag::journal().mark(create_trace, diag::Stage::rejected,
                                             reason == "unauthorized"     ? 1
                                             : reason == "user_requested" ? 2
                                             : reason == "stream_ended"   ? 3
                                                                          : 0);
                        std::printf("[presence] STREAM_DELETE (%s)\n", reason.c_str());
                        dc::stream::Session::instance().stop();
                        stream_asked = false;
                        route = {};
                        // Discord refused this request, so the claim that
                        // allowed it is gone too. Ask again with a fresh OP 4
                        // before the next OP 18: retrying on the same claim is
                        // what made Go Live fail every other attempt.
                        voice_claimed = false;
                        voice_claim_sent = false;
                        voice_claim_at = Clock::now();
                        retry_handshake(create_trace,
                                        reason == "unauthorized"
                                            ? "Discord refused the stream; joining voice again"
                                            : "Stream rejected (" + reason + ")");
                        create_trace = 0;
                    }
                    else if (type == "VOICE_STATE_UPDATE" && text_field(d, "user_id") != self_id)
                    {
                        directory_update("voice", [&] { directory_take_voice_state(d); });
                    }
                    else if (type == "VOICE_STATE_UPDATE" && text_field(d, "user_id") == self_id)
                    {
                        directory_update("voice", [&] { directory_take_voice_state(d); });
                        if (!d.contains("channel_id") || d["channel_id"].is_null())
                        {
                            // The player left the channel (or moved): the stream
                            // cannot follow, so stop publishing instead of
                            // sending video to a channel the user left.
                            std::printf("[presence] left voice, stopping Go Live\n");
                            dc::stream::Session::instance().stop();
                            route = {};
                            create_trace = 0;
                            stream_asked = false;
                            voice_claimed = false;
                            voice_claim_sent = false;
                            std::lock_guard<std::mutex> hold(g_stream.mu);
                            g_stream.voice_session.clear();
                        }
                        else
                        {
                            // A reconnect can issue a new voice session; keep the
                            // stream's IDENTIFY in step with the live one.
                            const std::string session = d.value("session_id", "");
                            if (!session.empty())
                            {
                                std::lock_guard<std::mutex> hold(g_stream.mu);
                                g_stream.voice_session = session;
                            }
                            if (!voice_claimed &&
                                (gateway_session.empty() || session == gateway_session))
                            {
                                // This state is ours (not the app's): Discord
                                // will now accept STREAM_CREATE on this socket.
                                voice_claimed = true;
                                voice_claim_sent = false;
                                diag::journal().mark(claim_trace, diag::Stage::voice_claimed);
                                std::printf("[presence] voice session claimed\n");
                            }
                        }
                    }
                }
            }
        }

        if (hello && Clock::now() >= next_beat)
        {
            ws.send_text("{\"op\":1,\"d\":" +
                         (sequence < 0 ? std::string("null") : std::to_string(sequence)) + "}");
            next_beat = Clock::now() + std::chrono::milliseconds(heartbeat_ms);
        }

        if (ready && Clock::now() >= next_stream_check)
        {
            next_stream_check = Clock::now() + std::chrono::milliseconds(500);
            bool want = false;
            bool armed = false;
            bool requested = false;
            diag::Ticket intent = 0;
            dc::stream::Options options;
            std::string guild;
            std::string channel;
            std::string stream_user;
            {
                std::lock_guard<std::mutex> hold(g_stream.mu);
                armed = g_stream.auto_start;
                requested = g_stream.want_start;
                intent = g_stream.trace;
                options = g_stream.options;
                guild = g_stream.guild_id;
                channel = g_stream.channel_id;
                stream_user = self_id.empty() ? g_stream.user_id : self_id;
            }
            const bool running = dc::stream::Session::instance().running();
            // Whole-screen mode keeps a running stream alive after the game
            // closes, and can start with no title at all: the Home menu is the
            // point of the mode, not an edge case.
            want = stream_should_run(armed, requested, game_valid,
                                     options.source == dc::stream::Source::screen);
            if (intent && armed && !want && !game_valid)
                diag::journal().mark(intent, diag::Stage::wait_game);
            if (!armed && !requested)
            {
                // The user disarmed (or was disarmed after a rejection): the
                // next arm starts with a clean retry budget.
                stream_failures = 0;
                next_stream_retry = Clock::now();
            }
            const auto status = dc::stream::Session::instance().status();

            if (running && status.phase == dc::stream::Phase::failed)
            {
                // A finished worker still owns a joinable thread. Retire it and
                // its announcement so a manual retry can start a fresh sender.
                send_stream_stop(ws, route.key);
                dc::stream::Session::instance().stop();
                route = {};
                stream_asked = stream_paused = false;
                std::lock_guard<std::mutex> hold(g_stream.mu);
                if (g_stream.trace && g_stream.trace == create_trace)
                {
                    g_stream.auto_start = g_stream.want_start = false;
                    g_stream.gateway_error =
                        "Go Live media connection failed. See the Go Live report and retry.";
                    diag::journal().end(create_trace, diag::Stage::media_failed);
                    g_stream.trace = 0;
                }
                create_trace = 0;
                continue;
            }

            // Discord needs a voice state owned by this gateway session before
            // it accepts STREAM_CREATE. Claim it only when a stream is wanted.
            if (want && !channel.empty() && !voice_claimed && !voice_claim_sent)
            {
                {
                    std::lock_guard<std::mutex> hold(g_stream.mu);
                    g_stream.gateway_error.clear();
                }
                send_voice_join(ws, guild, channel);
                claim_trace = intent;
                diag::journal().mark(claim_trace, diag::Stage::voice_requested);
                voice_claim_sent = true;
                voice_claim_at = Clock::now();
            }
            else if (want && !voice_claimed && voice_claim_sent &&
                     Clock::now() - voice_claim_at > std::chrono::seconds(kVoiceClaimWaitS))
            {
                voice_claim_sent = false; // no VOICE_STATE_UPDATE yet; try again
                diag::journal().mark(claim_trace, diag::Stage::voice_timeout);
                std::printf("[presence] voice claim timed out, retrying\n");
            }

            if (!want && (!route.expected.empty() || running))
            {
                send_stream_stop(ws, route.key);
                dc::stream::Session::instance().stop();
                stream_asked = false;
                stream_paused = false;
                route = {};
                create_trace = 0;
                stream_failures = 0;
                next_stream_retry = Clock::now();
                {
                    std::lock_guard<std::mutex> hold(g_stream.mu);
                    g_stream.gateway_error.clear();
                }
                std::printf("[presence] Go Live stopped\n");
            }
            else if (want && voice_claimed && !stream_asked && route.key.empty() && !running &&
                     !channel.empty() && !stream_user.empty() && Clock::now() >= next_stream_retry)
            {
                route.request(guild, channel, stream_user);
                create_trace = intent;
                if (claim_trace != intent)
                    diag::journal().mark(intent, diag::Stage::voice_claimed);
                diag::journal().mark(intent, diag::Stage::create_requested);
                if (!send_stream_create(ws, guild, channel))
                    diag::journal().mark(intent, diag::Stage::create_write_failed);
                stream_asked = true;
                stream_asked_at = Clock::now();
            }
            else if (stream_asked && !route.ready() && !running &&
                     status.phase != dc::stream::Phase::connecting &&
                     Clock::now() - stream_asked_at > std::chrono::seconds(kStreamStartTimeoutS))
            {
                stream_asked = false; // Discord did not answer; try again later
                // Missing halves: bit 0 = announcement/RTC server; bit 1 = media assignment.
                const int missing = (route.rtc_server.empty() ? 1 : 0) |
                                    (route.endpoint.empty() || route.token.empty() ? 2 : 0);
                diag::journal().mark(create_trace, diag::Stage::create_timeout, missing);
                // If only half of the handshake arrived, cancel that announcement before retrying.
                send_stream_stop(ws, route.key);
                retry_handshake(create_trace, "Discord did not finish assigning the stream");
                route = {};
                create_trace = 0;
                std::printf("[presence] Go Live start timed out, retrying\n");
            }

            if (want && route.ready() && !running && !stream_user.empty() &&
                Clock::now() - last_stream_start >= std::chrono::seconds(kStreamStartTimeoutS))
            {
                dc::stream::Target target;
                target.endpoint = route.endpoint;
                target.token = route.token;
                target.server_id = route.rtc_server;
                target.channel_id = route.rtc_channel;
                target.user_id = stream_user;
                {
                    std::lock_guard<std::mutex> hold(g_stream.mu);
                    target.session_id = g_stream.voice_session;
                }
                last_stream_start = Clock::now();
                if (dc::stream::Session::instance().start(target, options, create_trace))
                {
                    stream_failures = 0;
                    std::printf("[presence] Go Live starting\n");
                    last_stream_ping = Clock::now();
                }
            }

            if (running && !route.key.empty() &&
                Clock::now() - last_stream_ping >= std::chrono::seconds(kStreamPingS))
            {
                ws.send_text(json{{"op", 21}, {"d", {{"stream_key", route.key}}}}.dump());
                last_stream_ping = Clock::now();
            }

            // Mirror the media pause on the gateway so viewers see the card
            // paused while the player is on the Home screen.
            if (running && !route.key.empty())
            {
                const bool paused = status.phase == dc::stream::Phase::paused;
                if (paused != stream_paused)
                {
                    ws.send_text(
                        json{{"op", 22}, {"d", {{"stream_key", route.key}, {"paused", paused}}}}
                            .dump());
                    stream_paused = paused;
                }
            }
        }

        if (ready && Clock::now() >= next_poll)
        {
            Game game;
            detect(&game);
            game_valid = game.valid();
            dc::stream::Session::instance().set_game_running(game_valid);
            const bool icon_ready = take_icon_update();
            const bool changed = game.title_id != active_tid;
            const std::int64_t stamp = now_ms();
            const bool should_send = changed || icon_ready || game.title_id != sent_tid ||
                                     stamp - last_send >= kRefreshMs;
            // The app owns presence while it is in front; a second activity
            // update from this session would make the two fight over the card.
            if (!app_here && should_send)
            {
                active_tid = game.title_id;
                started_ms = stamp;
                const std::string icon =
                    game.valid() ? icon_asset(game.title_id, token) : std::string();
                ws.send_text(update_payload(game, started_ms, icon));
                sent_tid = game.title_id;
                last_send = stamp;
                if (game.valid())
                {
                    std::printf("[presence] background playing %s (%s)\n", game.name.c_str(),
                                game.title_id.c_str());
                }
                else
                {
                    std::printf("[presence] background cleared\n");
                }
            }
            next_poll = Clock::now() + std::chrono::milliseconds(kPollMs);
            // Nothing left to publish: no title, and nobody asked for Go Live.
            // Return so run() idles instead of holding a session that exists
            // only because whole-screen mode was armed for an empty console.
            if (!game_valid && !stream_run_wanted(false) && !directory_wanted())
            {
                std::printf("[presence] background idle, nothing to publish\n");
                leave();
                return true;
            }
        }
    }
}

void run(std::function<std::string()> token_fn, std::function<bool()> app_running)
{
    std::string active_tid;
    std::int64_t started_ms = 0;
    int backoff = 5;

    for (;;)
    {
        // While the app is alive it owns presence; a second session would only
        // race it for the same activity. Go Live is the exception: the app hands
        // voice over (presence_yield) so only a gateway session can create the
        // stream. The session then stays quiet about presence (see the poll
        // below) so the card does not flicker between the two.
        const bool app_holds = app_running() && !g_presence_yielded.load(std::memory_order_relaxed);
        if (app_holds && !stream_wanted() && !directory_wanted())
        {
            active_tid.clear();
            std::this_thread::sleep_for(std::chrono::milliseconds(kIdleMs));
            continue;
        }

        const std::string token = token_fn();
        if (token.empty())
        {
            diag::journal().mark(trace_ticket(), diag::Stage::wait_auth);
            active_tid.clear();
            std::this_thread::sleep_for(std::chrono::seconds(5));
            continue;
        }

        Game game;
        detect(&game);
        // A title is what presence reports, not what Go Live needs: whole-screen
        // mode streams the Home menu or an empty console. Without either there
        // is nothing to publish, so stay idle and keep polling.
        if (!game.valid() && !stream_run_wanted(false) && !directory_wanted())
        {
            diag::journal().mark(trace_ticket(), diag::Stage::wait_game);
            active_tid.clear();
            std::this_thread::sleep_for(std::chrono::milliseconds(kIdleMs));
            continue;
        }

        if (!run_session(token_fn, app_running, token, active_tid, started_ms))
        {
            std::this_thread::sleep_for(std::chrono::seconds(backoff));
            backoff = std::min(backoff * 2, kMaxBackoffS);
        }
        else
        {
            backoff = 5;
            std::this_thread::sleep_for(std::chrono::milliseconds(kSessionWaitMs));
        }
    }
}

} // namespace

void start_background_gateway(std::function<std::string()> token, std::function<bool()> app_running)
{
    std::thread([token = std::move(token), app_running = std::move(app_running)]
                { run(token, app_running); })
        .detach();
}

void set_stream_target(const std::string &guild_id, const std::string &channel_id,
                       const std::string &session_id, const std::string &user_id)
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    g_stream.guild_id = guild_id;
    g_stream.channel_id = channel_id;
    g_stream.voice_session = session_id;
    g_stream.user_id = user_id;
}

void set_voice_rejoin(std::function<void(const VoiceRejoin &)> handler)
{
    std::lock_guard<std::mutex> hold(g_rejoin_mu);
    g_rejoin = std::move(handler);
}

void set_stream_options(const dc::stream::Options &options)
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    g_stream.options = options;
}

void set_stream_preset(int index)
{
    if (index < 0)
    {
        index = 0;
    }
    if (index >= kPresetCount)
    {
        index = kPresetCount - 1;
    }
    std::lock_guard<std::mutex> hold(g_stream.mu);
    g_stream.preset = index;
    const dc::stream::Source source = g_stream.options.source;
    g_stream.options = kPresets[index];
    g_stream.options.source = source;
}

void set_stream_source(bool whole_screen)
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    g_stream.options.source = whole_screen ? dc::stream::Source::screen : dc::stream::Source::game;
}

int stream_preset()
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    return g_stream.preset;
}

void request_stream(bool start)
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    g_stream.want_start = start;
    sync_trace_locked();
}

void set_stream_auto(bool on)
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    g_stream.auto_start = on;
    sync_trace_locked();
}

bool stream_auto()
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    return g_stream.auto_start;
}

bool stream_wanted()
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    return g_stream.auto_start || g_stream.want_start;
}

void set_presence_yield(bool on)
{
    g_presence_yielded.store(on, std::memory_order_relaxed);
    std::printf("[presence] app %s the call to the daemon\n", on ? "handed" : "took back");
}

bool presence_yielded()
{
    return g_presence_yielded.load(std::memory_order_relaxed);
}

void request_voice(const VoiceCommand &command)
{
    std::lock_guard<std::mutex> hold(g_voice_command_mu);
    g_voice_command = command;
    g_voice_command_at_ms = now_ms();
    ++g_voice_command_seq;
}

bool take_remote_voice(VoiceCommand *out)
{
    std::lock_guard<std::mutex> hold(g_voice_command_mu);
    if (g_voice_command_seq == 0)
    {
        return false;
    }
    if (now_ms() - g_voice_command_at_ms > kVoiceCommandTtlMs)
    {
        g_voice_command_seq = 0;
        return false;
    }
    if (out != nullptr)
    {
        *out = g_voice_command;
    }
    g_voice_command_seq = 0;
    return true;
}

bool take_daemon_voice(std::int64_t older_than_ms, VoiceCommand *out)
{
    std::lock_guard<std::mutex> hold(g_voice_command_mu);
    if (g_voice_command_seq == 0)
    {
        return false;
    }
    // A stream command belongs to the app even while it is yielded: only the
    // app can take voice back when the player stops from the phone.
    if (g_voice_command.kind == VoiceCommand::Kind::stream)
    {
        return false;
    }
    const std::int64_t age = now_ms() - g_voice_command_at_ms;
    if (age < older_than_ms || age > kVoiceCommandTtlMs)
    {
        if (age > kVoiceCommandTtlMs)
        {
            g_voice_command_seq = 0;
        }
        return false;
    }
    if (out != nullptr)
    {
        *out = g_voice_command;
    }
    g_voice_command_seq = 0;
    return true;
}

bool remote_command_pending()
{
    std::lock_guard<std::mutex> hold(g_voice_command_mu);
    return g_voice_command_seq != 0 && now_ms() - g_voice_command_at_ms <= kVoiceCommandTtlMs;
}

bool request_stream_command(bool start)
{
    if (g_app_alive.load(std::memory_order_relaxed))
    {
        {
            std::lock_guard<std::mutex> hold(g_stream.mu);
            if (start && !g_stream.trace)
                g_stream.trace = diag::journal().begin(
                    g_stream.options,
                    !g_stream.channel_id.empty() && !g_stream.voice_session.empty(), false);
            if (start)
                diag::journal().mark(g_stream.trace, diag::Stage::handoff);
            else if (!g_stream.want_start && !g_stream.auto_start)
                sync_trace_locked();
        }
        VoiceCommand command;
        command.kind = VoiceCommand::Kind::stream;
        command.start = start;
        request_voice(command);
        std::printf("[presence] remote go live %s handed to the app\n", start ? "start" : "stop");
        return true;
    }
    request_stream(start);
    if (!start)
    {
        set_stream_auto(false);
    }
    std::printf("[presence] remote go live %s by the daemon\n", start ? "start" : "stop");
    return false;
}

VoiceOwner voice_owner()
{
    return g_voice_owner.load(std::memory_order_relaxed);
}

bool voice_app_owns_call()
{
    return g_app_present.load(std::memory_order_relaxed);
}

VoiceSelf voice_self()
{
    std::lock_guard<std::mutex> hold(g_self_mu);
    return g_self_flags;
}

void set_user_gain(const std::string &user_id, float gain)
{
    voice::Engine::instance().set_user_gain(user_id, gain);
}

float user_gain(const std::string &user_id)
{
    return voice::Engine::instance().user_gain(user_id);
}

void set_master_gain(float gain)
{
    voice::Engine::instance().set_master_gain(gain);
}

float master_gain()
{
    return voice::Engine::instance().master_gain();
}

void set_self_flags(bool mute, bool deaf)
{
    voice::Engine::instance().set_muted(mute);
    voice::Engine::instance().set_deafened(deaf);
    {
        std::lock_guard<std::mutex> hold(g_self_mu);
        g_self_flags.mute = mute;
        g_self_flags.deaf = deaf;
    }
    VoiceCommand command;
    command.kind = VoiceCommand::Kind::flags;
    command.mute = mute;
    command.deaf = deaf;
    request_voice(command);
}

StreamSummary stream_summary()
{
    StreamSummary out;
    out.active = dc::stream::Session::instance().running();
    const auto status = dc::stream::Session::instance().status();
    out.phase = status.phase;
    out.dave = status.dave;
    out.fps = status.fps;
    out.kbps = status.kbps;
    out.error = status.error;
    {
        std::lock_guard<std::mutex> hold(g_stream.mu);
        out.armed = g_stream.auto_start;
        out.viewers = g_stream.viewers;
        out.in_call = !g_stream.voice_session.empty() && !g_stream.channel_id.empty();
        out.preset = g_stream.preset;
        out.whole_screen = g_stream.options.source == dc::stream::Source::screen;
        out.gateway_error = g_stream.gateway_error;
    }
    return out;
}

DirectorySnapshot directory_snapshot()
{
    DirectorySnapshot out;
    std::lock_guard<std::mutex> hold(g_directory.mu);
    out.ready = g_directory.ready;
    out.current_guild = g_directory.current_guild;
    out.current_channel = g_directory.current_channel;
    for (const auto &[id, guild] : g_directory.guilds)
    {
        if (guild.name.empty())
        {
            continue; // an unavailable READY stub, until GUILD_CREATE names it
        }
        DirectoryGuild view;
        view.id = id;
        view.name = guild.name;
        std::map<std::string, std::pair<std::string, int>> categories;
        for (const auto &[channel_id, channel] : guild.channels)
        {
            if (channel.type == 4)
            {
                categories[channel_id] = {channel.name, channel.position};
            }
        }
        for (const auto &[channel_id, channel] : guild.channels)
        {
            if (channel.type != 2 && channel.type != 13)
            {
                continue;
            }
            DirectoryChannel entry;
            entry.id = channel_id;
            entry.name = channel.name.empty() ? channel_id : channel.name;
            entry.type = channel.type;
            const auto category = categories.find(channel.parent);
            if (category != categories.end())
            {
                entry.category = category->second.first;
                entry.position = category->second.second * 1000 + channel.position;
            }
            else
            {
                entry.position = channel.position;
            }
            const auto occupants = guild.members.find(channel_id);
            if (occupants != guild.members.end())
            {
                for (const std::string &user_id : occupants->second)
                {
                    DirectoryPerson person;
                    person.id = user_id;
                    person.self = user_id == g_directory.self_id;
                    const auto info = guild.people.find(user_id);
                    if (info != guild.people.end())
                    {
                        person.name = info->second.name;
                        person.mute = info->second.mute;
                        person.deaf = info->second.deaf;
                        person.streaming = info->second.streaming;
                    }
                    if (person.name.empty())
                    {
                        person.name = person.self ? g_directory.self_name : user_id;
                    }
                    if (person.name.empty())
                    {
                        person.name = user_id;
                    }
                    entry.people.push_back(std::move(person));
                }
            }
            std::sort(entry.people.begin(), entry.people.end(),
                      [](const DirectoryPerson &a, const DirectoryPerson &b)
                      {
                          if (a.self != b.self)
                          {
                              return a.self; // you are always first in your call
                          }
                          return a.name < b.name;
                      });
            view.channels.push_back(std::move(entry));
        }
        std::sort(view.channels.begin(), view.channels.end(),
                  [](const DirectoryChannel &a, const DirectoryChannel &b)
                  {
                      if (a.position != b.position)
                      {
                          return a.position < b.position;
                      }
                      return a.name < b.name;
                  });
        out.guilds.push_back(std::move(view));
    }
    std::sort(out.guilds.begin(), out.guilds.end(),
              [](const DirectoryGuild &a, const DirectoryGuild &b) { return a.name < b.name; });
    return out;
}

void note_directory_view()
{
    g_directory_until_ms.store(now_ms() + 45 * 1000, std::memory_order_relaxed);
}

} // namespace dc::presence
