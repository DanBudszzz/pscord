// PSCord - Exercise the real sender against an offline capture fixture and a loopback RTP sink.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#include "dc/net/websocket.hpp"
#include "stream/rtp_packetizer.hpp"
#include "stream/stream_dave.hpp"
#include "stream/stream_diagnostics.hpp"
extern "C"
{
#include "stream/stream_avcap.h"
#include "stream/stream_log.h"
}

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <nlohmann/json.hpp>
#include <sodium.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace
{
using namespace std::chrono_literals;
using json = nlohmann::json;
std::string mode;
int port;
constexpr auto kMode = "aead_xchacha20_poly1305_rtpsize";
std::atomic<unsigned> reads{}, markers{}, keyframe_requests{}, startup_step{};
std::atomic<unsigned> selects{}, descriptions{};
std::atomic<unsigned> key_packages{}, invalid_reports{}, prepared{}, executed{};
std::atomic<unsigned> capture_opens{}, video_packets{}, audio_reads{}, audio_packets{},
    private_audio{};
std::atomic<std::uint32_t> last_video_time{}, last_audio_time{};
std::atomic<bool> confirmed_hold{}, video_latched{}, audio_latched{}, release_old_audio{};
constexpr unsigned kFrames = 8;
// Synthetic Annex-B headers only. This test observes packet delivery, not decoder playback.
constexpr std::uint8_t kAccessUnit[] = {0, 0,    0,    1, 0x67, 0x11, 0,    0,
                                        1, 0x68, 0x22, 0, 0,    1,    0x65, 0x33};
constexpr std::uint8_t kSps[] = {0, 0, 1, 0x67, 0x11};
constexpr std::uint8_t kPps[] = {0, 0, 1, 0x68, 0x22};
constexpr std::uint8_t kIdr[] = {0, 0, 1, 0x65, 0x33};
constexpr std::uint8_t kDelta[] = {0, 0, 1, 0x61, 0x44};
constexpr std::uint8_t kPrivateAudio = 0x55;

bool hold_case()
{
    return mode == "privacy-reopen" || mode == "focus-hold";
}

std::uint32_t rtp_time(const std::uint8_t *p)
{
    return (std::uint32_t(p[4]) << 24) | (std::uint32_t(p[5]) << 16) | (std::uint32_t(p[6]) << 8) |
           p[7];
}

void receive_packets(int fd, const std::atomic<bool> &done)
{
    while (!done.load())
    {
        std::uint8_t buf[2048]{};
        sockaddr_in peer{};
        socklen_t len = sizeof(peer);
        const auto n =
            ::recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&peer), &len);
        if (n == 74 && buf[0] == 0 && buf[1] == 1)
        {
            buf[1] = 2;
            std::memcpy(buf + 8, "127.0.0.1", 10);
            std::memcpy(buf + 72, &peer.sin_port, 2);
            assert(::sendto(fd, buf, 74, 0, reinterpret_cast<sockaddr *>(&peer), len) == 74);
            if (mode == "no-input")
            {
                // A receiver can ask for a keyframe while the encoder returns no frames.
                const std::uint8_t pli[] = {0x81, 206, 0, 2, 0, 0, 0, 1, 0, 0, 0, 11};
                assert(::sendto(fd, pli, sizeof(pli), 0, reinterpret_cast<sockaddr *>(&peer),
                                len) == sizeof(pli));
            }
        }
        else if (n >= 12 && buf[0] == 0x80 && (buf[1] & 0x7f) == dc::stream::kPayloadH264)
        {
            ++video_packets;
            if ((buf[1] & 0x80) != 0)
            {
                last_video_time = rtp_time(buf);
                ++markers;
            }
        }
        else if (n >= 32 && buf[0] == 0x80 && (buf[1] & 0x7f) == dc::stream::kPayloadOpus)
        {
            std::uint8_t nonce[24]{}, key[32], clear[2048];
            std::memset(key, 12, sizeof(key));
            std::memcpy(nonce, buf + n - 4, 4);
            unsigned long long size = 0;
            assert(crypto_aead_xchacha20poly1305_ietf_decrypt(clear, &size, nullptr, buf + 12,
                                                              n - 16, buf, 12, nonce, key) == 0);
            assert(size == 4);
            if (clear[1] == kPrivateAudio)
                ++private_audio;
            last_audio_time = rtp_time(buf);
            ++audio_packets;
        }
    }
}
} // namespace

