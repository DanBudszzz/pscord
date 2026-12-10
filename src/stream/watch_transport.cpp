// PSCord - Receive-only Go Live voice gateway, authenticated RTP and frame conversion.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/watch_session.hpp"
#include "dc/net/websocket.hpp"
#include "stream/rtp_packetizer.hpp"
#include "stream/stream_dave.hpp"
#include "stream/video_receiver.hpp"

#include <arpa/inet.h>
#include <dave/dave_interfaces.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <sodium.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

extern "C"
{
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

namespace dc::stream
{
namespace
{
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
constexpr auto kGcm = "aead_aes256_gcm_rtpsize";
constexpr auto kXChaCha = "aead_xchacha20_poly1305_rtpsize";

std::optional<std::uint64_t> decimal(std::string_view text)
{
    std::uint64_t value = 0;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end ? std::optional(value) : std::nullopt;
}

std::optional<std::uint64_t> number(const json &value)
{
    if (value.is_number_unsigned())
        return value.get<std::uint64_t>();
    if (value.is_number_integer() && value.get<std::int64_t>() >= 0)
        return std::uint64_t(value.get<std::int64_t>());
    return std::nullopt;
}

std::optional<std::uint64_t> number(const json &obj, const char *field)
{
    const auto it = obj.find(field);
    return it == obj.end() ? std::nullopt : number(*it);
}

std::string text(const json &obj, const char *field)
{
    const auto it = obj.find(field);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

std::uint16_t read16(const std::uint8_t *p)
{
    return std::uint16_t((std::uint16_t(p[0]) << 8) | p[1]);
}

std::uint32_t read32(const std::uint8_t *p)
{
    return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) | (std::uint32_t(p[2]) << 8) |
           p[3];
}

void write32(std::uint8_t *p, std::uint32_t n)
{
    for (int i = 0; i < 4; ++i)
        p[i] = std::uint8_t(n >> (24 - i * 8));
}

std::string watch_url(std::string_view endpoint)
{
    if (endpoint.empty() || endpoint.size() > 255)
        return {};
    const auto slash = endpoint.find('/');
    const auto authority = endpoint.substr(0, slash);
    const auto colon = authority.find(':');
    const auto host = authority.substr(0, colon);
    const auto domain = host.ends_with(".discord.media") || host.ends_with(".discord.gg") ||
                        host.ends_with(".discordapp.net") || host.ends_with(".discord.com");
    const auto ascii_name = [](char c)
    { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.'; };
    if (!domain || host.front() == '.' || host.find("..") != std::string_view::npos ||
        !std::all_of(host.begin(), host.end(), ascii_name))
        return {};
    if (colon != std::string_view::npos)
    {
        const auto port = decimal(authority.substr(colon + 1));
        if (!port || *port == 0 || *port > 65535)
            return {};
    }
    const auto path =
        slash == std::string_view::npos ? std::string_view("/") : endpoint.substr(slash);
    if (path.find("..") != std::string_view::npos ||
        !std::all_of(path.begin(), path.end(), [&](char c) { return c == '/' || ascii_name(c); }))
        return {};
    return "wss://" + std::string(authority) + std::string(path) + "?v=8";
}

bool send(net::WebSocket &ws, int op, const json &data)
{
    return ws.send_text(
        json{{"op", op}, {"d", data}}.dump(-1, ' ', false, json::error_handler_t::replace));
}

bool send_key(net::WebSocket &ws, char op, const Bytes &data)
{
    if (data.empty())
        return false;
    std::string frame(1, op);
    frame.append(reinterpret_cast<const char *>(data.data()), data.size());
    return ws.send_binary(frame);
}

struct Packet
{
    std::uint32_t timestamp;
    std::uint16_t sequence;
    bool marker;
    Bytes payload;
};

struct Udp
{
    int fd = -1;
    std::uint32_t self_ssrc = 0;
    bool aes = false;
    std::array<std::uint8_t, 32> key{};

    ~Udp()
    {
        if (fd >= 0)
            ::close(fd);
        sodium_memzero(key.data(), key.size());
    }
    const char *mode() const
    {
        return aes ? kGcm : kXChaCha;
    }

    bool discover(const json &d, const WatchCallbacks &callbacks, std::string &host, int &port)
    {
        const auto local_ssrc = number(d, "ssrc").value_or(0);
        const auto remote_port = number(d, "port").value_or(0);
        const auto modes = d.find("modes");
        if (!local_ssrc || local_ssrc > UINT32_MAX || !remote_port || remote_port > 65535 ||
            modes == d.end() || !modes->is_array())
            return false;
        self_ssrc = std::uint32_t(local_ssrc);
        aes = std::find(modes->begin(), modes->end(), kGcm) != modes->end() &&
              crypto_aead_aes256gcm_is_available();
        if (!aes && std::find(modes->begin(), modes->end(), kXChaCha) == modes->end())
            return false;
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_port = htons(std::uint16_t(remote_port));
        if (inet_pton(AF_INET, text(d, "ip").c_str(), &peer.sin_addr) != 1)
            return false;
        fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr *>(&peer), sizeof(peer)) != 0)
            return false;
        timeval timeout{0, 220000};
        if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0)
            return false;
        std::array<std::uint8_t, 74> ping{}, pong{};
        ping[1] = 1;
        ping[3] = 70;
        write32(ping.data() + 4, self_ssrc);
        for (int i = 0; i < 5 && callbacks.current(); ++i)
        {
            ::send(fd, ping.data(), ping.size(), MSG_DONTWAIT);
            if (::recv(fd, pong.data(), pong.size(), 0) != long(pong.size()) ||
                read16(pong.data()) != 2 || read16(pong.data() + 2) != 70 ||
                read32(pong.data() + 4) != self_ssrc)
                continue;
            const char *address = reinterpret_cast<const char *>(pong.data() + 8);
            host.assign(address, strnlen(address, 64));
            port = read16(pong.data() + 72);
            in_addr ip{};
            if (port && inet_pton(AF_INET, host.c_str(), &ip) == 1)
                return true;
        }
        return false;
    }

    bool description(const json &d)
    {
        const auto secret = d.find("secret_key");
        const auto codec = text(d, "video_codec");
        if (text(d, "mode") != mode() || (codec != "H264" && codec != "h264") ||
            secret == d.end() || !secret->is_array() || secret->size() != key.size())
            return false;
        for (std::size_t i = 0; i < key.size(); ++i)
        {
            const auto byte = number((*secret)[i]);
            if (!byte || *byte > 255)
                return false;
            key[i] = std::uint8_t(*byte);
        }
        return true;
    }

    std::optional<Packet> open(const std::uint8_t *wire, std::size_t size,
                               std::uint32_t wanted) const
    {
        if (size < 33 || wire[0] >> 6 != 2 || (wire[1] & 0x7f) != kPayloadH264 ||
            read32(wire + 8) != wanted)
            return std::nullopt;
        const bool extension = (wire[0] & 0x10) != 0;
        const auto header = std::size_t(12 + 4 * (wire[0] & 15) + (extension ? 4 : 0));
        if (size <= header + 20)
            return std::nullopt;
        const auto cipher = size - header - 4;
        std::uint8_t nonce[24]{};
        std::memcpy(nonce, wire + size - 4, 4);
        Bytes body(cipher - 16);
        unsigned long long written = 0;
        const int rc =
            aes ? crypto_aead_aes256gcm_decrypt(body.data(), &written, nullptr, wire + header,
                                                cipher, wire, header, nonce, key.data())
                : crypto_aead_xchacha20poly1305_ietf_decrypt(body.data(), &written, nullptr,
                                                             wire + header, cipher, wire, header,
                                                             nonce, key.data());
        if (rc != 0 || !written || written > body.size())
            return std::nullopt;
        std::size_t tail = std::size_t(written);
        const std::size_t skip = extension ? std::size_t(read16(wire + header - 2)) * 4 : 0;
        if (wire[0] & 0x20)
        {
            const auto padding = body[tail - 1];
            if (!padding || padding >= tail)
                return std::nullopt;
            tail -= padding;
        }
        if (skip >= tail)
            return std::nullopt;
        body.resize(tail);
        body.erase(body.begin(), body.begin() + skip);
        return Packet{read32(wire + 4), read16(wire + 2), (wire[1] & 0x80) != 0, std::move(body)};
    }

    void keyframe(std::uint32_t video_ssrc) const
    {
        // A receiver sends feedback, never audio, video, or speaking state.
        std::uint8_t pli[12]{0x81, 206, 0, 2};
        write32(pli + 4, self_ssrc);
        write32(pli + 8, video_ssrc);
        ::send(fd, pli, sizeof(pli), MSG_DONTWAIT);
    }
};

// Reorder a short burst, but don't let a lost packet block the stream indefinitely.
struct Inbox
{
    std::map<std::uint16_t, Packet> packets;
    std::optional<std::uint16_t> next;
    Clock::time_point gap{};

    void add(Packet packet)
    {
        if (!next)
            next = packet.sequence;
        if (std::uint16_t(packet.sequence - *next) < 0x8000)
            packets.try_emplace(packet.sequence, std::move(packet));
    }

    template <class F> void drain(Clock::time_point now, F &&consume)
    {
        while (!packets.empty())
        {
            auto it = packets.find(*next);
            if (it == packets.end())
            {
                if (gap == Clock::time_point{})
                    gap = now;
                if (packets.size() < 24 && now - gap < 35ms)
                    return;
                // Sequence numbers wrap; don't use the map's signed order.
                it = std::min_element(
                    packets.begin(), packets.end(), [&](const auto &a, const auto &b)
                    { return std::uint16_t(a.first - *next) < std::uint16_t(b.first - *next); });
            }
            gap = {};
            next = std::uint16_t(it->first + 1);
            consume(it->second);
            packets.erase(it);
        }
    }
};

struct VideoConverter
{
    SwsContext *context = nullptr;
    Bytes padded;
    ~VideoConverter()
    {
        sws_freeContext(context);
    }
    bool convert(const VideoPicture &input, WatchFrame &out)
    {
        const int w = input.width, h = input.height;
        const double scale = std::min(1.0, std::min(1920.0 / w, 1080.0 / h));
        out.width = std::max(1, int(w * scale));
        out.height = std::max(1, int(h * scale));
        context = sws_getCachedContext(context, w, h, AV_PIX_FMT_YUV420P, out.width, out.height,
                                       AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!context)
            return false;
        const auto *matrix = sws_getCoefficients(h >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601);
        sws_setColorspaceDetails(context, matrix, input.full_range ? 1 : 0, matrix, 1, 0, 1 << 16,
                                 1 << 16);
        const int chroma_width = (w + 1) / 2;
        const std::size_t y_bytes = std::size_t(w) * h;
        const std::size_t chroma_bytes = std::size_t(chroma_width) * ((h + 1) / 2);
        padded.assign(input.yuv420p.begin(), input.yuv420p.end());
        padded.resize(padded.size() + 64);
        const auto *bytes = padded.data();
        const std::uint8_t *source[]{bytes, bytes + y_bytes, bytes + y_bytes + chroma_bytes,
                                     nullptr};
        const int strides[]{w, chroma_width, chroma_width, 0};
        const auto packed = std::size_t(out.width) * out.height * 4;
        out.rgba.resize(packed + 64); // libswscale may write a SIMD tail on the last row.
        std::uint8_t *destination[]{out.rgba.data(), nullptr, nullptr, nullptr};
        const int pitch[]{out.width * 4, 0, 0, 0};
        const bool ok = sws_scale(context, source, strides, 0, h, destination, pitch) == out.height;
        out.rgba.resize(packed);
        return ok;
    }
};
} // namespace

