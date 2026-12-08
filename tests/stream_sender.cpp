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
std::atomic<unsigned> reads{}, markers{};
constexpr unsigned kFrames = 8;
// Synthetic Annex-B headers only. This test observes packet delivery, not decoder playback.
constexpr std::uint8_t kAccessUnit[] = {0, 0,    0,    1, 0x67, 0x11, 0,    0,
                                        1, 0x68, 0x22, 0, 0,    1,    0x65, 0x33};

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
        }
        else if (n >= 12 && buf[0] == 0x80 && buf[1] == (0x80 | dc::stream::kPayloadH264))
            ++markers;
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
bool WebSocket::send_text(const std::string &)
{
    return true;
}
bool WebSocket::send_binary(const std::string &)
{
    return true;
}
void WebSocket::close()
{
}
WebSocket::Result WebSocket::receive(std::string &out, int)
{
    static unsigned step = 0;
    switch (step++)
    {
    case 0:
        out = R"({"op":8,"d":{"heartbeat_interval":14000}})";
        break;
    case 1:
        out = json{{"op", 2}, {"d", {{"ip", "127.0.0.1"}, {"port", port}, {"ssrc", 10}}}}.dump();
        break;
    case 2:
        out = json{{"op", 4},
                   {"d",
                    {{"secret_key", std::vector<int>(32, 12)},
                     {"mode", "aead_xchacha20_poly1305_rtpsize"},
                     {"video_codec", "H264"},
                     {"dave_protocol_version", mode == "no-transform" ? 1 : 0}}}}
                  .dump();
        break;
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
        return &cap;
    }
    void stream_avcap_close(stream_avcap_t *)
    {
    }
    void stream_avcap_request_keyframe(stream_avcap_t *)
    {
    }
    int stream_avcap_read_video(stream_avcap_t *, std::uint8_t *out, size_t cap, int *key,
                                std::uint64_t *pts)
    {
        const auto seq = ++reads;
        if (mode == "no-input" || seq > kFrames)
            return STREAM_AVCAP_NOTHING;
        assert(cap >= sizeof(kAccessUnit));
        std::memcpy(out, kAccessUnit, sizeof(kAccessUnit));
        *key = 1;
        *pts = seq * 33333;
        return sizeof(kAccessUnit);
    }
    int stream_avcap_ensure_audio(stream_avcap_t *)
    {
        return 0;
    }
    int stream_avcap_read_audio_opus(stream_avcap_t *, std::uint8_t *, size_t)
    {
        return 0;
    }
}

namespace dc::stream
{
struct StreamDave::Impl
{
};
StreamDave::StreamDave() = default;
StreamDave::~StreamDave() = default;
std::vector<std::uint8_t> StreamDave::init(int, std::uint64_t, const std::string &, std::uint32_t,
                                           std::uint32_t)
{
    return {};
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
StreamDave::Transition StreamDave::on_welcome(const std::uint8_t *, size_t)
{
    return {};
}
bool StreamDave::prepare_transition(std::uint16_t, int)
{
    return false;
}
void StreamDave::execute_transition(std::uint16_t)
{
}
std::vector<std::uint8_t> StreamDave::prepare_epoch(int, int)
{
    return {};
}
std::vector<std::uint8_t> StreamDave::encrypt(bool, std::uint32_t, const std::uint8_t *data,
                                              size_t n)
{
    return mode == "no-transform" ? std::vector<std::uint8_t>{}
                                  : std::vector<std::uint8_t>(data, data + n);
}
int StreamDave::active_version() const
{
    return 0;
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
    assert(ss.start(target, {}, id));
    const auto until = std::chrono::steady_clock::now() + 4s;
    auto observed = [&]
    {
        if (mode == "ws-close")
            return ss.status().phase == Phase::failed;
        if (mode == "healthy")
            return markers.load() == kFrames;
        return reads.load() > kFrames;
    };
    while (!observed() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(4ms);
    assert(observed());
    ss.stop();
    j.end(id, mode == "ws-close" ? diag::Stage::media_failed : diag::Stage::stopped);
    done = true;
    sink.join();
    ::close(fd);
    assert(markers.load() == ((mode == "healthy" || mode == "ws-close") ? kFrames : 0u));
    std::printf("%s: loopback sink received %u video frame markers\n", mode.c_str(),
                markers.load());
}