namespace dc::net
{
TlsStream::~TlsStream() = default;
bool WebSocket::connect(const std::string &, const Headers &)
{
    return true;
}
bool WebSocket::send_text(const std::string &wire)
{
    const auto message = json::parse(wire);
    if (message["op"] == 0)
        assert(message["d"]["max_dave_protocol_version"] == 1);
    if (message["op"] == 1)
    {
        assert(message["d"]["data"]["mode"] == kMode);
        ++selects;
    }
    if (message["op"] == 31)
    {
        assert(mode == "dave-recovery" && message["d"]["transition_id"] == 37);
        ++invalid_reports;
    }
    if (message["op"] == 23)
    {
        assert(mode == "dave-recovery" && message["d"]["transition_id"] == 9);
        ++prepared;
    }
    return true;
}
bool WebSocket::send_binary(const std::string &wire)
{
    assert(wire.size() == 2 && wire.front() == 26);
    const auto count = ++key_packages;
    if (count == 2)
        assert(mode == "dave-recovery" && invalid_reports == 1 && wire.back() == 2);
    return true;
}
void WebSocket::close()
{
}
WebSocket::Result WebSocket::receive(std::string &out, int)
{
    static unsigned step = 0;
    binary_ = false;
    switch (step++)
    {
    case 0:
        out = R"({"op":8,"d":{"heartbeat_interval":14000}})";
        break;
    case 1:
    case 2:
        out = json{{"op", 2},
                   {"d", {{"ip", "127.0.0.1"}, {"port", port}, {"ssrc", 10}, {"modes", {kMode}}}}}
                  .dump();
        break;
    case 3:
    case 4:
    {
        json d{{"secret_key", std::vector<int>(32, mode == "invalid-key" ? 256 : 12)},
               {"mode", kMode},
               {"video_codec", "H264"}};
        if (mode != "missing-dave")
            d["dave_protocol_version"] = mode == "no-transform" || mode == "dave-recovery" ? 1 : 0;
        out = json{{"op", 4}, {"d", std::move(d)}}.dump();
        break;
    }
    case 5:
    case 6:
    case 7:
    case 8:
    case 9:
    case 10:
        if (mode == "dave-recovery")
        {
            constexpr const char *script[] = {
                R"({"op":21,"d":{"transition_id":41}})",
                nullptr, // Rejected welcome; must report the ID and send a fresh key package.
                R"({"op":24,"d":{"epoch":"1","protocol_version":1}})",
                R"({"op":21,"d":{"transition_id":9,"protocol_version":1}})",
                R"({"op":22,"d":{"transition_id":65545}})", // Must not wrap to 9.
                R"({"op":22,"d":{"transition_id":9}})",
            };
            const auto line = script[step - 6];
            if (line)
                out = line;
            else
            {
                out = std::string({0, 1, 30, 0, 37});
                binary_ = true;
            }
            break;
        }
        [[fallthrough]];
    default:
        if (mode == "ws-close" && reads.load() > kFrames)
        {
            close_code_ = 1006;
            return Result::closed;
        }
        std::this_thread::sleep_for(4ms);
        return Result::timeout;
    }
    return Result::message;
}
} // namespace dc::net

