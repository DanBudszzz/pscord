// ps5-discord - Go Live: streams the running game to the voice channel.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/stream_session.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sodium.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "dc/net/websocket.hpp"
#include "stream/rtp_packetizer.hpp"
#include "stream/srtp_frame.hpp"
#include "stream/stream_dave.hpp"
#include "stream/stream_diagnostics.hpp"

extern "C"
{
#include "stream/stream_avcap.h"
#include "stream/stream_log.h"
}

namespace dc::stream
{

using json = nlohmann::json;

namespace
{

constexpr int kHeartsMs = 15000;
constexpr int kRetryCaptureMs = 1500;
// Reopening the encoder is not free: while the Home menu has focus the title
// tap refuses every time, and a 1.5 s loop would hammer the encoder and the
// Resource Arbitrator next to frame generation. Back off, then reset on success.
constexpr int kRetryCaptureMaxMs = 8000;
constexpr int kRetryKeyframeMs = 2000;
constexpr auto kGcmMode = "aead_aes256_gcm_rtpsize";
constexpr auto kXChaChaMode = "aead_xchacha20_poly1305_rtpsize";

std::optional<std::uint64_t> decimal(const std::string &text)
{
    std::uint64_t value = 0;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end ? std::optional(value) : std::nullopt;
}

std::optional<std::uint64_t> unsigned_value(const json &value)
{
    if (value.is_number_unsigned())
        return value.get<std::uint64_t>();
    if (value.is_number_integer())
    {
        const auto n = value.get<std::int64_t>();
        if (n >= 0)
            return std::uint64_t(n);
    }
    return std::nullopt;
}

std::optional<std::uint64_t> unsigned_field(const json &obj, const char *name)
{
    const auto it = obj.find(name);
    return it == obj.end() ? std::nullopt : unsigned_value(*it);
}

std::optional<std::uint16_t> transition_id(const json &obj)
{
    const auto id = unsigned_field(obj, "transition_id");
    if (!id || *id > std::numeric_limits<std::uint16_t>::max())
        return std::nullopt;
    return std::uint16_t(*id);
}

std::uint64_t steady_ms()
{
    return std::uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count());
}

void put_be16(std::uint8_t *p, std::uint16_t v)
{
    p[0] = std::uint8_t(v >> 8);
    p[1] = std::uint8_t(v);
}

void put_be32(std::uint8_t *p, std::uint32_t v)
{
    p[0] = std::uint8_t(v >> 24);
    p[1] = std::uint8_t(v >> 16);
    p[2] = std::uint8_t(v >> 8);
    p[3] = std::uint8_t(v);
}

std::uint16_t be16(const std::uint8_t *p)
{
    return std::uint16_t((std::uint16_t(p[0]) << 8) | p[1]);
}

bool seal_gcm(std::uint8_t *out, std::size_t *out_len, const std::uint8_t *plain, std::size_t len,
              const std::uint8_t *ad, std::size_t ad_len, const std::uint8_t *nonce,
              const std::uint8_t *key)
{
    unsigned long long sealed = 0;
    if (crypto_aead_aes256gcm_encrypt(out, &sealed, plain, len, ad, ad_len, nullptr, nonce, key) !=
        0)
    {
        return false;
    }
    *out_len = std::size_t(sealed);
    return true;
}

bool seal_xchacha(std::uint8_t *out, std::size_t *out_len, const std::uint8_t *plain,
                  std::size_t len, const std::uint8_t *ad, std::size_t ad_len,
                  const std::uint8_t *nonce, const std::uint8_t *key)
{
    unsigned long long sealed = 0;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(out, &sealed, plain, len, ad, ad_len, nullptr,
                                                   nonce, key) != 0)
    {
        return false;
    }
    *out_len = std::size_t(sealed);
    return true;
}

bool send_bin(net::WebSocket &ws, std::uint8_t op, const std::vector<std::uint8_t> &payload)
{
    if (payload.empty())
    {
        return false;
    }
    std::string frame(1, char(op));
    frame.append(reinterpret_cast<const char *>(payload.data()), payload.size());
    return ws.send_binary(frame);
}

// The RTP socket, the SRTP keys and the DAVE encryptor, shared with the pumps.
struct Media
{
    diag::Meter meter;
    int fd = -1;
    sockaddr_in peer{};
    RtpSealer sealer;
    StreamDave *dave = nullptr;
    std::uint32_t video_ssrc = 0;
    std::uint32_t audio_ssrc = 0;
    std::uint32_t rtx_ssrc = 0;
    std::uint16_t video_seq = 0;
    std::uint16_t audio_seq = 0;
    // The RTP session owns the timebase, not the capture handle. Reopening
    // capture on the same SSRC must not reset either media clock.
    const std::uint64_t origin_ms = steady_ms();
    std::uint64_t video_ticks = 0;
    std::uint64_t next_audio_tick = 0;

