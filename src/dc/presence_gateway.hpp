// ps5-discord - Background gateway session for presence and Go Live.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// PSCord is a game, so the console closes it when the player starts another
// game. The background payload is not a title and keeps running; this session
// is what keeps Rich Presence (and the play timer) alive after that happens.
// It reports only while the app is gone, so the two never fight over the
// activity; the app keeps owning presence in the foreground.
//
// The same connection carries Go Live's signalling: STREAM_CREATE (op 18),
// STREAM_DELETE (op 19), STREAM_PING (op 21) and STREAM_SET_PAUSED (op 22),
// plus the STREAM_CREATE / STREAM_SERVER_UPDATE dispatches that name the RTC
// server the media session connects to.
#pragma once

#include <functional>
#include <string>

#include "stream/stream_session.hpp"

namespace dc::presence
{

// Starts the session on its own thread and returns at once. token() returns
// the signed-in user token, or empty when signed out; the session re-reads it
// so a login or logout takes effect without restarting the daemon.
// app_running() is true while the PSCord app owns presence; the session stays
// quiet then, so the two connections never race for the same activity.
void start_background_gateway(std::function<std::string()> token,
                              std::function<bool()> app_running);

// The voice channel Go Live publishes to. The daemon sets this from the JOIN
// command it received from the app: guild and channel select the stream, and
// the voice session id lets the media websocket join the same call.
void set_stream_target(const std::string &guild_id, const std::string &channel_id,
                       const std::string &session_id, const std::string &user_id);

// Discord only accepts STREAM_CREATE from a gateway session that owns a voice
// state in the channel. Before Go Live the daemon sends OP 4 on its own
// connection; Discord answers with a fresh voice endpoint and token, which the
// daemon feeds back into the voice engine so background audio stays connected.
struct VoiceRejoin
{
    std::string endpoint;
    std::string token;
    std::string session_id;
    std::string server_id;
    std::string channel_id;
    std::string user_id;
};
void set_voice_rejoin(std::function<void(const VoiceRejoin &)> handler);

// Streaming quality; defaults are 720p30 at 6 Mbps. The Game Base card picks
// one of the four presets (720p30, 720p60, 1080p30, 1080p60) without touching
// the stream that is already running.
void set_stream_options(const dc::stream::Options &options);
void set_stream_preset(int index);
int stream_preset();
// Capture the running game only, or the whole screen (Home menu included).
// Applied to the next start; a running stream keeps its source.
void set_stream_source(bool whole_screen);

// Asks for a stream to start (true) or stop (false). A start waits until the
// gateway has both STREAM_CREATE and STREAM_SERVER_UPDATE.
void request_stream(bool start);

// Arms Go Live so it starts by itself as soon as the daemon reports a game,
// or at once in whole-screen mode, which does not need one.
void set_stream_auto(bool on);
bool stream_auto();
// True while Go Live is armed or has a one-shot start pending. The background
// session needs a connection for that even when no title is running.
bool stream_wanted();

// The app hands the voice state to the daemon when the player presses Go Live,
// so the daemon can create the stream on its own gateway while the app keeps
// running in the background. While yielded the daemon behaves as if the app had
// closed for presence and voice, but the app still relays call audio.
void set_presence_yield(bool on);
bool presence_yielded();

struct StreamSummary
{
    bool armed = false; // auto-start armed
    bool active = false;
    bool in_call = false; // the daemon knows a voice channel to publish to
    int preset = 0;
    bool whole_screen = false;
    dc::stream::Phase phase = dc::stream::Phase::idle;
    bool dave = false;
    unsigned fps = 0;
    unsigned kbps = 0;
    unsigned viewers = 0;
    std::string error;
};

StreamSummary stream_summary();

} // namespace dc::presence
