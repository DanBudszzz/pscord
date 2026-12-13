// ps5-discord - Voice channel listener: voice gateway, UDP media, DAVE and Opus.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <map>
#include <memory>
#include <set>
#include <string>

namespace hui::audio
{
class StreamRing;
}

namespace voice
{

// What the main gateway hands over after a voice state update.
struct JoinInfo
{
    std::string endpoint; // host[:port], without a scheme
    std::string token;
    std::string session_id;
    std::string server_id; // guild id, or channel id for DM calls
    std::string channel_id;
    std::string user_id;
    std::string guild_id; // empty for DM calls
};

enum class Phase
{
    idle,
    connecting,
    connected,
    failed
};

struct Status
{
    Phase phase = Phase::idle;
    std::string text;
    bool e2ee = false;
    std::set<std::string> speaking; // users heard in the last moment, us included
    bool mic = false;               // the microphone is open
    std::string mic_error;          // why it is not
    bool muted = false;
    bool deafened = false; // the call is not being played
    float master = 1.0f;   // the call's overall level
    // Go Live, when the background daemon owns the call.
    bool stream = false;       // the game is being published now
    bool stream_armed = false; // publishes by itself once a game runs
};

class Engine
{
  public:
    static Engine &instance();

    // Decoded call audio goes here (48 kHz stereo); set before the first start().
    void set_output(hui::audio::StreamRing *ring);
    // Leaves any call in progress, then joins the one described by info.
    void start(const JoinInfo &info);
    void stop();
    // Stops sending the microphone without leaving the call.
    void set_muted(bool muted);
    // Stops playing the call without touching what each person's own level is,
    // so undeafening restores the mix exactly as the player left it.
    void set_deafened(bool deafened);
    // Local mix levels, kept by user id rather than by SSRC: Discord hands out
    // a new SSRC (and a new decoder) whenever the person reconnects. 1.0 is
    // unity; 0 is silent, which is how the remote's per-person mute works
    // without telling Discord anything.
    void set_user_gain(const std::string &user_id, float gain);
    void set_master_gain(float gain);
    float user_gain(const std::string &user_id) const;
    float master_gain() const;
    Status status() const;

    struct Impl;

  private:
    Engine();
    ~Engine();
    std::unique_ptr<Impl> impl_;
};

} // namespace voice