    std::uint32_t video_time()
    {
        video_ticks = std::max(video_ticks + 1, (steady_ms() - origin_ms) * 90);
        return std::uint32_t(video_ticks);
    }

    std::uint32_t audio_time(bool rebase)
    {
        if (rebase)
            next_audio_tick = std::max(next_audio_tick, (steady_ms() - origin_ms) * 48);
        const auto tick = std::uint32_t(next_audio_tick);
        next_audio_tick += 960; // A capture packet is 20 ms of Opus at 48 kHz.
        return tick;
    }

    bool send(const std::uint8_t *header, std::size_t header_len, const std::uint8_t *payload,
              std::size_t payload_len, diag::Delivery &delivery)
    {
        const auto packet = sealer.seal(header, header_len, payload, payload_len);
        if (packet.empty())
        {
            ++delivery.seal_fail;
            return false;
        }
        const auto sent = ::send(fd, packet.data(), packet.size(), MSG_DONTWAIT);
        const int error = sent < 0 ? errno : 0;
        return delivery.udp_result(sent, packet.size(), header_len >= 2 && (header[1] & 0x80) != 0,
                                   error);
    }
};

const char *phase_name(Phase p)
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

bool poll_rtcp(int fd)
{
    bool keyframe = false;
    std::uint8_t buf[1500];
    for (int i = 0; i < 16; ++i)
    {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 8)
        {
            break;
        }
        // RTCP PSFB (PT=206): FMT=1 is a PLI, FMT=4 a FIR. Both mean "send an
        // IDR now" because a viewer lost the reference frames.
        if (buf[1] == 206 && ((buf[0] & 0x1f) == 1 || (buf[0] & 0x1f) == 4))
        {
            keyframe = true;
        }
    }
    return keyframe;
}

} // namespace

struct Session::Impl
{
    mutable std::mutex mu;
    // start()/stop() are reachable from the daemon's control thread and from
    // the background gateway; joining the same thread twice is undefined.
    std::mutex life;
    Status status;
    Target target;
    Options options;
    diag::Ticket ticket = 0;
    void mark(diag::Stage stage, int value = 0) const
    {
        diag::journal().mark(ticket, stage, value);
    }
    std::atomic<bool> stop{false};
    std::atomic<bool> running{false};
    std::atomic<bool> game_running{false};
    std::atomic<bool> video_dead{false};
    std::atomic<bool> want_keyframe{false};
    std::atomic<bool> pumps_stop{false};
    std::thread thread;

    // Serialize a visibility change with packet emission, not with capture
    // reads or DAVE. A blocked read must never keep the privacy gate open.
    std::mutex publication;
    std::uint64_t generation = 0;
    bool require_game = true;
    bool capture_private = false;
    bool audio_allowed = false;

    struct ReadPermit
    {
        std::uint64_t generation;
        bool audio;
    };

    ReadPermit read_permit()
    {
        std::lock_guard hold(publication);
        return {generation, audio_allowed};
    }

    // The caller of these helpers holds publication.
    void invalidate()
    {
        ++generation;
        audio_allowed = false;
    }

    bool current(ReadPermit permit) const
    {
        return permit.generation == generation && !stop.load() && !pumps_stop.load() &&
               (!require_game || game_running.load());
    }

    void pause_visible_stream()
    {
        if (transition_phase(Phase::live, Phase::paused) ||
            transition_phase(Phase::connecting, Phase::paused))
            slog("[stream] holding media until capture is visible\n");
    }

    void wait_for_new_picture()
    {
        std::lock_guard hold(publication);
        invalidate();
        transition_phase(Phase::live, Phase::connecting);
    }

    Phase phase() const
    {
        std::lock_guard<std::mutex> hold(mu);
        return status.phase;
    }

    void set_phase(Phase next, const std::string &error = {})
    {
        std::lock_guard<std::mutex> hold(mu);
        status.phase = next;
        status.error = error;
    }

    bool transition_phase(Phase from, Phase to)
    {
        std::lock_guard<std::mutex> hold(mu);
        if (status.phase != from)
            return false;
        status.phase = to;
        status.error.clear();
        return true;
    }

    void run();
    void video_pump(Media &media, stream_avcap_t *cap);
    void audio_pump(Media &media, stream_avcap_t *cap);
};

