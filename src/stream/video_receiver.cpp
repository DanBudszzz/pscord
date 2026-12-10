// PSCord - Authenticate reassembled DAVE frames before H.264 video decoding.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/video_receiver.hpp"
#include "stream/stream_diagnostics.hpp"

#include <dave/dave_interfaces.h>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
}

#include <cerrno>
#include <chrono>
#include <cstring>
#include <utility>

namespace dc::stream
{
namespace dave = discord::dave;

namespace
{
constexpr int kMaxPixels = 4096 * 2160;
constexpr int kMaxDimension = 4096;
constexpr std::size_t kMaxConfigurationBytes = 64 * 1024;
} // namespace

struct GoLiveVideoReceiver::Impl
{
    RtpVideoReceiver rtp;
    VideoAccessUnit unit;
    std::unique_ptr<dave::IDecryptor> decryptor;
    AVCodecContext *codec = nullptr;
    AVPacket *packet = nullptr;
    AVFrame *frame = nullptr;
    bool opened = false;
    bool need_idr = true, has_sps = false, has_pps = false;
    std::vector<std::uint8_t> configuration;
    std::optional<std::uint32_t> last_timestamp;
    std::int64_t pts90k = 0;

    Impl(std::uint32_t ssrc, std::uint8_t payload_type) : rtp(ssrc, payload_type)
    {
        const auto *h264 = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (!h264)
            return;
        codec = avcodec_alloc_context3(h264);
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (!codec || !packet || !frame)
            return;
        codec->max_pixels = kMaxPixels;
        codec->thread_count = 1;
        codec->pkt_timebase = {1, 90000};
        codec->err_recognition = AV_EF_EXPLODE;
        opened = avcodec_open2(codec, h264, nullptr) == 0;
    }

    ~Impl()
    {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
    }

    void wait_for_idr()
    {
        if (opened)
        {
            avcodec_flush_buffers(codec);
            av_frame_unref(frame);
        }
        configuration.clear();
        has_sps = has_pps = false;
        need_idr = true;
    }

    std::int64_t timeline(std::uint32_t now)
    {
        if (!last_timestamp)
            pts90k = now;
        else
        {
            const auto elapsed = std::uint32_t(now - *last_timestamp);
            pts90k += elapsed < 0x80000000 ? std::int64_t(elapsed)
                                           : std::int64_t(elapsed) - 0x100000000LL;
        }
        last_timestamp = now;
        return pts90k;
    }

