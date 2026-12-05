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
#include <string>
#include <thread>
#include <utility>

namespace dc::presence
{
namespace
{

using Clock = std::chrono::steady_clock;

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
            return true;
        }

        std::string frame;
        const auto result = ws.receive(frame, 200);
        if (result == net::WebSocket::Result::closed)
        {
            std::printf("[presence] gateway closed (%d %s)\n", ws.close_code(), ws.error().c_str());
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
                return false;
            }
            else if (op == 9)
            {
                std::printf("[presence] gateway session invalid\n");
                return false;
            }
            else if (op == 0 && frame.find("\"t\":\"READY\"") != std::string::npos)
            {
                ready = true;
                next_poll = Clock::now();
                std::printf("[presence] gateway ready\n");
            }
        }

        if (hello && Clock::now() >= next_beat)
        {
            ws.send_text("{\"op\":1,\"d\":" +
                         (sequence < 0 ? std::string("null") : std::to_string(sequence)) + "}");
            next_beat = Clock::now() + std::chrono::milliseconds(heartbeat_ms);
        }

        if (ready && Clock::now() >= next_poll)
        {
            Game game;
            detect(&game);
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

} // namespace dc::presence
