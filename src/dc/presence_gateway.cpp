// ps5-discord - Presence-only gateway session for the background daemon.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "dc/presence_gateway.hpp"

#include "dc/net/websocket.hpp"
#include "dc/presence.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

namespace dc::presence
{
namespace
{

using Clock = std::chrono::steady_clock;
using json = nlohmann::json;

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
};

StreamState g_stream;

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

void send_stream_create(net::WebSocket &ws)
{
    std::string guild;
    std::string channel;
    {
        std::lock_guard<std::mutex> hold(g_stream.mu);
        guild = g_stream.guild_id;
        channel = g_stream.channel_id;
    }
    if (channel.empty())
    {
        return;
    }
    const json frame = {{"op", 18},
                        {"d",
                         {{"type", guild.empty() ? "call" : "guild"},
                          {"guild_id", guild.empty() ? json(nullptr) : json(guild)},
                          {"channel_id", channel},
                          {"preferred_region", nullptr}}}};
    ws.send_text(frame.dump());
    std::printf("[presence] OP 18 STREAM_CREATE chan=%s\n", channel.c_str());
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

// One gateway session. Returns true when it stopped because the app came back
// or the token changed (no backoff), false when the connection failed.
bool run_session(const std::function<std::string()> &token_fn,
                 const std::function<bool()> &app_running, const std::string &token,
                 std::string &active_tid, std::int64_t &started_ms)
{
    net::WebSocket ws;
    if (!ws.connect(kGateway, {{"Origin", "https://discord.com"}, {"User-Agent", kUserAgent}}))
    {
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
    std::string stream_key;
    std::string rtc_server;
    std::string rtc_channel;
    std::string stream_endpoint;
    std::string stream_token;
    bool stream_created = false;
    bool stream_have_server = false;
    bool stream_asked = false;
    bool stream_paused = false;
    bool game_valid = false;
    auto stream_asked_at = Clock::now();
    auto last_stream_ping = Clock::now();
    auto last_stream_start = Clock::now() - std::chrono::seconds(60);
    auto next_stream_check = Clock::now();

    // Leaving this connection ends the media session too: the stream key
    // belongs to it and a new session would need a fresh STREAM_CREATE.
    auto leave = [&]
    {
        dc::stream::Session::instance().set_game_running(false);
        if (dc::stream::Session::instance().running())
        {
            dc::stream::Session::instance().stop();
        }
        std::lock_guard<std::mutex> hold(g_stream.mu);
        g_stream.viewers = 0;
    };

    for (;;)
    {
        const auto now = Clock::now();
        if (now >= next_app_check)
        {
            app_here = app_running();
            next_app_check = now + std::chrono::seconds(2);
        }
        if (app_here || token_fn() != token)
        {
            std::printf("[presence] background session yields to the app\n");
            leave();
            return true;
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
                        self_id = d.contains("user") ? d["user"].value("id", "") : "";
                        std::printf("[presence] gateway ready\n");
                    }
                    else if (type == "STREAM_CREATE")
                    {
                        stream_key = d.value("stream_key", "");
                        rtc_server = d.value("rtc_server_id", "");
                        rtc_channel = d.value("rtc_channel_id", "");
                        stream_created = !stream_key.empty();
                        if (d.contains("viewer_ids") && d["viewer_ids"].is_array())
                        {
                            std::lock_guard<std::mutex> hold(g_stream.mu);
                            g_stream.viewers = unsigned(d["viewer_ids"].size());
                        }
                        std::printf("[presence] STREAM_CREATE rtc_channel=%s\n",
                                    rtc_channel.c_str());
                    }
                    else if (type == "STREAM_SERVER_UPDATE")
                    {
                        stream_endpoint = d.value("endpoint", "");
                        stream_token = d.value("token", "");
                        stream_have_server = !stream_endpoint.empty() && !stream_token.empty();
                        std::printf("[presence] STREAM_SERVER_UPDATE endpoint=%s\n",
                                    stream_endpoint.c_str());
                    }
                    else if (type == "STREAM_UPDATE")
                    {
                        if (d.contains("viewer_ids") && d["viewer_ids"].is_array())
                        {
                            std::lock_guard<std::mutex> hold(g_stream.mu);
                            g_stream.viewers = unsigned(d["viewer_ids"].size());
                        }
                    }
                    else if (type == "STREAM_DELETE")
                    {
                        std::printf("[presence] STREAM_DELETE (%s)\n",
                                    d.value("reason", std::string("?")).c_str());
                        dc::stream::Session::instance().stop();
                        stream_created = false;
                        stream_asked = false;
                        stream_key.clear();
                    }
                    else if (type == "VOICE_STATE_UPDATE" &&
                             d.value("user_id", std::string()) == self_id)
                    {
                        if (!d.contains("channel_id") || d["channel_id"].is_null())
                        {
                            // The player left the channel (or moved): the stream
                            // cannot follow, so stop publishing instead of
                            // sending video to a channel the user left.
                            std::printf("[presence] left voice, stopping Go Live\n");
                            dc::stream::Session::instance().stop();
                            stream_created = false;
                            stream_asked = false;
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
            dc::stream::Options options;
            std::string channel;
            {
                std::lock_guard<std::mutex> hold(g_stream.mu);
                want = g_stream.want_start || (g_stream.auto_start && game_valid);
                options = g_stream.options;
                channel = g_stream.channel_id;
            }
            const bool running = dc::stream::Session::instance().running();
            const auto status = dc::stream::Session::instance().status();

            if (!want && (stream_created || running))
            {
                send_stream_stop(ws, stream_key);
                dc::stream::Session::instance().stop();
                stream_created = false;
                stream_have_server = false;
                stream_asked = false;
                stream_paused = false;
                stream_key.clear();
                std::printf("[presence] Go Live stopped\n");
            }
            else if (want && !stream_asked && !stream_created && !running && !channel.empty())
            {
                send_stream_create(ws);
                stream_asked = true;
                stream_asked_at = Clock::now();
            }
            else if (stream_asked && !stream_created && !running &&
                     status.phase != dc::stream::Phase::connecting &&
                     Clock::now() - stream_asked_at > std::chrono::seconds(kStreamStartTimeoutS))
            {
                stream_asked = false; // Discord did not answer; try again later
                std::printf("[presence] Go Live start timed out, retrying\n");
            }

            std::string stream_user;
            {
                std::lock_guard<std::mutex> hold(g_stream.mu);
                stream_user = g_stream.user_id;
            }
            if (want && stream_created && stream_have_server && !running &&
                !(self_id.empty() && stream_user.empty()) &&
                Clock::now() - last_stream_start >= std::chrono::seconds(kStreamStartTimeoutS))
            {
                dc::stream::Target target;
                target.endpoint = stream_endpoint;
                target.token = stream_token;
                target.server_id = rtc_server;
                target.channel_id = rtc_channel;
                target.user_id = self_id.empty() ? stream_user : self_id;
                {
                    std::lock_guard<std::mutex> hold(g_stream.mu);
                    target.session_id = g_stream.voice_session;
                }
                last_stream_start = Clock::now();
                if (dc::stream::Session::instance().start(target, options))
                {
                    std::printf("[presence] Go Live starting\n");
                    last_stream_ping = Clock::now();
                }
            }

            if (running && !stream_key.empty() &&
                Clock::now() - last_stream_ping >= std::chrono::seconds(kStreamPingS))
            {
                ws.send_text(json{{"op", 21}, {"d", {{"stream_key", stream_key}}}}.dump());
                last_stream_ping = Clock::now();
            }

            // Mirror the media pause on the gateway so viewers see the card
            // paused while the player is on the Home screen.
            if (running && !stream_key.empty())
            {
                const bool paused = status.phase == dc::stream::Phase::paused;
                if (paused != stream_paused)
                {
                    ws.send_text(
                        json{{"op", 22}, {"d", {{"stream_key", stream_key}, {"paused", paused}}}}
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
            if (changed)
            {
                active_tid = game.title_id;
                started_ms = stamp;
            }
            if (changed || icon_ready || game.title_id != sent_tid ||
                stamp - last_send >= kRefreshMs)
            {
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
        // race it for the same activity.
        if (app_running())
        {
            active_tid.clear();
            std::this_thread::sleep_for(std::chrono::milliseconds(kIdleMs));
            continue;
        }

        const std::string token = token_fn();
        if (token.empty())
        {
            active_tid.clear();
            std::this_thread::sleep_for(std::chrono::seconds(5));
            continue;
        }

        Game game;
        detect(&game);
        if (!game.valid())
        {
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
    g_stream.options = kPresets[index];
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
}

void set_stream_auto(bool on)
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    g_stream.auto_start = on;
}

bool stream_auto()
{
    std::lock_guard<std::mutex> hold(g_stream.mu);
    return g_stream.auto_start;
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
    }
    return out;
}

} // namespace dc::presence
