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

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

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
    std::string guild_id;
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

// The phone's Go Live button. While the app runs it owns the voice state, so
// this asks the app to hand voice over (or take it back) instead of moving the
// account out from under it; with no app the daemon does the same work itself.
// Returns true when the app was asked and the daemon only queued the command.
bool request_stream_command(bool start);

// True while a command is queued for the app and not yet picked up. The page
// shows "Waiting for PSCord…" instead of pretending the tap was applied.
bool remote_command_pending();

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
    // Why Discord refused the last STREAM_CREATE. It lives outside the stream
    // session because a rejected request never starts one, and the page has to
    // say more than "Not streaming".
    std::string gateway_error;
};

StreamSummary stream_summary();

// ---- Voice control --------------------------------------------------------
//
// The phone remote moves the call, not only the stream. A join or leave is an
// OP 4 on a gateway session, and Discord ties a voice state to the session that
// sent it: only the daemon's session can move the call once the app is gone or
// has handed voice over. While the app is on screen it owns the voice state, so
// the daemon has to ask the app instead (see request_voice below and
// voice::bg::take_remote in the app).
enum class VoiceOwner
{
    nobody, // nobody is in a call
    app,    // the app's gateway session owns the voice state
    daemon, // this session claimed it
};

struct VoiceCommand
{
    enum class Kind
    {
        join,   // move to guild_id/channel_id
        leave,  // leave the call
        flags,  // self mute/deafen inside the channel we are already in
        stream, // let the app hand voice over (start) or take it back (stop)
    };
    Kind kind = Kind::join;
    std::string guild_id;
    std::string channel_id;
    bool mute = false;
    bool deaf = false;
    bool start = false; // Kind::stream: true starts, false stops
};

// Queues one command. The gateway thread applies it when the daemon owns the
// voice state; while the app is on screen the app takes it instead (a REMOTE
// poll on the loopback protocol) because only the app's gateway session may
// move a call it created.
void request_voice(const VoiceCommand &command);

// Who would answer an OP 4 right now.
VoiceOwner voice_owner();

// True while the app is on screen (its LINK socket is alive) and has not handed
// voice to the daemon: a command has to go through the app, which owns the
// voice state.
bool voice_app_owns_call();

// Takes the queued command for the app to run, if one is waiting. Called from
// the daemon's REMOTE handler; with no app the daemon executes the command
// itself, so the gateway must not hand it over.
bool take_remote_voice(VoiceCommand *out);

// Takes a join/leave/flags command for the gateway thread to apply itself.
// Stream commands are never taken here: only the app can give voice back.
// `older_than_ms` lets the gateway wait for the app's REMOTE poll first.
bool take_daemon_voice(std::int64_t older_than_ms, VoiceCommand *out);

// What the remote should render for the self mute/deafen flags.
struct VoiceSelf
{
    bool mute = false;
    bool deaf = false;
};
VoiceSelf voice_self();

// Local audio shaping. Per-person levels are keyed by user id and survive a
// rejoin; the master level scales the whole call. 1.0 is unity, 0 is silent.
void set_user_gain(const std::string &user_id, float gain);
float user_gain(const std::string &user_id);
void set_master_gain(float gain);
float master_gain();

// The phone's microphone and deafen buttons. The audio engine follows at once;
// the Discord voice state follows when this account is in a call, through the
// app (app on screen) or this session's own OP 4 (daemon owns the call).
void set_self_flags(bool mute, bool deaf);

// ---- Server and channel directory -----------------------------------------
//
// The phone remote browses the servers and voice channels the way the app
// does. The gateway already receives guilds and voice states for presence, so
// the daemon keeps a read-only copy here instead of asking Discord again.
// Joining a channel stays an app action.

struct DirectoryPerson
{
    std::string id;
    std::string name;
    bool mute = false; // self-muted or server-muted
    bool deaf = false;
    bool streaming = false;
    bool self = false; // this account
};

struct DirectoryChannel
{
    std::string id;
    std::string name;
    std::string category; // parent category name, empty when none
    int type = 2;         // 2 voice, 13 stage
    int position = 0;
    std::vector<DirectoryPerson> people; // sorted by name
};

struct DirectoryGuild
{
    std::string id;
    std::string name;
    std::vector<DirectoryChannel> channels; // voice/stage only, sorted
};

struct DirectorySnapshot
{
    bool ready = false; // a gateway session has delivered guild data
    std::string current_guild;
    std::string current_channel;        // the voice channel this account is in
    std::vector<DirectoryGuild> guilds; // sorted by name
};

DirectorySnapshot directory_snapshot();

// Called by the LAN page. While someone watches it the gateway session stays
// connected even with the app closed and no title running, so the browser
// still answers; the interest expires on its own after a short quiet period.
void note_directory_view();

} // namespace dc::presence
