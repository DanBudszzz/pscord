// ps5-discord - RTP packetization for Go Live (H.264 Annex-B and Opus).
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// Discord's Go Live carries each captured Annex-B frame as RTP: one packet per
// small NAL, FU-A fragments for large ones, the marker bit on the last packet
// of the frame. Modern firmware slices every macroblock row, so a 1080p frame
// can carry ~70 NAL units and must not be truncated (a dropped tail also drops
// the DAVE trailer, which viewers cannot then decrypt). Ported from
// ps5-discord-ng's stream_rtp.c (MIT, Copyright (c) 2026 geodox), split out of
// the socket so it can be tested on a PC.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace dc::stream
{

// Payload types ps5-discord-ng negotiates for Go Live.
inline constexpr std::uint8_t kPayloadH264 = 103;
inline constexpr std::uint8_t kPayloadOpus = 120;
inline constexpr std::size_t kMaxRtpPayload = 1150;
inline constexpr std::size_t kMaxNals = 1024;

// 12-byte RTP header (V=2, no padding/extension/CSRC).
std::vector<std::uint8_t> rtp_header(std::uint16_t sequence, std::uint32_t timestamp,
                                     std::uint32_t ssrc, bool marker, std::uint8_t payload_type);

// Called for every packet: the 12-byte header and the payload to encrypt and
// send. Returning false stops the frame early (a dead socket).
using RtpEmit = std::function<bool(const std::uint8_t *header, std::size_t header_len,
                                   const std::uint8_t *payload, std::size_t payload_len)>;

// Sends one Annex-B frame. *sequence advances for every packet. Returns the
// number of packets emitted, or 0 when the frame had no data.
std::size_t packetize_h264(const std::uint8_t *annexb, std::size_t len, std::uint32_t timestamp,
                           std::uint32_t ssrc, std::uint16_t *sequence, const RtpEmit &emit);

// One Opus packet, no fragmentation. Returns 1 on success, 0 if empty.
std::size_t packetize_opus(const std::uint8_t *opus, std::size_t len, std::uint32_t timestamp,
                           std::uint32_t ssrc, std::uint16_t *sequence, const RtpEmit &emit);

} // namespace dc::stream