struct stream_avcap
{
};
extern "C"
{
    void stream_log_init(const char *)
    {
    }
    void slog(const char *, ...)
    {
    }
    stream_avcap_t *stream_avcap_open(const stream_avcap_cfg_t *)
    {
        static stream_avcap_t cap;
        ++capture_opens;
        return &cap;
    }
    void stream_avcap_close(stream_avcap_t *)
    {
    }
    void stream_avcap_request_keyframe(stream_avcap_t *)
    {
        ++keyframe_requests;
    }
    int stream_avcap_read_video(stream_avcap_t *, std::uint8_t *out, size_t cap, int *key,
                                std::uint64_t *pts)
    {
        const auto seq = ++reads;
        if (hold_case())
        {
            static bool initial = false, delta = false, resumed = false;
            const auto step = startup_step.load();
            if (step == 1 && mode == "privacy-reopen")
                return 0;
            if (step == 2 && mode == "privacy-reopen" && capture_opens == 1)
                return -1;
            const std::uint8_t *unit = kAccessUnit;
            std::size_t size = sizeof(kAccessUnit);
            if (step == 0 && !initial)
                initial = true;
            else if (step == 1)
            {
                // Focus comes back before this old picture finishes reading.
                video_latched = true;
                while (startup_step.load() < 3)
                    std::this_thread::sleep_for(1ms);
            }
            else if (step == 3 && !delta)
            {
                delta = true;
                unit = kDelta;
                size = sizeof(kDelta);
            }
            else if (step == 4 && !resumed)
                resumed = true;
            else
                return STREAM_AVCAP_NOTHING;
            assert(cap >= size);
            std::memcpy(out, unit, size);
            *key = unit != kDelta;
            *pts = seq * 33333;
            return int(size);
        }
        if (mode == "late-keyframe")
        {
            static unsigned units = 0;
            // A lone IDR is insufficient. The next usable picture follows
            // the two parameter sets, each delivered in its own unit.
            constexpr const std::uint8_t *order[] = {kIdr, kSps, kPps, kIdr};
            if (units > startup_step.load() || units >= std::size(order))
                return STREAM_AVCAP_NOTHING;
            assert(cap >= sizeof(kIdr));
            *key = units == 0 || units == 3;
            std::memcpy(out, order[units++], sizeof(kIdr));
            *pts = seq * 33333;
            return sizeof(kIdr);
        }
        if (mode == "resume")
        {
            static unsigned units = 0;
            const auto step = startup_step.load();
            if (units == 1 && step == 0)
                return 0; // No picture while the Home screen has focus.
            if (units > step)
                return STREAM_AVCAP_NOTHING;
            const auto *unit = units == 1 ? kDelta : kAccessUnit;
            const auto size = units == 1 ? sizeof(kDelta) : sizeof(kAccessUnit);
            assert(cap >= size);
            *key = units++ != 1;
            std::memcpy(out, unit, size);
            *pts = seq * 33333;
            return int(size);
        }
        if (mode == "dave-recovery")
        {
            static unsigned frames = 0;
            if (executed == 0 || frames >= kFrames)
                return STREAM_AVCAP_NOTHING;
            ++frames;
        }
        else if (mode == "no-input" || seq > kFrames)
            return STREAM_AVCAP_NOTHING;
        assert(cap >= sizeof(kAccessUnit));
        std::memcpy(out, kAccessUnit, sizeof(kAccessUnit));
        *key = 1;
        *pts = seq * 33333;
        return sizeof(kAccessUnit);
    }
    int stream_avcap_ensure_audio(stream_avcap_t *)
    {
        return hold_case() ? 1 : 0;
    }
    int stream_avcap_read_audio_opus(stream_avcap_t *, std::uint8_t *out, size_t cap)
    {
        const auto step = startup_step.load();
        if (step == 3 && !audio_latched.exchange(true))
        {
            // This read began during the hold but returns after the new IDR.
            while (!release_old_audio.load())
                std::this_thread::sleep_for(1ms);
        }
        std::this_thread::sleep_for(10ms);
        const bool withheld = (step == 1 && confirmed_hold.load()) || step == 2 || step == 3;
        const std::uint8_t packet[] = {0xf8, withheld ? kPrivateAudio : std::uint8_t(0x12), 0x34,
                                       0x56};
        assert(cap >= sizeof(packet));
        std::memcpy(out, packet, sizeof(packet));
        ++audio_reads;
        return sizeof(packet);
    }
}