    bool submit(std::span<const std::uint8_t> plain, std::uint32_t timestamp)
    {
        const std::size_t bytes = configuration.size() + plain.size();
        if (bytes > kMaxProtectedVideoBytes || av_new_packet(packet, int(bytes)) < 0)
            return false;
        if (!configuration.empty())
            std::memcpy(packet->data, configuration.data(), configuration.size());
        std::memcpy(packet->data + configuration.size(), plain.data(), plain.size());
        packet->pts = timeline(timestamp);
        const int rc = avcodec_send_packet(codec, packet);
        av_packet_unref(packet);
        if (rc < 0)
            return false;
        configuration.clear();
        need_idr = false;
        return true;
    }
};

GoLiveVideoReceiver::GoLiveVideoReceiver(std::uint32_t ssrc, std::uint8_t payload_type)
    : impl_(std::make_unique<Impl>(ssrc, payload_type))
{
}

GoLiveVideoReceiver::~GoLiveVideoReceiver() = default;

bool GoLiveVideoReceiver::ready() const
{
    return impl_->opened;
}

void GoLiveVideoReceiver::select_source(std::uint32_t ssrc, std::uint8_t payload_type)
{
    auto &s = *impl_;
    s.rtp = RtpVideoReceiver(ssrc, payload_type);
    s.wait_for_idr();
    s.last_timestamp.reset();
}

bool GoLiveVideoReceiver::install_ratchet(std::unique_ptr<dave::IKeyRatchet> ratchet)
{
    auto &s = *impl_;
    if (!ratchet)
    {
        s.decryptor.reset();
        s.rtp.reset();
        s.wait_for_idr();
        s.last_timestamp.reset();
        return false;
    }
    if (!ready())
        return false;
    if (!s.decryptor)
        s.decryptor = dave::CreateDecryptor();
    if (!s.decryptor)
        return false;
    s.decryptor->TransitionToPassthroughMode(false, std::chrono::seconds(0));
    s.decryptor->TransitionToKeyRatchet(std::move(ratchet));
    return true;
}

GoLiveVideoReceiver::Input GoLiveVideoReceiver::push(const VideoRtpPacket &packet)
{
    auto &s = *impl_;
    if (!ready() || !s.decryptor)
        return Input::unavailable;
    const auto recover = [&]()
    {
        s.wait_for_idr();
        return Input::needs_keyframe;
    };
    switch (s.rtp.push(packet, s.unit))
    {
    case VideoRtpResult::ignored:
        return Input::ignored;
    case VideoRtpResult::incomplete:
        return Input::pending;
    case VideoRtpResult::discontinuity:
        return recover();
    case VideoRtpResult::complete:
        break;
    }

    const auto &protected_frame = s.unit.annex_b;
    // Do not let an unexpected transport-only frame reach the codec.
    if (protected_frame.size() < 2 || protected_frame.back() != 0xfa ||
        protected_frame[protected_frame.size() - 2] != 0xfa)
        return recover();
    const auto capacity = s.decryptor->GetMaxPlaintextByteSize(dave::Video, protected_frame.size());
    if (!capacity || capacity > kMaxProtectedVideoBytes)
        return recover();
    std::vector<std::uint8_t> clear(capacity);
    std::size_t written = 0;
    if (s.decryptor->Decrypt(dave::Video, {protected_frame.data(), protected_frame.size()},
                             dave::MakeArrayView(clear), &written) != dave::IDecryptor::Success ||
        !written || written > clear.size())
        return recover();
    const auto nal = diag::inspect_annex_b(clear.data(), written);
    if (!nal.annex_b)
        return recover();

    if (s.need_idr)
    {
        // Some senders deliver standalone SPS/PPS. Keep a bounded prefix until
        // the first complete picture instead of submitting config as a picture.
        if (!nal.idr && !nal.dependent && (nal.sps || nal.pps))
        {
            if (written > kMaxConfigurationBytes - s.configuration.size())
                return recover();
            s.configuration.insert(s.configuration.end(), clear.begin(), clear.begin() + written);
            s.has_sps |= nal.sps;
            s.has_pps |= nal.pps;
            return Input::pending;
        }
        if (!nal.idr || nal.dependent || !(s.has_sps || nal.sps) || !(s.has_pps || nal.pps))
            return Input::needs_keyframe;
    }
    return s.submit({clear.data(), written}, s.unit.timestamp) ? Input::submitted : recover();
}

GoLiveVideoReceiver::Output GoLiveVideoReceiver::next(VideoPicture &out)
{
    auto &s = *impl_;
    if (!ready())
        return Output::invalid;
    const int rc = avcodec_receive_frame(s.codec, s.frame);
    if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF)
        return Output::need_input;
    const auto *f = s.frame;
    const int w = f->width, h = f->height;
    if (rc < 0 || w <= 0 || h <= 0 || w > kMaxDimension || h > kMaxDimension ||
        std::int64_t(w) * h > kMaxPixels ||
        (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) ||
        (f->flags & AV_FRAME_FLAG_CORRUPT) || f->decode_error_flags)
    {
        s.wait_for_idr();
        return Output::invalid;
    }
    const int widths[] = {w, (w + 1) / 2, (w + 1) / 2};
    const int heights[] = {h, (h + 1) / 2, (h + 1) / 2};
    for (int plane = 0; plane < 3; ++plane)
    {
        if (!f->data[plane] || f->linesize[plane] < widths[plane])
        {
            s.wait_for_idr();
            return Output::invalid;
        }
    }
    out.width = w;
    out.height = h;
    out.pts90k = f->best_effort_timestamp;
    out.full_range = f->format == AV_PIX_FMT_YUVJ420P || f->color_range == AVCOL_RANGE_JPEG;
    out.yuv420p.resize(std::size_t(w) * h + 2 * std::size_t(widths[1]) * heights[1]);
    auto *dst = out.yuv420p.data();
    for (int plane = 0; plane < 3; ++plane)
    {
        const auto *src = f->data[plane];
        for (int y = 0; y < heights[plane]; ++y)
        {
            std::memcpy(dst, src + std::size_t(y) * f->linesize[plane], widths[plane]);
            dst += widths[plane];
        }
    }
    av_frame_unref(s.frame);
    return Output::picture;
}

bool GoLiveVideoReceiver::finish()
{
    return ready() && avcodec_send_packet(impl_->codec, nullptr) == 0;
}

} // namespace dc::stream
