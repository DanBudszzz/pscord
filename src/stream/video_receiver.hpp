// PSCord - Decode a DAVE-protected Go Live H.264 feed in user space.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include "stream/rtp_video_receiver.hpp"

#include <memory>

namespace discord::dave
{
class IKeyRatchet;
}

namespace dc::stream
{

struct VideoPicture
{
    int width = 0, height = 0;
    std::int64_t pts90k = 0;
    bool full_range = false;
    // Tightly packed Y, U and V planes; both chroma dimensions round up.
    std::vector<std::uint8_t> yuv420p;
};

class GoLiveVideoReceiver
{
  public:
    enum class Input
    {
        ignored,
        pending,
        submitted,
        needs_keyframe,
        unavailable
    };

    enum class Output
    {
        picture,
        need_input,
        invalid
    };

    GoLiveVideoReceiver(std::uint32_t ssrc, std::uint8_t payload_type);
    ~GoLiveVideoReceiver();
    GoLiveVideoReceiver(const GoLiveVideoReceiver &) = delete;
    GoLiveVideoReceiver &operator=(const GoLiveVideoReceiver &) = delete;

    bool ready() const;
    // A new video SSRC/layer needs a clean decoder start, not a new MLS session.
    void select_source(std::uint32_t ssrc, std::uint8_t payload_type);
    // Use the selected publisher's ratchet from an authorized DAVE session.
    // A null ratchet revokes access and discards buffered data.
    bool install_ratchet(std::unique_ptr<discord::dave::IKeyRatchet> ratchet);
    // Single worker: feed authenticated RTP, then drain next() after each submission.
    Input push(const VideoRtpPacket &packet);
    Output next(VideoPicture &out);
    bool finish(); // Drain delayed pictures at the end of a finite feed.

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dc::stream