namespace dc::stream
{
struct StreamDave::Impl
{
};
StreamDave::StreamDave() = default;
StreamDave::~StreamDave() = default;
int StreamDave::max_version()
{
    return 1;
}
std::vector<std::uint8_t> StreamDave::init(int version, std::uint64_t, const std::string &,
                                           std::uint32_t, std::uint32_t)
{
    ++descriptions;
    return version > 0 ? std::vector<std::uint8_t>{1} : std::vector<std::uint8_t>{};
}
void StreamDave::add_user(const std::string &)
{
}
void StreamDave::remove_user(const std::string &)
{
}
void StreamDave::set_external_sender(const std::uint8_t *, size_t)
{
}
std::vector<std::uint8_t> StreamDave::proposals(const std::uint8_t *, size_t)
{
    return {};
}
StreamDave::Transition StreamDave::on_commit(const std::uint8_t *, size_t)
{
    return {};
}
StreamDave::Transition StreamDave::on_welcome(const std::uint8_t *payload, size_t size)
{
    assert(mode == "dave-recovery" && size == 2 && payload[1] == 37);
    return {37, Change::invalid};
}
StreamDave::Transition StreamDave::prepare_transition(std::uint16_t id, int version)
{
    assert(mode == "dave-recovery" && id == 9 && version == 1);
    return {id, Change::ready};
}
StreamDave::Transition StreamDave::execute_transition(std::uint16_t id)
{
    assert(mode == "dave-recovery" && id == 9 && prepared == 1 && executed == 0);
    ++executed;
    return {id, Change::active};
}
std::vector<std::uint8_t> StreamDave::prepare_epoch(std::uint64_t epoch, int version)
{
    assert(mode == "dave-recovery" && epoch == 1 && version == 1 && key_packages == 2);
    return {3};
}
std::vector<std::uint8_t> StreamDave::recover()
{
    assert(mode == "dave-recovery" && key_packages == 1 && invalid_reports == 1);
    return {2};
}
std::vector<std::uint8_t> StreamDave::encrypt(bool, std::uint32_t, const std::uint8_t *data,
                                              size_t n)
{
    return mode == "no-transform" ? std::vector<std::uint8_t>{}
                                  : std::vector<std::uint8_t>(data, data + n);
}
int StreamDave::active_version() const
{
    return executed == 0 ? 0 : 1;
}
} // namespace dc::stream

