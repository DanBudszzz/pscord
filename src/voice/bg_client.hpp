// ps5-discord - App-side client for the background voice daemon.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include "voice/bg_protocol.hpp"
#include "voice/engine.hpp"

#include <string>

namespace voice::bg
{

// True when the daemon answers PING with our version.
bool available();

// Send the ELF to elfldr if needed, wait until PING works. *status is human text.
bool ensure_running(const std::string &elf_path, std::string *status);

// Start the same daemon for presence only. The party pump is left alone: it
// ptrace-attaches PartyDaemon, and nothing here is going to play call audio.
bool ensure_daemon(const std::string &elf_path, std::string *status);

// Hand the signed-in user token to the daemon, which uses it to report the
// running game while PSCord itself is closed. Empty clears it. Retries in the
// background until the daemon answers, so it works before elfldr is ready.
void set_presence_token(const std::string &token);

// Keep a heartbeat link to the daemon while the app runs. The daemon reports
// the game only when this link is down, which covers both the console closing
// PSCord for a game and suspending it in the background.
void start_presence_link();

// Launch party-audio-pump.elf so home-menu / in-game audio reaches the TV.
void ensure_party_pump(const std::string &elf_path);

// Hand a live Discord voice session to the daemon. On success the local Engine
// must not also be started for the same call.
bool join(const JoinInfo &info, bool muted, std::string *error);

bool leave(std::string *error);
bool set_muted(bool muted, std::string *error);
bool set_deafened(bool deafened, std::string *error);

// One queued phone-remote command from the daemon: "OK join <guild> <channel>",
// "OK leave", "OK flags <mute> <deaf>", or "OK none". Empty when the daemon
// cannot be reached, which is also when there is nothing to do.
std::string remote_command();

// Arm Go Live: the daemon publishes the running game to the call as soon as
// one starts, and stops when the player leaves voice.
bool set_stream_auto(bool on, std::string *error);

// Capture the whole screen instead of only the running game. The choice is
// used by the next start; a running stream keeps the source it began with.
bool set_stream_source(bool whole_screen, std::string *error);

// Go Live quality: index into the daemon's four presets (720p30 ... 1080p60).
// Applies to the next start, like the source.
bool set_stream_preset(int index, std::string *error);

// Hand the voice state to the daemon (true) so it can create the stream on its
// own gateway while this app keeps running, or take it back (false).
bool set_presence_yield(bool on, std::string *error);

// One-line STATUS reply from the daemon, or empty on failure.
std::string status_line();

// Query daemon capability/health JSON via CAPS ("OK <json>" -> "<json>"), or "".
std::string fetch_caps();

// Ask the running daemon to reload /data/ps5discord/fw-profiles.json and re-probe.
bool notify_profile_updated();

// Push a signed fw-profiles-v1.json + sig_hex to the daemon over :9191.
bool push_signed_profile(const std::string &json, const std::string &sig_hex);

// Keep the daemon alive in the background with exponential backoff (max 3 restarts).
void start_watchdog(const std::string &elf_path);

// Daemon status when it owns the call, otherwise `local` (the in-app engine).
Status live(const Status &local);

// The daemon's speaker port is not on the TV mix. While the app runs, copy what
// the daemon plays into ring (the app's main-port call stream). Call once.
void start_relay(hui::audio::StreamRing *ring);

// Stream this app's microphone to the daemon while it owns the call. A payload
// has no application identity, so sceAudioInOpen is refused there; the app
// captures instead. Stop it before the in-app engine opens the microphone.
void start_mic_relay();
void stop_mic_relay();

} // namespace voice::bg
