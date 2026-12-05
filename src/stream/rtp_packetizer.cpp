// ps5-discord - RTP packetization for Go Live (H.264 Annex-B and Opus).
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/rtp_packetizer.hpp"

#include <algorithm>

namespace dc::stream
{
namespace
{

void put_be16(std::uint8_t *p, std::uint16_t v)
{
    p[0] = std::uint8_t(v >> 8);
    p[1] = std::uint8_t(v & 0xff);
}

void put_be32(std::uint8_t *p, std::uint32_t v)
{
    p[0] = std::uint8_t(v >> 24);
    p[1] = std::uint8_t(v >> 16);
    p[2] = std::uint8_t(v >> 8);
    p[3] = std::uint8_t(v & 0xff);
}

// Offset of the next Annex-B start code at or after pos, or len; *sc_len is 3
// or 4 (0 when there is none).
std::size_t find_start_code(const std::uint8_t *buf, std::size_t len, std::size_t pos,
                            std::size_t *sc_len)
{
    for (std::size_t i = pos; i + 3 <= len; ++i)
    {
        if (buf[i] == 0 && buf[i + 1] == 0)
        {
            if (buf[i + 2] == 1)
            {
                *sc_len = 3;
                return i;
            }
            if (i + 4 <= len && buf[i + 2] == 0 && buf[i + 3] == 1)
            {
                *sc_len = 4;
                return i;
            }
        }
    }
    *sc_len = 0;
    return len;
}

// Splits an Annex-B buffer into NAL units (start codes removed). When a frame
// carries more than kMaxNals slices, the overflow is folded into the last slot
// as one large unit instead of being dropped: the tail also holds the DAVE
// trailer, and losing it leaves viewers with undecryptable video.
std::size_t split_nals(const std::uint8_t *annexb, std::size_t len, const std::uint8_t **nal,
                       std::size_t *nal_len)
{
    std::size_t sc_len = 0;
    std::size_t pos = find_start_code(annexb, len, 0, &sc_len);
    if (pos == len)
    {
        nal[0] = annexb;
        nal_len[0] = len;
        return 1;
    }
    std::size_t count = 0;
    while (pos < len)
    {
        const std::size_t start = pos + sc_len;
        std::size_t next_sc_len = 0;
        const std::size_t next = find_start_code(annexb, len, start, &next_sc_len);
        if (next > start)
        {
            if (count < kMaxNals)
            {
                nal[count] = annexb + start;
                nal_len[count] = next - start;
                ++count;
            }
            else
            {
                // Extend the last unit over this slice and everything after it;
                // the embedded start codes are harmless inside the payload.
                nal_len[count - 1] = (annexb + len) - nal[count - 1];
                return count;
            }
        }
        pos = next;
        sc_len = next_sc_len;
    }
    return count;
}

} // namespace

std::vector<std::uint8_t> rtp_header(std::uint16_t sequence, std::uint32_t timestamp,
                                     std::uint32_t ssrc, bool marker, std::uint8_t payload_type)
{
    std::vector<std::uint8_t> header(12);
    header[0] = 0x80; // V=2, no padding, no extension, no CSRC
    header[1] = std::uint8_t((marker ? 0x80 : 0x00) | (payload_type & 0x7f));
    put_be16(header.data() + 2, sequence);
    put_be32(header.data() + 4, timestamp);
    put_be32(header.data() + 8, ssrc);
    return header;
}

std::size_t packetize_h264(const std::uint8_t *annexb, std::size_t len, std::uint32_t timestamp,
                           std::uint32_t ssrc, std::uint16_t *sequence, const RtpEmit &emit)
{
    if (annexb == nullptr || len == 0 || sequence == nullptr)
    {
        return 0;
    }
    static thread_local const std::uint8_t *nal[kMaxNals];
    static thread_local std::size_t nal_len[kMaxNals];
    const std::size_t count = split_nals(annexb, len, nal, nal_len);

    std::size_t packets = 0;
    std::uint8_t fua[kMaxRtpPayload + 2];
    for (std::size_t i = 0; i < count; ++i)
    {
        const std::uint8_t *unit = nal[i];
        const std::size_t unit_len = nal_len[i];
        if (unit_len == 0)
        {
            continue;
        }
        const bool last_unit = i + 1 == count;
        if (unit_len <= kMaxRtpPayload)
        {
            const auto header = rtp_header((*sequence)++, timestamp, ssrc, last_unit, kPayloadH264);
            if (!emit(header.data(), header.size(), unit, unit_len))
            {
                return packets;
            }
            ++packets;
            continue;
        }

        // RFC 6184 FU-A: split after the NAL header byte.
        const std::uint8_t nal_header = unit[0];
        const std::uint8_t indicator = std::uint8_t((nal_header & 0xe0) | 28);
        const std::uint8_t type = std::uint8_t(nal_header & 0x1f);
        std::size_t off = 1;
        std::size_t remaining = unit_len - 1;
        bool first = true;
        while (remaining > 0)
        {
            const std::size_t chunk = std::min(remaining, kMaxRtpPayload - 2);
            const bool last_chunk = chunk == remaining;
            std::uint8_t fu_header = type;
            if (first)
            {
                fu_header |= 0x80; // start
            }
            if (last_chunk)
            {
                fu_header |= 0x40; // end
            }
            fua[0] = indicator;
            fua[1] = fu_header;
            std::copy_n(unit + off, chunk, fua + 2);
            const auto header =
                rtp_header((*sequence)++, timestamp, ssrc, last_unit && last_chunk, kPayloadH264);
            if (!emit(header.data(), header.size(), fua, chunk + 2))
            {
                return packets;
            }
            ++packets;
            off += chunk;
            remaining -= chunk;
            first = false;
        }
    }
    return packets;
}

std::size_t packetize_opus(const std::uint8_t *opus, std::size_t len, std::uint32_t timestamp,
                           std::uint32_t ssrc, std::uint16_t *sequence, const RtpEmit &emit)
{
    if (opus == nullptr || len == 0 || sequence == nullptr)
    {
        return 0;
    }
    const auto header = rtp_header((*sequence)++, timestamp, ssrc, false, kPayloadOpus);
    return emit(header.data(), header.size(), opus, len) ? 1 : 0;
}

} // namespace dc::stream