int main(int argc, char **argv)
{
    assert(argc == 2);
    mode = argv[1];
    assert(sodium_init() >= 0);
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len) == 0);
    port = ntohs(addr.sin_port);
    timeval tv{0, 100000};
    assert(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
    std::atomic<bool> done{false};
    std::thread sink(receive_packets, fd, std::cref(done));
    using namespace dc::stream;
    auto &j = diag::journal();
    const auto id = j.begin({}, true, false);
    j.mark(id, diag::Stage::create_requested);
    j.mark(id, diag::Stage::created, 1);
    j.mark(id, diag::Stage::assigned, 1);
    j.mark(id, diag::Stage::viewers, 1);
    Target target{"media.invalid/do-not-export",
                  "TEST-TOKEN-DO-NOT-LOG",
                  "100001",
                  "100002",
                  "TEST-SESSION-DO-NOT-LOG",
                  "100003"};
    auto &ss = Session::instance();
    Options options;
    if (mode == "privacy-reopen")
        options.source = Source::screen; // The provider can withhold even an explicit screen share.
    assert(ss.start(target, options, id));
    ss.set_game_running(true);
    const bool rejected = mode == "invalid-key" || mode == "missing-dave";
    auto await = [](auto observed)
    {
        const auto until = std::chrono::steady_clock::now() + 4s;
        while (!observed() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(4ms);
        assert(observed());
    };
    if (hold_case())
    {
        await([&]
              { return markers == 1 && ss.status().phase == Phase::live && audio_packets >= 3; });
        const auto before_audio = last_audio_time.load();
        const auto before_video = last_video_time.load();
        const auto before_packets = video_packets.load();
        if (mode == "focus-hold")
            ss.set_game_running(false);
        startup_step = 1;
        await([&] { return ss.status().phase == Phase::paused; });
        confirmed_hold = true;
        const auto reads_before_hold = audio_reads.load();
        await(
            [&] {
                return audio_reads > reads_before_hold + 5 &&
                       (mode != "focus-hold" || video_latched);
            });
        assert(private_audio == 0 && video_packets == before_packets);

        startup_step = 2;
        if (mode == "privacy-reopen")
            await([] { return capture_opens == 2; });
        else
            ss.set_game_running(true);
        const auto resume_reads = reads.load();
        startup_step = 3;
        await([&] { return reads > resume_reads + 5 && audio_latched.load(); });
        assert(video_packets == before_packets && private_audio == 0);
        startup_step = 4;
        await([&] { return markers == 2 && ss.status().phase == Phase::live; });
        const auto prior_audio = audio_packets.load();
        release_old_audio = true;
        await([&] { return audio_packets > prior_audio + 2; });
        assert(private_audio == 0);
        if (mode == "privacy-reopen")
        {
            const auto video_gap = last_video_time.load() - before_video;
            const auto audio_gap = last_audio_time.load() - before_audio;
            assert(video_gap >= 90000 && video_gap < 900000);
            assert(audio_gap >= 48000 && audio_gap < 480000);
            std::printf("restart advanced video by %u ticks and audio by %u ticks\n", video_gap,
                        audio_gap);
        }
    }
    else if (mode == "late-keyframe")
    {
        await([] { return reads > kFrames; });
        assert(ss.status().phase == Phase::connecting && video_packets == 0);
        startup_step = 2;
        await([] { return markers.load() == 2; });
        assert(ss.status().phase == Phase::connecting);
        startup_step = 3;
        await([&] { return markers.load() == 3 && ss.status().phase == Phase::live; });
    }
    else if (mode == "resume")
    {
        await([&] { return markers.load() == 1 && ss.status().phase == Phase::paused; });
        const auto paused_reads = reads.load();
        startup_step = 1;
        await([&] { return reads > paused_reads + 5; });
        assert(ss.status().phase == Phase::connecting && markers == 1);
        startup_step = 2;
        await([&] { return markers.load() == 2 && ss.status().phase == Phase::live; });
        assert(keyframe_requests >= 2);
    }
    else if (mode == "ws-close" || rejected)
    {
        await([&] { return ss.status().phase == Phase::failed; });
        if (rejected)
        {
            const auto status = ss.status();
            assert(status.error.find(mode == "invalid-key" ? "transport" : "DAVE") !=
                   std::string::npos);
            assert(reads == 0 && descriptions == 0 && key_packages == 0);
        }
    }
    else if (mode == "healthy" || mode == "dave-recovery")
    {
        await([&] { return markers.load() == kFrames && ss.status().phase == Phase::live; });
    }
    else
    {
        await([] { return reads.load() > kFrames; });
        assert(ss.status().phase == Phase::connecting);
        if (mode == "no-input")
            assert(keyframe_requests > 0);
    }
    ss.stop();
    assert(selects == 1 && descriptions == (rejected ? 0 : 1));
    if (mode == "dave-recovery")
        assert(key_packages == 3 && invalid_reports == 1 && prepared == 1 && executed == 1);
    j.end(id, mode == "ws-close" || rejected ? diag::Stage::media_failed : diag::Stage::stopped);
    done = true;
    sink.join();
    ::close(fd);
    const bool complete_run = mode == "healthy" || mode == "ws-close" || mode == "dave-recovery";
    const unsigned startup_units = mode == "late-keyframe" ? 3u : 0u;
    const unsigned expected =
        complete_run ? kFrames : (hold_case() || mode == "resume" ? 2u : startup_units);
    assert(markers.load() == expected);
    assert(private_audio == 0);
    std::printf("%s: loopback sink received %u video frame markers\n", mode.c_str(),
                markers.load());
}