std::string run_watch_media(const WatchTarget &target, const WatchCallbacks &callbacks)
{
    const auto url = watch_url(target.endpoint);
    const auto server = decimal(target.rtc_server).value_or(0);
    if (url.empty() || server <= 1 || !decimal(target.rtc_channel).value_or(0) ||
        !decimal(target.self).value_or(0) || !decimal(target.publisher).value_or(0) ||
        target.session.empty() || target.token.empty() || sodium_init() < 0)
        return "Invalid stream server assignment.";
    net::WebSocket ws;
    if (!callbacks.current())
        return {};
    if (!ws.connect(url, {{"Origin", "https://discord.com"}, {"User-Agent", "PSCord"}}) ||
        !send(ws, 0,
              {{"server_id", target.rtc_server},
               {"channel_id", target.rtc_channel},
               {"user_id", target.self},
               {"session_id", target.session},
               {"token", target.token},
               {"video", true},
               {"max_dave_protocol_version", StreamDave::max_version()}}))
        return "Could not connect to the stream server.";

    Udp udp;
    Inbox inbox;
    GoLiveVideoReceiver decoder(0, kPayloadH264);
    VideoConverter converter;
    if (!decoder.ready())
        return "The H.264 decoder could not start.";
    StreamDave dave;
    bool described = false, have_ratchet = false;
    std::uint32_t remote = 0;
    auto next_beat = Clock::time_point::max();
    auto heartbeat = 13'750ms;
    auto pli = Clock::time_point{};
    const auto deadline = Clock::now() + 15s;
    std::int64_t seq = -1;
    auto want_video = [&]()
    {
        json wants{{"any", 0}};
        if (remote)
        {
            const auto id = std::to_string(remote);
            wants[id] = 100;
            wants["pixelCounts"] = {{id, 1280 * 720}};
        }
        return send(ws, 15, wants);
    };
    auto transition = [&](StreamDave::Transition changed)
    {
        using Change = StreamDave::Change;
        if (changed.change == Change::ready)
            return send(ws, 23, {{"transition_id", changed.id}});
        if (changed.change == Change::waiting || changed.change == Change::invalid)
        {
            decoder.install_ratchet(nullptr);
            inbox = {};
            have_ratchet = false;
            if (changed.change == Change::invalid)
                return send(ws, 31, {{"transition_id", changed.id}}) &&
                       send_key(ws, 26, dave.recover());
        }
        if (changed.change == Change::active)
        {
            have_ratchet = decoder.install_ratchet(dave.take_viewer_ratchet());
            pli = Clock::time_point{};
            return have_ratchet;
        }
        return true;
    };

    while (callbacks.current())
    {
        const auto now = Clock::now();
        if (!described && now >= deadline)
            return "The stream media handshake timed out.";
        if (now >= next_beat)
        {
            const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();
            if (!send(ws, 3, {{"t", stamp}, {"seq_ack", seq}}))
                return "Stream connection closed.";
            next_beat = now + heartbeat;
        }
        if (described && remote && have_ratchet)
        {
            std::array<std::uint8_t, 8192> wire{};
            for (int i = 0; i < 32 && callbacks.current(); ++i)
            {
                const auto n = ::recv(udp.fd, wire.data(), wire.size(), MSG_DONTWAIT);
                if (n <= 0)
                    break;
                if (auto packet = udp.open(wire.data(), std::size_t(n), remote))
                    inbox.add(std::move(*packet));
            }
            inbox.drain(now,
                        [&](const Packet &p)
                        {
                            if (!callbacks.current())
                                return;
                            const auto state = decoder.push({remote, p.timestamp, p.sequence,
                                                             kPayloadH264, p.marker, p.payload});
                            if (state != GoLiveVideoReceiver::Input::submitted)
                                return;
                            VideoPicture picture;
                            while (decoder.next(picture) == GoLiveVideoReceiver::Output::picture)
                            {
                                WatchFrame frame;
                                if (converter.convert(picture, frame))
                                {
                                    callbacks.picture(std::move(frame));
                                    pli = now + 2s;
                                }
                            }
                        });
            if (now >= pli)
            {
                udp.keyframe(remote);
                pli = now + 2s;
            }
        }

        std::string wire;
        const auto received = ws.receive(wire, 10);
        if (received == net::WebSocket::Result::closed)
            return "Stream connection closed.";
        if (received != net::WebSocket::Result::message)
            continue;
        if (ws.binary())
        {
            if (wire.size() < 3 || wire.size() > 1024 * 1024)
                continue;
            const auto *p = reinterpret_cast<const std::uint8_t *>(wire.data());
            seq = read16(p);
            const auto *data = p + 3;
            const auto len = wire.size() - 3;
            if (p[2] == 25)
                dave.set_external_sender(data, len);
            else if (described && p[2] == 27)
            {
                const auto commit = dave.proposals(data, len);
                if (!commit.empty() && !send_key(ws, 28, commit))
                    return "Could not send the stream MLS commit.";
            }
            else if (described && (p[2] == 29 || p[2] == 30) &&
                     !transition(p[2] == 29 ? dave.on_commit(data, len)
                                            : dave.on_welcome(data, len)))
                return "Could not negotiate stream encryption.";
            continue;
        }
        const auto message = json::parse(wire, nullptr, false);
        if (!message.is_object())
            continue;
        if (const auto ack = number(message, "seq"); ack && *ack <= UINT16_MAX)
            seq = std::int64_t(*ack);
        const auto item = message.find("d");
        if (item == message.end() || !item->is_object())
            continue;
        const auto &d = *item;
        const auto op = number(message, "op").value_or(0);
        if (op == 8)
        {
            heartbeat = std::chrono::milliseconds(
                std::clamp(number(d, "heartbeat_interval").value_or(13750), std::uint64_t(1000),
                           std::uint64_t(60000)));
            next_beat = now;
        }
        else if (op == 2 && udp.fd < 0)
        {
            std::string address;
            int port = 0;
            if (!udp.discover(d, callbacks, address, port))
                return "Could not establish the stream UDP route.";
            const auto codecs = json::array({{{"name", "opus"},
                                              {"type", "audio"},
                                              {"priority", 1000},
                                              {"payload_type", kPayloadOpus}},
                                             {{"name", "H264"},
                                              {"type", "video"},
                                              {"priority", 1000},
                                              {"payload_type", kPayloadH264},
                                              {"encode", false},
                                              {"decode", true}}});
            if (!send(ws, 1,
                      {{"protocol", "udp"},
                       {"data", {{"address", address}, {"port", port}, {"mode", udp.mode()}}},
                       {"codecs", codecs}}))
                return "Could not select the stream receive codec.";
        }
        else if (op == 4 && !described)
        {
            const auto version = number(d, "dave_protocol_version").value_or(0);
            if (udp.fd < 0 || !version || version > std::uint64_t(StreamDave::max_version()) ||
                !udp.description(d) ||
                !send_key(
                    ws, 26,
                    dave.init_viewer(int(version), server - 1, target.self, target.publisher)) ||
                !send(ws, 12,
                      {{"audio_ssrc", udp.self_ssrc},
                       {"video_ssrc", 0},
                       {"rtx_ssrc", 0},
                       {"streams", json::array()}}) ||
                !want_video())
                return "Discord did not negotiate encrypted H.264 viewing.";
            described = true;
        }
        else if (op == 12 && text(d, "user_id") == target.publisher)
        {
            const auto source = number(d, "video_ssrc").value_or(0);
            if (source <= UINT32_MAX && source != remote)
            {
                remote = std::uint32_t(source);
                inbox = {};
                decoder.select_source(remote, kPayloadH264);
                pli = Clock::time_point{};
                if (described && !want_video())
                    return "Could not subscribe to the stream video.";
            }
        }
        else if (op == 11)
        {
            const auto ids = d.find("user_ids");
            if (ids != d.end() && ids->is_array())
                for (const auto &id : *ids)
                    if (id.is_string())
                        dave.add_user(id.get_ref<const std::string &>());
        }
        else if (op == 13)
        {
            const auto user = text(d, "user_id");
            if (user == target.publisher)
                return "The streamer disconnected.";
            dave.remove_user(user);
        }
        else if (described && (op == 21 || op == 22))
        {
            const auto id = number(d, "transition_id");
            const auto version = number(d, "protocol_version");
            if (!id || *id > UINT16_MAX || (op == 21 && !version))
                continue;
            if (op == 21 && (!*version || *version > std::uint64_t(StreamDave::max_version())))
                return "The stream no longer offers compatible end-to-end encryption.";
            if (!transition(op == 21 ? dave.prepare_transition(std::uint16_t(*id), int(*version))
                                     : dave.execute_transition(std::uint16_t(*id))))
                return "Could not finish the stream encryption transition.";
        }
        else if (described && op == 24)
        {
            const auto field = d.find("epoch");
            const auto version = number(d, "protocol_version").value_or(0);
            if (field == d.end() || !version || version > std::uint64_t(StreamDave::max_version()))
                continue;
            const auto epoch = field->is_string() ? decimal(field->get_ref<const std::string &>())
                                                  : number(*field);
            if (!epoch || !*epoch)
                continue;
            const auto key = dave.prepare_epoch(*epoch, int(version));
            if (*epoch == 1 && !send_key(ws, 26, key))
                return "Could not send the new viewer key package.";
        }
    }
    return {};
}
} // namespace dc::stream
