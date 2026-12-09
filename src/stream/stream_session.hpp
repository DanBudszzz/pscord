// ps5-discord - Go Live: streams the running game to the voice channel.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// The stream is a second voice connection to the SFU named in
// STREAM_SERVER_UPDATE: it identifies with the same user and voice session,
// negotiates a video stream (rid 100), captures H.264 from the hardware
// encoder, encrypts with DAVE and SRTP, and pushes RTP over UDP. Ported from
// ps5-discord-ng's stream/ subsystem (MIT, Copyright (c) 2026 geodox) onto
// PSCord's WebSocket, libdave and libsodium layers; the daemon's gateway
// drives it (see dc/presence_gateway.hpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace dc::stream
{

inline constexpr std::size_t kMaxEncodedFrameBytes = 1536 * 1024;

enum class Source
{
    game,  // the running title's surface; capture ends when it loses focus
    screen // the composited screen, Home menu and system UI included
};

struct Options
{
    std::uint32_t width = 1280;
    std::uint32_t height = 720;
    std::uint32_t fps = 30;
    std::uint32_t bitrate = 6000000; // bps
    std::uint32_t audio_bitrate = 128000;
    Source source = Source::game;
};

// What STREAM_CREATE and the daemon's voice session provide.
struct Target
{
    std::string endpoint;   // host[:port][/path] from STREAM_SERVER_UPDATE
    std::string token;      // from STREAM_SERVER_UPDATE
    std::string server_id;  // rtc_server_id
    std::string channel_id; // rtc_channel_id (the voice channel's RTC id)
    std::string session_id; // the gateway session that owns the voice state
    std::string user_id;
};

enum class Phase
{
    idle,
    connecting,
    live,
    paused,
    failed
};

struct Status
{
    Phase phase = Phase::idle;
    std::string error;
    bool dave = false;
    std::uint32_t fps = 0;
    std::uint32_t kbps = 0;
    std::uint32_t frames = 0;
    std::uint32_t keyframes = 0;
    std::uint32_t audio_packets = 0;
};

// One live session. Runs its own thread; start() returns at once.
class Session
{
  public:
    static Session &instance();

    bool running() const;
    bool start(const Target &target, const Options &options, std::uint64_t diagnostic_attempt = 0);
    void stop();
    Status status() const;

    // The Home screen encodes black frames instead of the privacy code; the
    // daemon feeds game detection here so those frames are not broadcast.
    void set_game_running(bool running);

  private:
    Session();
    ~Session();
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dc::stream
