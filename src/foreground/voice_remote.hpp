// PSCord - One user-paired phone for the foreground voice session.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <memory>
#include <string>

namespace dc::foreground
{
enum class RemotePhase
{
    off,
    pairing,
    connected,
    failed
};

struct RemoteStatus
{
    RemotePhase phase = RemotePhase::off;
    std::string pairing_uri; // Secret: render as a QR only while pairing; never save or log it.
    std::string message;
};

class VoiceRemote
{
  public:
    static VoiceRemote &instance();
    // An explicit local action starts a new pairing window. No listener exists at startup.
    void start();
    // Revoke on user request, sign-out, loss of foreground, and before app teardown.
    void stop();
    RemoteStatus status() const;

  private:
    VoiceRemote();
    ~VoiceRemote();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace dc::foreground