void Session::Impl::video_pump(Media &media, stream_avcap_t *cap)
{
    std::vector<std::uint8_t> raw(kMaxEncodedFrameBytes);
    std::uint64_t video_generation = 0;
    std::uint64_t next_feedback_ms = 0, next_keyframe_ms = 0;
    bool awaiting_idr = true, sent_sps = false, sent_pps = false;

    while (!stop.load(std::memory_order_relaxed) && !pumps_stop.load(std::memory_order_relaxed))
    {
        const auto permit = read_permit();
        if (permit.generation != video_generation)
        {
            video_generation = permit.generation;
            awaiting_idr = true;
            sent_sps = sent_pps = false;
            next_keyframe_ms = 0;
        }
        const auto now = steady_ms();
        bool feedback = false;
        if (now >= next_feedback_ms)
        {
            // The receiver can request a keyframe even when capture has no data.
            next_feedback_ms = now + 20;
            feedback = poll_rtcp(media.fd);
            if (feedback)
                media.meter.add(diag::Count::rtcp_requests);
        }
        if (want_keyframe.exchange(false) || feedback || (awaiting_idr && now >= next_keyframe_ms))
        {
            media.meter.add(diag::Count::keyframe_requests);
            stream_avcap_request_keyframe(cap);
            next_keyframe_ms = now + kRetryKeyframeMs;
        }

        int is_keyframe = 0;
        std::uint64_t pts = 0;
        const int n = stream_avcap_read_video(cap, raw.data(), raw.size(), &is_keyframe, &pts);
        if (n == STREAM_AVCAP_NOTHING)
        {
            media.meter.add(diag::Count::no_video_data);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (n == 0)
        {
            media.meter.add(diag::Count::privacy_drops);
            {
                std::lock_guard hold(publication);
                // Even an explicitly selected screen share respects a provider's
                // privacy signal. Repeated withheld reads don't create new epochs.
                if (permit.generation == generation && !capture_private)
                {
                    capture_private = true;
                    invalidate();
                    pause_visible_stream();
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
            continue;
        }
        if (n < 0 || size_t(n) > raw.size())
        {
            {
                std::lock_guard hold(publication);
                invalidate();
                pause_visible_stream();
            }
            slog("[stream] capture ended (%#x)\n", n);
            video_dead.store(true);
            break;
        }

        {
            std::lock_guard hold(publication);
            if (!current(permit))
            {
                media.meter.add(diag::Count::privacy_drops);
                continue;
            }
            capture_private = false;
            if (transition_phase(Phase::paused, Phase::connecting))
                want_keyframe.store(true);
        }

        const auto nal = diag::inspect_annex_b(raw.data(), size_t(n));
        media.meter.video_input(nal, is_keyframe != 0);
        // Separately delivered parameter sets are useful, but a delta picture
        // or an unconfigured IDR would make the viewer start midway through a GOP.
        if (awaiting_idr)
        {
            const bool configured = (sent_sps || nal.sps) && (sent_pps || nal.pps);
            if (nal.dependent || (nal.idr ? !configured : !nal.sps && !nal.pps))
                continue;
        }
        const auto encrypted = media.dave->encrypt(true, media.video_ssrc, raw.data(), size_t(n));
        if (encrypted.empty())
        {
            media.meter.add(diag::Count::video_transform_empty);
            continue;
        }

        std::lock_guard hold(publication);
        if (!current(permit) || capture_private)
            continue;
        const auto timestamp = media.video_time();
        diag::Delivery delivery;
        packetize_h264(encrypted.data(), encrypted.size(), timestamp, media.video_ssrc,
                       &media.video_seq,
                       [&media, &delivery](const std::uint8_t *header, std::size_t header_len,
                                           const std::uint8_t *payload, std::size_t payload_len)
                       { return media.send(header, header_len, payload, payload_len, delivery); });
        media.meter.output(true, delivery, nal);

        if (delivery.marker && awaiting_idr)
        {
            // Parameter sets can be part of the IDR or arrive before it. Only
            // locally accepted RTP counts here; viewer playback is a separate check.
            sent_sps |= nal.sps;
            sent_pps |= nal.pps;
            if (sent_sps && sent_pps && nal.idr && transition_phase(Phase::connecting, Phase::live))
            {
                awaiting_idr = false;
                audio_allowed = true;
                slog("[stream] submitted decoder startup picture\n");
            }
        }
    }
}

void Session::Impl::audio_pump(Media &media, stream_avcap_t *cap)
{
    std::vector<std::uint8_t> opus(1280);
    auto audio_generation = std::numeric_limits<std::uint64_t>::max();
    bool rebase = true;
    while (!stop.load(std::memory_order_relaxed) && !pumps_stop.load(std::memory_order_relaxed))
    {
        const auto permit = read_permit();
        if (!stream_avcap_ensure_audio(cap))
        {
            // No game audio yet (Home screen): try again in two seconds.
            for (int i = 0; i < 20 && !stop.load(std::memory_order_relaxed) &&
                            !pumps_stop.load(std::memory_order_relaxed);
                 ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }
        const int n = stream_avcap_read_audio_opus(cap, opus.data(), opus.size());
        if (n < 0 || size_t(n) > opus.size())
        {
            slog("[stream] audio capture ended (%d)\n", n);
            break;
        }
        if (n == 0)
        {
            rebase = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        media.meter.add(diag::Count::audio_inputs);
        // Drain capture during the hold so queued audio cannot be sent as new
        // media when the first decodable picture arrives.
        if (!permit.audio)
            continue;
        const auto encrypted = media.dave->encrypt(false, media.audio_ssrc, opus.data(), size_t(n));
        if (encrypted.empty())
        {
            media.meter.add(diag::Count::audio_transform_empty);
            rebase = true;
            continue;
        }
        std::lock_guard hold(publication);
        if (!current(permit) || !audio_allowed)
            continue;
        const auto timestamp = media.audio_time(rebase || audio_generation != permit.generation);
        audio_generation = permit.generation;
        rebase = false;
        diag::Delivery delivery;
        packetize_opus(encrypted.data(), encrypted.size(), timestamp, media.audio_ssrc,
                       &media.audio_seq,
                       [&media, &delivery](const std::uint8_t *header, std::size_t header_len,
                                           const std::uint8_t *payload, std::size_t payload_len)
                       { return media.send(header, header_len, payload, payload_len, delivery); });
        media.meter.output(false, delivery);
    }
}

void Session::Impl::run()
{
    static std::once_flag log_once;
    std::call_once(log_once, [] { stream_log_init("/data/ps5discord/stream.log"); });

    Target t = target;
    Options o = options;
    diag::journal().media_begin(ticket, o);

    // STREAM_SERVER_UPDATE's endpoint is host[:port][/path]; the path is part
    // of the server URL and dropping it makes the server answer 404.
    std::string authority = t.endpoint;
    std::string path = "/";
    if (const auto slash = authority.find('/'); slash != std::string::npos)
    {
        path = authority.substr(slash);
        authority.resize(slash);
    }
    std::string host = authority;
    int port = 443;
    if (const auto colon = authority.rfind(':'); colon != std::string::npos)
    {
        port = std::atoi(authority.c_str() + colon + 1);
        host = authority.substr(0, colon);
    }
    if (path.empty() || path.back() != '/')
    {
        path += '/';
    }
    path += "?v=8";

    net::WebSocket ws;
    if (!ws.connect("wss://" + host + ":" + std::to_string(port) + path,
                    {{"Origin", "https://discord.com"}, {"User-Agent", "PSCord"}}))
    {
        set_phase(Phase::failed, "stream voice connect failed: " + ws.error());
        mark(diag::Stage::ws_failed);
        mark(diag::Stage::media_end);
        slog("[stream] connect failed: %s\n", ws.error().c_str());
        return;
    }
    slog("[stream] voice connected to %s:%d%s\n", host.c_str(), port, path.c_str());
    mark(diag::Stage::ws_connected);

    StreamDave dave;
    Media media;
    media.dave = &dave;

    const auto rtc_server = decimal(t.server_id).value_or(0);
    const std::uint64_t group_id = t.channel_id.empty() ? (rtc_server ? rtc_server - 1 : 0)
                                                        : decimal(t.channel_id).value_or(0);

    ws.send_text(
        json{{"op", 0},
             {"d",
              {{"server_id", t.server_id},
               {"user_id", t.user_id},
               {"session_id", t.session_id},
               {"token", t.token},
               {"video", true},
               {"streams", json::array({{{"type", "video"}, {"rid", "100"}, {"quality", 100}}})},
               {"max_dave_protocol_version", StreamDave::max_version()}}}}
            .dump());

    stream_avcap_cfg_t cfg{};
    cfg.width = o.width;
    cfg.height = o.height;
    cfg.fps = o.fps;
    cfg.bitrate = o.bitrate;
    cfg.audio_bps = o.audio_bitrate;
    cfg.source = o.source == Source::screen ? STREAM_AVCAP_SOURCE_SCREEN : STREAM_AVCAP_SOURCE_GAME;

    stream_avcap_t *cap = nullptr;
    std::thread video;
    std::thread audio;
    bool pumps = false;
    std::uint64_t next_capture_ms = 0;
    std::uint64_t retry_ms = kRetryCaptureMs;
    std::uint64_t heartbeat_ms = kHeartsMs;
    std::uint64_t last_beat = steady_ms();
    std::uint64_t next_video_stats = steady_ms() + 1000;
    std::uint64_t stat_at = steady_ms();
    diag::Totals prev{};
    std::int64_t seq_ack = -1;
    const char *selected_mode = nullptr;
    bool described = false;

    auto handle_dave = [&](StreamDave::Transition transition)
    {
        using Change = StreamDave::Change;
        auto id_message = [&](int op) {
            return ws.send_text(json{{"op", op}, {"d", {{"transition_id", transition.id}}}}.dump());
        };
        switch (transition.change)
        {
        case Change::ready:
            if (!id_message(23))
                break;
            return true;
        case Change::active:
            want_keyframe.store(true);
            return true;
        case Change::invalid:
        case Change::waiting:
            wait_for_new_picture();
            if (transition.change == Change::waiting)
                return true;
            mark(diag::Stage::dave_invalid);
            if (!id_message(31) || !send_bin(ws, 26, dave.recover()))
                break;
            return true;
        case Change::ignored:
            return true;
        }
        set_phase(Phase::failed, "Could not finish DAVE stream negotiation");
        return false;
    };

    auto stop_pumps = [&]
    {
        if (!pumps)
        {
            return;
        }
        {
            std::lock_guard hold(publication);
            pumps_stop.store(true);
            invalidate();
        }
        video.join();
        audio.join();
        pumps_stop.store(false);
        pumps = false;
    };

    auto start_pumps = [&]
    {
        cap = stream_avcap_open(&cfg);
        if (cap == nullptr)
        {
            mark(diag::Stage::capture_unavailable, game_running.load() ? 1 : 0);
            set_phase(Phase::paused, "waiting for a game");
            next_capture_ms = steady_ms() + retry_ms;
            retry_ms = std::min<std::uint64_t>(retry_ms * 2, kRetryCaptureMaxMs);
            return;
        }
        video_dead.store(false);
        mark(diag::Stage::capture_open, game_running.load() ? 1 : 0);
        pumps_stop.store(false);
        {
            std::lock_guard hold(publication);
            capture_private = false;
            invalidate();
            set_phase(require_game && !game_running.load() ? Phase::paused : Phase::connecting);
        }
        video = std::thread([this, &media, cap] { video_pump(media, cap); });
        audio = std::thread([this, &media, cap] { audio_pump(media, cap); });
        pumps = true;
        next_capture_ms = 0;
        retry_ms = kRetryCaptureMs;
        slog("[stream] capture open at %ux%u@%u, %u bps (%s)\n", o.width, o.height, o.fps,
             o.bitrate, o.source == Source::screen ? "whole screen" : "game");
    };

    while (!stop.load(std::memory_order_relaxed))
    {
        const std::uint64_t now = steady_ms();
        if (now - last_beat >= heartbeat_ms)
        {
            ws.send_text(
                json{{"op", 3},
                     {"d", {{"t", std::uint64_t(std::time(nullptr)) * 1000}, {"seq_ack", seq_ack}}}}
                    .dump());
            last_beat = now;
        }

        if (now >= next_video_stats)
        {
            next_video_stats = now + 1000;
            const auto totals = media.meter.read();
            const int active = dave.active_version();
            const auto dt = std::max<std::uint64_t>(now - stat_at, 1);
            const auto frames = totals.get(diag::Count::video_complete);
            const auto fps =
                std::uint32_t((frames - prev.get(diag::Count::video_complete)) * 1000 / dt);
            const auto kbps = std::uint32_t(
                (totals.get(diag::Count::video_bytes) - prev.get(diag::Count::video_bytes)) * 8 /
                dt);
            const Phase phase_now = phase();
            {
                std::lock_guard<std::mutex> hold(mu);
                status.frames = std::uint32_t(frames);
                status.keyframes = std::uint32_t(totals.get(diag::Count::video_idr_complete));
                status.audio_packets = std::uint32_t(totals.get(diag::Count::audio_packets));
                status.dave = active > 0;
                status.fps = fps;
                status.kbps = kbps;
            }
            diag::journal().sample(ticket, totals, phase_now, active);
            prev = totals;
            stat_at = now;
            slog("[stream] video frames=%u fps=%u kbps=%u phase=%s\n", std::uint32_t(frames), fps,
                 kbps, phase_name(phase_now));
        }

        if (pumps && video_dead.load())
        {
            mark(diag::Stage::capture_ended);
            stop_pumps();
            if (cap != nullptr)
            {
                stream_avcap_close(cap);
                cap = nullptr;
            }
            set_phase(Phase::paused);
            next_capture_ms = now + retry_ms;
            retry_ms = std::min<std::uint64_t>(retry_ms * 2, kRetryCaptureMaxMs);
            slog("[stream] game closed, waiting for the next one (next try in %llu ms)\n",
                 (unsigned long long)(next_capture_ms - now));
        }
        else if (!pumps && next_capture_ms != 0 && now >= next_capture_ms)
        {
            start_pumps();
        }

        std::string frame;
        const auto result = ws.receive(frame, 100);
        if (result == net::WebSocket::Result::closed)
        {
            mark(diag::Stage::ws_closed, ws.close_code());
            if (!stop.load(std::memory_order_relaxed))
                set_phase(Phase::failed, "Stream media connection closed");
            slog("[stream] voice ws closed (%d)\n", ws.close_code());
            break;
        }
        if (result == net::WebSocket::Result::timeout)
        {
            continue;
        }

        if (ws.binary())
        {
            if (frame.size() < 3)
            {
                continue;
            }
            const auto *bytes = reinterpret_cast<const std::uint8_t *>(frame.data());
            seq_ack = be16(bytes);
            const std::uint8_t op = bytes[2];
            const std::uint8_t *payload = bytes + 3;
            const std::size_t len = frame.size() - 3;
            if (op == 25)
            {
                dave.set_external_sender(payload, len);
            }
            else if (op == 27)
            {
                const auto commit = dave.proposals(payload, len);
                if (!commit.empty() && !send_bin(ws, 28, commit))
                {
                    set_phase(Phase::failed, "Could not send the DAVE stream commit");
                    break;
                }
            }
            else if (op == 29 || op == 30)
            {
                const auto transition =
                    op == 29 ? dave.on_commit(payload, len) : dave.on_welcome(payload, len);
                if (!handle_dave(transition))
                    break;
            }
            continue;
        }

        json message = json::parse(frame, nullptr, false);
        if (message.is_discarded() || !message.is_object())
        {
            continue;
        }
        if (message.contains("seq") && message["seq"].is_number_integer())
        {
            seq_ack = message["seq"].get<std::int64_t>();
        }
        const auto op = unsigned_field(message, "op");
        const json &d = message.contains("d") ? message["d"] : json::object();
        if (!d.is_object())
            continue;

        if (op == 8) // HELLO
        {
            mark(diag::Stage::hello);
            const int interval = int(d.value("heartbeat_interval", 13750.0));
            heartbeat_ms = std::uint64_t(interval > 0 ? interval : kHeartsMs);
            last_beat = steady_ms();
            slog("[stream] voice hello, heartbeat %d ms\n", interval);
        }
        else if (op == 2) // READY
        {
            if (selected_mode)
                continue; // SELECT_PROTOCOL is sent only once for this connection.
            const auto modes = d.find("modes");
            const auto offers = [modes, &d](const char *mode)
            {
                return modes != d.end() && modes->is_array() &&
                       std::find(modes->begin(), modes->end(), mode) != modes->end();
            };
            const bool aes = offers(kGcmMode) && crypto_aead_aes256gcm_is_available() != 0;
            if (!aes && !offers(kXChaChaMode))
            {
                set_phase(Phase::failed, "No supported stream transport cipher offered");
                mark(diag::Stage::transport_mode, 0);
                break;
            }
            const std::string ip = d.value("ip", std::string());
            const int sfu_port = d.value("port", 0);
            media.audio_ssrc = d.value("ssrc", 0u);
            media.video_ssrc = media.audio_ssrc + 1;
            media.rtx_ssrc = media.video_ssrc + 1;
            if (d.contains("streams") && d["streams"].is_array() && !d["streams"].empty())
            {
                media.video_ssrc = d["streams"][0].value("ssrc", media.audio_ssrc + 1);
                media.rtx_ssrc = d["streams"][0].value("rtx_ssrc", media.video_ssrc + 1);
            }
            slog("[stream] sfu %s:%d video_ssrc=%u audio_ssrc=%u\n", ip.c_str(), sfu_port,
                 media.video_ssrc, media.audio_ssrc);

            media.fd = ::socket(AF_INET, SOCK_DGRAM, 0);
            media.peer.sin_family = AF_INET;
            media.peer.sin_port = htons(std::uint16_t(sfu_port));
            if (media.fd < 0 || ::inet_pton(AF_INET, ip.c_str(), &media.peer.sin_addr) != 1 ||
                ::connect(media.fd, reinterpret_cast<sockaddr *>(&media.peer),
                          sizeof(media.peer)) != 0)
            {
                set_phase(Phase::failed, "stream UDP socket failed");
                mark(diag::Stage::udp_failed);
                break;
            }
            timeval tv{1, 0};
            ::setsockopt(media.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            // IP discovery: the SFU must see our public address, not the
            // console's LAN one.
            std::string address;
            int external_port = 0;
            for (int attempt = 0; attempt < 3 && address.empty(); ++attempt)
            {
                std::uint8_t request[74] = {};
                put_be16(request, 1);
                put_be16(request + 2, 70);
                put_be32(request + 4, media.audio_ssrc);
                ::send(media.fd, request, sizeof(request), 0);
                std::uint8_t reply[74];
                const ssize_t n = ::recv(media.fd, reply, sizeof(reply), 0);
                if (n == 74 && reply[0] == 0 && reply[1] == 2)
                {
                    address.assign(reinterpret_cast<const char *>(reply + 8),
                                   strnlen(reinterpret_cast<const char *>(reply + 8), 64));
                    external_port = int((std::uint16_t(reply[72]) << 8) | reply[73]);
                }
            }
            if (address.empty())
            {
                set_phase(Phase::failed, "stream IP discovery failed");
                mark(diag::Stage::discovery_failed);
                break;
            }

            mark(diag::Stage::udp_ready);
            selected_mode = aes ? kGcmMode : kXChaChaMode;
            media.sealer.set_cipher(aes ? seal_gcm : seal_xchacha);
            json codecs = json::array();
            codecs.push_back({{"name", "opus"},
                              {"type", "audio"},
                              {"priority", 1000},
                              {"payload_type", kPayloadOpus}});
            codecs.push_back({{"name", "H264"},
                              {"type", "video"},
                              {"priority", 1000},
                              {"payload_type", kPayloadH264},
                              {"rtx_payload_type", 104},
                              {"encode", true},
                              {"decode", true}});
            if (!ws.send_text(json{
                    {"op", 1},
                    {"d",
                     {{"protocol", "udp"},
                      {"data",
                       {{"address", address}, {"port", external_port}, {"mode", selected_mode}}},
                      {"codecs",
                       codecs}}}}.dump()))
            {
                set_phase(Phase::failed, "Could not select the stream transport");
                break;
            }
        }
        else if (op == 4) // SESSION_DESCRIPTION
        {
            if (described)
                continue; // Do not reset nonce counters or start a second pair of pumps.
            const auto negotiated = unsigned_field(d, "dave_protocol_version");
            if (!negotiated || *negotiated > std::uint64_t(StreamDave::max_version()))
            {
                set_phase(Phase::failed, "Missing or unsupported DAVE stream version");
                break;
            }
            const int version = int(*negotiated);
            mark(diag::Stage::description, version);
            const auto codec = d.find("video_codec");
            const int video_codec = codec == d.end() || !codec->is_string()  ? 0
                                    : (*codec == "H264" || *codec == "h264") ? 1
                                                                             : 2;
            mark(diag::Stage::video_codec, video_codec);
            const auto mode = d.find("mode");
            const bool confirmed = selected_mode && mode != d.end() && *mode == selected_mode;
            mark(diag::Stage::transport_mode, !confirmed ? 0 : *mode == kGcmMode ? 1 : 2);

            std::array<std::uint8_t, 32> key{};
            const auto secret = d.find("secret_key");
            bool valid_key =
                secret != d.end() && secret->is_array() && secret->size() == key.size();
            if (valid_key)
            {
                for (std::size_t i = 0; i < key.size(); ++i)
                {
                    const auto byte = unsigned_value((*secret)[i]);
                    if (!byte || *byte > 255)
                    {
                        valid_key = false;
                        break;
                    }
                    key[i] = std::uint8_t(*byte);
                }
            }
            if (!confirmed || !valid_key)
            {
                mark(diag::Stage::transport_key, 0);
                set_phase(Phase::failed, "Discord did not confirm a usable stream transport");
                break;
            }
            media.sealer.set_key(key.data());
            mark(diag::Stage::transport_key, 1);
            if (video_codec == 2)
            {
                set_phase(Phase::failed, "Discord selected a stream codec other than H.264");
                break;
            }
            described = true;

            const auto key_package =
                dave.init(version, group_id, t.user_id, media.video_ssrc, media.audio_ssrc);
            if (version > 0 && !send_bin(ws, 26, key_package))
            {
                mark(diag::Stage::dave_invalid);
                set_phase(Phase::failed, "Could not initialize DAVE stream keys");
                break;
            }
            ws.send_text(
                json{{"op", 5}, {"d", {{"speaking", 2}, {"delay", 0}, {"ssrc", media.audio_ssrc}}}}
                    .dump());
            json stream = {
                {"type", "video"},
                {"rid", "100"},
                {"ssrc", media.video_ssrc},
                {"active", true},
                {"quality", 100},
                {"rtx_ssrc", media.rtx_ssrc},
                {"max_bitrate", int(o.bitrate)},
                {"max_framerate", int(o.fps)},
                {"max_resolution",
                 {{"type", "fixed"}, {"width", int(o.width)}, {"height", int(o.height)}}}};
            ws.send_text(json{{"op", 12},
                              {"d",
                               {{"audio_ssrc", media.audio_ssrc},
                                {"video_ssrc", media.video_ssrc},
                                {"rtx_ssrc", media.rtx_ssrc},
                                {"streams", json::array({stream})}}}}
                             .dump());
            start_pumps();
        }
        else if (op == 11) // CLIENTS_CONNECT
        {
            mark(diag::Stage::viewer_connected);
            for (const auto &id : d.value("user_ids", json::array()))
            {
                if (id.is_string())
                {
                    dave.add_user(id.get<std::string>());
                }
            }
            want_keyframe.store(true);
        }
        else if (op == 13) // CLIENT_DISCONNECT
        {
            dave.remove_user(d.value("user_id", std::string()));
        }
        else if (op == 21 && described) // DAVE_PREPARE_TRANSITION
        {
            const auto id = transition_id(d);
            const auto version = unsigned_field(d, "protocol_version");
            if (id && version && *version <= std::uint64_t(StreamDave::max_version()) &&
                !handle_dave(dave.prepare_transition(*id, int(*version))))
                break;
        }
        else if (op == 22 && described) // DAVE_EXECUTE_TRANSITION
        {
            if (const auto id = transition_id(d); id && !handle_dave(dave.execute_transition(*id)))
                break;
        }
        else if (op == 24 && described) // DAVE_PREPARE_EPOCH
        {
            const auto version = unsigned_field(d, "protocol_version");
            const auto field = d.find("epoch");
            if (!version || *version == 0 || *version > std::uint64_t(StreamDave::max_version()) ||
                field == d.end())
                continue;
            const auto epoch = field->is_string() ? decimal(field->get_ref<const std::string &>())
                                                  : unsigned_value(*field);
            if (epoch && *epoch > 0)
            {
                const auto key_package = dave.prepare_epoch(*epoch, int(*version));
                if (*epoch == 1 && !send_bin(ws, 26, key_package))
                {
                    set_phase(Phase::failed, "Could not send the new DAVE stream key package");
                    break;
                }
            }
        }
    }

    stop_pumps();
    mark(diag::Stage::media_end);
    diag::journal().sample(ticket, media.meter.read(), phase(), dave.active_version(), true);
    if (cap != nullptr)
    {
        stream_avcap_close(cap);
    }
    if (media.fd >= 0)
    {
        ::close(media.fd);
    }
    ws.close();
    slog("[stream] session ended\n");
}

Session &Session::instance()
{
    static Session session;
    return session;
}

Session::Session() : impl_(new Impl)
{
}

Session::~Session() = default;

bool Session::running() const
{
    return impl_->running.load();
}

bool Session::start(const Target &target, const Options &options, std::uint64_t diagnostic_attempt)
{
    std::lock_guard<std::mutex> life(impl_->life);
    if (impl_->running.load())
    {
        return false;
    }
    impl_->target = target;
    impl_->options = options;
    impl_->ticket = diagnostic_attempt;
    impl_->stop.store(false);
    impl_->video_dead.store(false);
    impl_->want_keyframe.store(false);
    {
        std::lock_guard hold(impl_->publication);
        impl_->require_game = options.source == Source::game;
        impl_->game_running.store(false);
        impl_->capture_private = false;
        impl_->invalidate();
    }
    {
        std::lock_guard<std::mutex> hold(impl_->mu);
        impl_->status = Status{};
        impl_->status.phase = Phase::connecting;
    }
    impl_->running.store(true);
    impl_->thread = std::thread([impl = impl_.get()] { impl->run(); });
    return true;
}

void Session::stop()
{
    std::lock_guard<std::mutex> life(impl_->life);
    if (!impl_->running.load())
    {
        return;
    }
    impl_->stop.store(true);
    if (impl_->thread.joinable())
    {
        impl_->thread.join();
    }
    impl_->running.store(false);
    {
        std::lock_guard<std::mutex> hold(impl_->mu);
        impl_->status = Status{};
    }
}

Status Session::status() const
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    return impl_->status;
}

void Session::set_game_running(bool running)
{
    std::lock_guard hold(impl_->publication);
    if (impl_->game_running.exchange(running) != running && impl_->require_game)
    {
        impl_->invalidate();
        if (!running)
            impl_->pause_visible_stream();
    }
}

} // namespace dc::stream
