// PSCord - Bounded H.264 RTP depacketization for Go Live viewers.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include "stream/stream_session.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace dc::stream
{

// DAVE can expand three-byte start codes and append up to 255 bytes of metadata.
inline constexpr std::size_t kMaxProtectedVideoBytes =
    kMaxEncodedFrameBytes + kMaxEncodedFrameBytes / 3 + 255;

// Supply only transport-authenticated RTP, with padding and extensions removed.
struct VideoRtpPacket
{
    std::uint32_t ssrc, timestamp;
    std::uint16_t sequence;
    std::uint8_t payload_type;
    bool marker;
    std::span<const std::uint8_t> payload;
};

struct VideoAccessUnit
{
    std::uint32_t timestamp = 0;
    std::vector<std::uint8_t> annex_b;
};

enum class VideoRtpResult
{
    ignored,
    incomplete,
    complete,
    discontinuity
};

// One negotiated H.264 SSRC, in sequence order. A gap drops the affected
// timestamp; packets arriving late cannot repair an already discarded unit.
class RtpVideoReceiver
{
  public:
    RtpVideoReceiver(std::uint32_t ssrc, std::uint8_t payload_type)
        : ssrc_(ssrc), payload_type_(payload_type)
    {
    }

    // out is written only on complete, after the marker and the last fragment.
    VideoRtpResult push(const VideoRtpPacket &packet, VideoAccessUnit &out);
    void reset();

  private:
    bool append(std::span<const std::uint8_t> bytes);
    bool append_nal(std::span<const std::uint8_t> nal);
    bool unpack(std::span<const std::uint8_t> payload);
    void clear_unit();
    VideoRtpResult discard();

    std::uint32_t ssrc_;
    std::uint8_t payload_type_;
    std::optional<std::uint16_t> last_sequence_;
    std::optional<std::uint32_t> timestamp_;
    std::vector<std::uint8_t> unit_;
    std::size_t nals_ = 0;
    std::uint8_t fragment_ = 0;
    bool discarded_ = false;
};

} // namespace dc::stream
