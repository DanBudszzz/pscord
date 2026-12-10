// PSCord - A foreground Go Live subscription, separate from call audio.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dc::stream
{
struct WatchTarget
{
    std::string endpoint, token, rtc_server, rtc_channel, session, self, publisher;
    bool operator==(const WatchTarget &) const = default;
};

struct WatchFrame
{
    int width = 0, height = 0;
    std::vector<std::uint8_t> rgba;
};

enum class WatchPhase
{
    idle,
    waiting,
    connecting,
    playing,
    ended,
    failed
};

struct WatchSnapshot
{
    std::uint64_t revision = 0;
    WatchPhase phase = WatchPhase::idle;
    std::string name, detail;
    bool paused = false;
    std::shared_ptr<const WatchFrame> frame;
};

class WatchSession
{
  public:
    static WatchSession &instance();
    ~WatchSession();
    void select(std::string name);
    void wait_for_server();
    void start(WatchTarget target);
    void set_paused(bool paused);
    void close(WatchPhase phase = WatchPhase::idle, std::string detail = {});
    WatchSnapshot snapshot() const;

  private:
    WatchSession();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Called only by the media worker. Transport errors return user-facing text,
// never endpoint/credential data. Cancellation is checked between bounded reads.
struct WatchCallbacks
{
    std::function<bool()> current;
    std::function<void(WatchFrame)> picture;
};
std::string run_watch_media(const WatchTarget &target, const WatchCallbacks &callbacks);

} // namespace dc::stream
