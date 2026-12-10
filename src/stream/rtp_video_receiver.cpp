// PSCord - Reassemble H.264 single NAL, STAP-A and FU-A RTP payloads (RFC 6184).
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/rtp_video_receiver.hpp"

#include "stream/rtp_packetizer.hpp"

namespace dc::stream
{
namespace
{
constexpr std::uint8_t kStartCode[] = {0, 0, 0, 1};

bool single_nal(std::uint8_t header)
{
    const auto type = header & 0x1f;
    return !(header & 0x80) && type >= 1 && type <= 23;
}
} // namespace

bool RtpVideoReceiver::append(std::span<const std::uint8_t> bytes)
{
    if (bytes.size() > kMaxProtectedVideoBytes - unit_.size())
        return false;
    unit_.insert(unit_.end(), bytes.begin(), bytes.end());
    return true;
}

bool RtpVideoReceiver::append_nal(std::span<const std::uint8_t> nal)
{
    if (nal.empty() || !single_nal(nal.front()) || nals_ == kMaxNals)
        return false;
    ++nals_;
    return append(kStartCode) && append(nal);
}

bool RtpVideoReceiver::unpack(std::span<const std::uint8_t> payload)
{
    if (payload.empty() || payload.size() > 65507 - 12 || (payload.front() & 0x80))
        return false;
    const auto type = payload.front() & 0x1f;
    if (type == 28)
    {
        if (payload.size() <= 2 || (payload[1] & 0x20))
            return false;
        const bool start = (payload[1] & 0x80) != 0, end = (payload[1] & 0x40) != 0;
        const auto nal = std::uint8_t((payload[0] & 0xe0) | (payload[1] & 0x1f));
        if (start)
        {
            if (end || fragment_ || !append_nal({&nal, 1}))
                return false;
            fragment_ = nal;
        }
        else if (fragment_ == 0 || fragment_ != nal)
            return false;
        if (end)
            fragment_ = 0;
        return append(payload.subspan(2));
    }
    if (fragment_)
        return false;
    if (type != 24)
        return append_nal(payload);

    payload = payload.subspan(1);
    if (payload.empty())
        return false;
    while (!payload.empty())
    {
        if (payload.size() < 2)
            return false;
        const auto size = std::size_t(payload[0]) * 256 + payload[1];
        payload = payload.subspan(2);
        if (size > payload.size() || !append_nal(payload.first(size)))
            return false;
        payload = payload.subspan(size);
    }
    return true;
}

void RtpVideoReceiver::clear_unit()
{
    unit_.clear();
    nals_ = 0;
    fragment_ = 0;
}

VideoRtpResult RtpVideoReceiver::discard()
{
    clear_unit();
    discarded_ = true;
    return VideoRtpResult::discontinuity;
}

VideoRtpResult RtpVideoReceiver::push(const VideoRtpPacket &packet, VideoAccessUnit &out)
{
    if (packet.ssrc != ssrc_ || packet.payload_type != payload_type_)
        return VideoRtpResult::ignored;
    const auto ahead = last_sequence_ ? std::uint16_t(packet.sequence - *last_sequence_) : 1;
    if (!ahead || ahead >= 0x8000)
        return VideoRtpResult::ignored;
    last_sequence_ = packet.sequence;

    if (timestamp_ != packet.timestamp)
    {
        timestamp_ = packet.timestamp;
        discarded_ = false;
        if (!unit_.empty())
            return discard(); // The previous unit never received its marker.
    }
    if (discarded_)
        return VideoRtpResult::ignored;
    if (ahead != 1 || !unpack(packet.payload) || (fragment_ && packet.marker))
        return discard();
    if (!packet.marker)
        return VideoRtpResult::incomplete;

    out.timestamp = packet.timestamp;
    out.annex_b.clear();
    out.annex_b.swap(unit_);
    nals_ = 0;
    return VideoRtpResult::complete;
}

void RtpVideoReceiver::reset()
{
    clear_unit();
    last_sequence_.reset();
    timestamp_.reset();
    discarded_ = false;
}

} // namespace dc::stream
