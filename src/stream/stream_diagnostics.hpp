// PSCord - Bounded, content-free Go Live sender diagnostics.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include "stream/stream_session.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace dc::stream::diag
{
using Ticket = std::uint64_t;

enum class Stage : unsigned
{
    wait_game,
    wait_auth,
    gateway_failed,
    voice_requested,
    voice_claimed,
    voice_timeout,
    create_requested,
    create_write_failed,
    create_timeout,
    created,
    assigned,
    rejected,
    viewers,
    media_start,
    ws_connected,
    ws_failed,
    hello,
    udp_ready,
    udp_failed,
    discovery_failed,
    description,
    transport_key,
    video_codec,
    transport_mode,
    dave_invalid,
    capture_open,
    capture_unavailable,
    capture_ended,
    viewer_connected,
    ws_closed,
    media_end,
    gateway_end,
    stopped,
    gave_up,
    other_stream,
    media_failed,
    handoff,
    count
};

enum class Count : unsigned
{
    no_video_data,
    privacy_drops,
    video_inputs,
    encoder_keyframes,
    annex_b,
    sps,
    pps,
    idr,
    video_transform_empty,
    video_packets,
    video_bytes,
    video_complete,
    video_idr_complete,
    video_sps_complete,
    video_pps_complete,
    video_partial,
    video_zero,
    video_seal_fail,
    video_send_fail,
    keyframe_requests,
    rtcp_requests,
    audio_inputs,
    audio_transform_empty,
    audio_packets,
    audio_bytes,
    audio_seal_fail,
    audio_send_fail,
    count
};

struct NalInfo
{
    bool annex_b = false, sps = false, pps = false, idr = false;
    bool dependent = false; // A coded picture that cannot start a decoder after a gap.
};
NalInfo inspect_annex_b(const std::uint8_t *frame, std::size_t size);

// One packetizer call. A positive packet count alone can mean only the first
// fragment was accepted: the video frame is complete only at the RTP marker.
struct Delivery
{
    std::uint64_t packets = 0, bytes = 0;
    unsigned seal_fail = 0, send_fail = 0;
    int last_errno = 0;
    bool marker = false;
    bool udp_result(std::ptrdiff_t written, std::size_t wanted, bool final, int error);
};

struct Totals
{
    std::array<std::uint64_t, static_cast<unsigned>(Count::count)> values{};
    int last_udp_errno = 0;
    std::uint64_t get(Count c) const
    {
        return values[static_cast<unsigned>(c)];
    }
};

class Meter
{
  public:
    void add(Count c, std::uint64_t n = 1);
    void video_input(NalInfo nal, bool encoder_keyframe);
    void output(bool video, const Delivery &delivery, NalInfo nal = {});
    Totals read() const;

  private:
    std::array<std::atomic<std::uint64_t>, static_cast<unsigned>(Count::count)> counters_{};
    std::atomic<int> last_errno_{0};
};

// Only the control threads write files. The audio/video pumps update Meter;
// they never take the journal lock, write frame bytes or wait for storage.
class Journal
{
  public:
    using Clock = std::uint64_t (*)();
    explicit Journal(std::string directory, Clock clock = nullptr);
    Ticket begin(const Options &options, bool in_voice, bool armed);
    void media_begin(Ticket id, const Options &options);
    void mark(Ticket id, Stage stage, int value = 0);
    void sample(Ticket id, const Totals &totals, Phase phase, int dave_active, bool final = false);
    void end(Ticket id, Stage why);

  private:
    struct Mark
    {
        std::uint64_t first = 0, last = 0, hits = 0, run = 0;
        int value = 0;
    };
    struct Row
    {
        std::uint64_t ms, run, raw, idr, complete, sent_idr, packets, transform_empty, seal_fail,
            send_fail;
        Phase phase;
        int dave, viewers;
    };
    void note(Stage stage, int value, std::uint64_t ms);
    void write(std::uint64_t ms);
    std::mutex mu_;
    std::string dir_;
    Clock clock_;
    Ticket id_ = 0;
    std::uint64_t start_ = 0, last_sample_ = 0, last_write_ = 0, run_ = 0;
    std::int64_t wall_ = 0;
    Options options_{};
    Options media_options_{};
    bool in_voice_ = false, armed_ = false, ended_ = false, rotate_ = false, warned_ = false;
    std::array<Mark, static_cast<unsigned>(Stage::count)> marks_{};
    Totals last_{};
    std::array<Row, 12> rows_{};
    unsigned head_ = 0, size_ = 0;
};

Journal &journal();
} // namespace dc::stream::diag
