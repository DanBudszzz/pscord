// PSCord - Write the latest two Go Live attempts as private, atomic reports.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#include "stream/stream_diagnostics.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#ifndef PSCORD_DIAG_REV
#define PSCORD_DIAG_REV "unknown"
#endif
#ifndef PSCORD_DIAG_DIR
#define PSCORD_DIAG_DIR "/data/ps5discord/diagnostics"
#endif

namespace dc::stream::diag
{
namespace
{
constexpr const char *kStages[] = {"waiting_for_game",
                                   "waiting_for_login",
                                   "gateway_connect_failed",
                                   "voice_requested",
                                   "voice_claimed",
                                   "voice_timeout",
                                   "create_requested",
                                   "create_write_failed",
                                   "create_timeout",
                                   "stream_created",
                                   "server_assigned",
                                   "stream_deleted",
                                   "viewer_count",
                                   "media_start",
                                   "media_ws_connected",
                                   "media_ws_failed",
                                   "media_hello",
                                   "udp_discovered",
                                   "udp_socket_failed",
                                   "udp_discovery_failed",
                                   "session_description",
                                   "transport_key_present",
                                   "video_codec",
                                   "transport_mode",
                                   "dave_transition_invalid",
                                   "capture_opened",
                                   "capture_unavailable",
                                   "capture_ended",
                                   "media_client_connected",
                                   "media_ws_closed",
                                   "media_end",
                                   "gateway_end",
                                   "stop_requested",
                                   "gave_up",
                                   "unmatched_stream_event",
                                   "media_failed",
                                   "remote_handoff"};
constexpr const char *kCounts[] = {"no_video_data",
                                   "privacy_drops",
                                   "video_inputs",
                                   "encoder_keyframes",
                                   "annex_b_frames",
                                   "sps_frames",
                                   "pps_frames",
                                   "idr_frames",
                                   "video_transform_empty",
                                   "video_packets_sent",
                                   "video_bytes_sent",
                                   "video_complete",
                                   "video_idr_complete",
                                   "video_sps_complete",
                                   "video_pps_complete",
                                   "video_partial",
                                   "video_zero",
                                   "video_seal_fail",
                                   "video_send_fail",
                                   "keyframe_requests",
                                   "rtcp_refresh_batches",
                                   "audio_inputs",
                                   "audio_transform_empty",
                                   "audio_packets_sent",
                                   "audio_bytes_sent",
                                   "audio_seal_fail",
                                   "audio_send_fail"};
static_assert(std::size(kStages) == static_cast<unsigned>(Stage::count));
static_assert(std::size(kCounts) == static_cast<unsigned>(Count::count));

std::uint64_t millis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

const char *name(Phase p)
{
    switch (p)
    {
    case Phase::idle:
        return "idle";
    case Phase::connecting:
        return "connecting";
    case Phase::live:
        return "live";
    case Phase::paused:
        return "paused";
    case Phase::failed:
        return "failed";
    }
    return "unknown";
}

// Publish a copy rather than moving 'latest' out of the way: a reader opening
// it during rotation (or a full disk) still sees the last complete report.
bool save_previous(const std::string &current, const std::string &previous)
{
    const int in = ::open(current.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (in < 0)
        return errno == ENOENT;
    struct stat st
    {
    };
    if (::fstat(in, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 128 * 1024)
    {
        ::close(in);
        return false;
    }
    auto tmp = previous + ".tmp-XXXXXX";
    const int out = ::mkstemp(tmp.data());
    if (out < 0)
    {
        ::close(in);
        return false;
    }
    std::array<char, 4096> buf{};
    bool ok = true;
    for (off_t left = st.st_size; left > 0;)
    {
        const auto n = ::read(in, buf.data(), std::min<off_t>(left, buf.size()));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0 || ::write(out, buf.data(), static_cast<std::size_t>(n)) != n)
        {
            ok = false;
            break;
        }
        left -= n;
    }
    ::close(in);
    if (::close(out) != 0 || !ok || ::rename(tmp.c_str(), previous.c_str()) != 0)
    {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}
} // namespace

NalInfo inspect_annex_b(const std::uint8_t *frame, std::size_t size)
{
    NalInfo out;
    // 00 00 01 also matches the tail of the four-byte start code. Only the
    // NAL type is inspected; neither compressed pictures nor audio are saved.
    for (std::size_t i = 2; frame && i + 1 < size; ++i)
    {
        if (frame[i] != 1 || frame[i - 1] != 0 || frame[i - 2] != 0)
            continue;
        out.annex_b = true;
        const unsigned type = frame[++i] & 31u;
        out.sps |= type == 7;
        out.pps |= type == 8;
        out.idr |= type == 5;
        out.dependent |= (type >= 1 && type <= 4) || (type >= 19 && type <= 21);
        if (out.sps && out.pps && out.idr && out.dependent)
            break;
    }
    return out;
}

bool Delivery::udp_result(std::ptrdiff_t written, std::size_t wanted, bool final, int error)
{
    if (written < 0 || static_cast<std::size_t>(written) != wanted)
    {
        ++send_fail;
        last_errno = written < 0 ? error : 0;
        return false;
    }
    ++packets;
    bytes += wanted;
    marker |= final;
    return true;
}

void Meter::add(Count c, std::uint64_t n)
{
    if (n)
        counters_[static_cast<unsigned>(c)].fetch_add(n, std::memory_order_relaxed);
}

void Meter::video_input(NalInfo n, bool key)
{
    add(Count::video_inputs);
    add(Count::encoder_keyframes, key);
    add(Count::annex_b, n.annex_b);
    add(Count::sps, n.sps);
    add(Count::pps, n.pps);
    add(Count::idr, n.idr);
}

void Meter::output(bool video, const Delivery &d, NalInfo nal)
{
    add(video ? Count::video_packets : Count::audio_packets, d.packets);
    add(video ? Count::video_bytes : Count::audio_bytes, d.bytes);
    add(video ? Count::video_seal_fail : Count::audio_seal_fail, d.seal_fail);
    add(video ? Count::video_send_fail : Count::audio_send_fail, d.send_fail);
    if (d.send_fail)
        last_errno_.store(d.last_errno, std::memory_order_relaxed);
    if (video)
    {
        add(d.marker    ? Count::video_complete
            : d.packets ? Count::video_partial
                        : Count::video_zero);
        if (d.marker)
        {
            add(Count::video_idr_complete, nal.idr);
            add(Count::video_sps_complete, nal.sps);
            add(Count::video_pps_complete, nal.pps);
        }
    }
}

Totals Meter::read() const
{
    Totals t;
    for (unsigned i = 0; i < counters_.size(); ++i)
        t.values[i] = counters_[i].load(std::memory_order_relaxed);
    t.last_udp_errno = last_errno_.load(std::memory_order_relaxed);
    return t;
}

Journal::Journal(std::string directory, Clock clock)
    : dir_(std::move(directory)), clock_(clock ? clock : millis)
{
}

Ticket Journal::begin(const Options &options, bool in_voice, bool armed)
{
    std::lock_guard<std::mutex> guard(mu_);
    ++id_;
    start_ = clock_();
    wall_ = std::time(nullptr);
    options_ = options;
    in_voice_ = in_voice;
    armed_ = armed;
    ended_ = false;
    rotate_ = true;
    warned_ = false;
    marks_ = {};
    last_ = {};
    size_ = head_ = 0;
    run_ = last_sample_ = last_write_ = 0;
    write(0);
    return id_;
}

void Journal::note(Stage s, int value, std::uint64_t ms)
{
    auto &m = marks_[static_cast<unsigned>(s)];
    if (!m.hits)
        m.first = ms;
    ++m.hits;
    m.last = ms;
    m.value = value;
    m.run = run_;
}

void Journal::media_begin(Ticket id, const Options &options)
{
    if (!id)
        return;
    std::lock_guard<std::mutex> guard(mu_);
    if (id != id_ || ended_)
        return;
    const auto ms = clock_() - start_;
    ++run_;
    last_ = {};
    media_options_ = options;
    note(Stage::media_start, 0, ms);
    write(ms);
}

void Journal::mark(Ticket id, Stage s, int value)
{
    if (!id)
        return;
    std::lock_guard<std::mutex> guard(mu_);
    if (id != id_)
        return;
    const auto ms = clock_() - start_;
    const bool first = marks_[static_cast<unsigned>(s)].hits == 0;
    if (!first && (s == Stage::wait_game || s == Stage::wait_auth || s == Stage::viewers) &&
        marks_[static_cast<unsigned>(s)].run == run_ &&
        marks_[static_cast<unsigned>(s)].value == value)
        return;
    note(s, value, ms);
    if (first || ms - last_write_ >= 2000)
        write(ms);
}

void Journal::sample(Ticket id, const Totals &t, Phase phase, int dave_active, bool final)
{
    if (!id)
        return;
    std::lock_guard<std::mutex> guard(mu_);
    if (id != id_ || !run_)
        return;
    const auto ms = clock_() - start_;
    if (!final && size_ && ms - last_sample_ < (ms < 60000 ? 2000u : 5000u))
        return;
    last_ = t;
    last_sample_ = ms;
    const Mark &v = marks_[static_cast<unsigned>(Stage::viewers)];
    rows_[head_] = {ms,
                    run_,
                    t.get(Count::video_inputs),
                    t.get(Count::idr),
                    t.get(Count::video_complete),
                    t.get(Count::video_idr_complete),
                    t.get(Count::video_packets),
                    t.get(Count::video_transform_empty),
                    t.get(Count::video_seal_fail),
                    t.get(Count::video_send_fail),
                    phase,
                    dave_active,
                    v.hits ? v.value : -1};
    head_ = (head_ + 1) % rows_.size();
    size_ = std::min<unsigned>(size_ + 1, rows_.size());
    write(ms);
}

void Journal::end(Ticket id, Stage why)
{
    if (!id)
        return;
    std::lock_guard<std::mutex> guard(mu_);
    if (id != id_ || ended_)
        return;
    const auto ms = clock_() - start_;
    ended_ = true;
    note(why, 0, ms);
    write(ms);
}

void Journal::write(std::uint64_t ms)
{
    last_write_ = ms;
    auto warn = [&]
    {
        if (!warned_)
            std::fprintf(stderr, "[stream] cannot save Go Live diagnostic report (errno=%d)\n",
                         errno);
        warned_ = true;
    };
    if (::mkdir(dir_.c_str(), 0700) != 0 && errno != EEXIST)
    {
        warn();
        return;
    }
    struct stat st
    {
    };
    if (::lstat(dir_.c_str(), &st) != 0)
    {
        warn();
        return;
    }
    if (!S_ISDIR(st.st_mode))
    {
        errno = ENOTDIR;
        warn();
        return;
    }
    auto tmp = dir_ + "/.go-live-XXXXXX";
    const int fd = ::mkstemp(tmp.data());
    if (fd < 0)
    {
        warn();
        return;
    }
    FILE *f = ::fdopen(fd, "w");
    if (!f)
    {
        warn();
        ::close(fd);
        ::unlink(tmp.c_str());
        return;
    }
    std::fprintf(f,
                 "{\"schema\":\"pscord.go-live/1\",\"build\":\"%s\",\"attempt\":%" PRIu64
                 ",\"started_unix_s\":%" PRId64 ",\"elapsed_ms\":%" PRIu64
                 ",\"intent_ended\":%s,\"start_mode\":\"%s\",\"voice_target_at_start\":%s,"
                 "\"requested\":{\"source\":\"%s\",\"width\":%u,\"height\":%u,\"fps\":%u,\"bitrate_"
                 "bps\":%u},\"media_run\":%" PRIu64 ",\n\"milestones\":{",
                 PSCORD_DIAG_REV, id_, wall_, ms, ended_ ? "true" : "false",
                 armed_ ? "arm" : "start", in_voice_ ? "true" : "false",
                 options_.source == Source::screen ? "whole_screen" : "game", options_.width,
                 options_.height, options_.fps, options_.bitrate, run_);
    bool comma = false;
    for (unsigned i = 0; i < marks_.size(); ++i)
    {
        const auto &m = marks_[i];
        if (!m.hits)
            continue;
        std::fprintf(f,
                     "%s\"%s\":{\"first_ms\":%" PRIu64 ",\"last_ms\":%" PRIu64 ",\"count\":%" PRIu64
                     ",\"last_run\":%" PRIu64 ",\"value\":%d}",
                     comma ? "," : "", kStages[i], m.first, m.last, m.hits, m.run, m.value);
        comma = true;
    }
    std::fputs("},\n\"media_options\":", f);
    if (run_)
        std::fprintf(
            f, "{\"source\":\"%s\",\"width\":%u,\"height\":%u,\"fps\":%u,\"bitrate_bps\":%u}",
            media_options_.source == Source::game ? "game" : "whole_screen", media_options_.width,
            media_options_.height, media_options_.fps, media_options_.bitrate);
    else
        std::fputs("null", f);
    std::fprintf(f, ",\n\"totals\":{");
    for (unsigned i = 0; i < last_.values.size(); ++i)
        std::fprintf(f, "%s\"%s\":%" PRIu64, i ? "," : "", kCounts[i], last_.values[i]);
    std::fprintf(f, ",\"last_udp_errno\":%d},\n\"recent\":[", last_.last_udp_errno);
    for (unsigned n = 0; n < size_; ++n)
    {
        const Row &r = rows_[(head_ + rows_.size() - size_ + n) % rows_.size()];
        std::fprintf(
            f,
            "%s{\"ms\":%" PRIu64 ",\"run\":%" PRIu64
            ",\"phase\":\"%s\",\"viewers\":%d,\"dave_active\":%d,"
            "\"raw\":%" PRIu64 ",\"idr\":%" PRIu64 ",\"complete\":%" PRIu64 ",\"sent_idr\":%" PRIu64
            ",\"packets\":%" PRIu64 ",\"transform_empty\":%" PRIu64 ",\"seal_fail\":%" PRIu64
            ",\"send_fail\":%" PRIu64 "}",
            n ? "," : "", r.ms, r.run, name(r.phase), r.viewers, r.dave, r.raw, r.idr, r.complete,
            r.sent_idr, r.packets, r.transform_empty, r.seal_fail, r.send_fail);
    }
    std::fputs("],\"viewer_playback\":\"unverified\"}\n", f);
    const bool good = !std::ferror(f);
    const bool closed = std::fclose(f) == 0;
    const auto current = dir_ + "/go-live-latest.json", previous = dir_ + "/go-live-previous.json";
    if (!good || !closed || (rotate_ && !save_previous(current, previous)) ||
        ::rename(tmp.c_str(), current.c_str()) != 0)
    {
        warn();
        ::unlink(tmp.c_str());
        return;
    }
    rotate_ = false;
}

Journal &journal()
{
    static Journal instance(PSCORD_DIAG_DIR);
    return instance;
}
} // namespace dc::stream::diag
