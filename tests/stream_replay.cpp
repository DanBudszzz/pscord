// PSCord - Replay saved H.264 through DAVE and PSCord RTP to an independent host receiver.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#ifdef __PROSPERO__
#error This decoder fixture is host-only
#endif

#include "stream/dave_frame.hpp"
#include "stream/rtp_packetizer.hpp"
#include "stream/srtp_frame.hpp"

#include <arpa/inet.h>
#include <dave/dave_interfaces.h>
#include <sodium.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

// Two upstream test ratchets provide the endpoint keys without a Discord account or MLS server.
#include "static_key_ratchet.h"

namespace
{
namespace dave = discord::dave;
using Bytes = std::vector<std::uint8_t>;
constexpr std::uint32_t kSsrc = 73;

void check(bool ok, const char *why)
{
    if (!ok)
    {
        std::fprintf(stderr, "Replay failed: %s\n", why);
        std::exit(1);
    }
}

Bytes read_sample(const char *name)
{
    std::ifstream in(name, std::ios::binary | std::ios::ate);
    const auto n = in.tellg();
    check(n > 0 && n <= std::streamoff(dc::stream::kMaxEncodedFrameBytes),
          "invalid access-unit size");
    Bytes data(static_cast<std::size_t>(n));
    in.seekg(0);
    check(bool(in.read(reinterpret_cast<char *>(data.data()), n)), "incomplete access unit");
    return data;
}

bool seal(std::uint8_t *out, std::size_t *len, const std::uint8_t *p, std::size_t pl,
          const std::uint8_t *ad, std::size_t al, const std::uint8_t *nonce,
          const std::uint8_t *key)
{
    unsigned long long n = 0;
    const int rc =
        crypto_aead_xchacha20poly1305_ietf_encrypt(out, &n, p, pl, ad, al, nullptr, nonce, key);
    *len = static_cast<std::size_t>(n);
    return rc == 0;
}

// This side reconstructs RFC 6184 single NALs and FU-A units from received datagrams. It does
// not share the sender's split routine or retain pointers to its cleartext payload buffers.
struct Receiver
{
    std::array<std::uint8_t, 32> key{};
    std::uint16_t sequence = 65534; // The second or third packet crosses the rollover.
    std::uint32_t counter = 0;
    bool fragment = false, marked = false;
    std::uint8_t fragment_nal = 0;
    unsigned fragments = 0;
    Bytes frame;

    void accept(std::span<const std::uint8_t> packet, std::uint32_t timestamp)
    {
        check(packet.size() >= 33 && !marked && packet[0] == 0x80 && (packet[1] & 127) == 103,
              "bad packet or premature frame marker");
        const auto be32 = [](const std::uint8_t *p)
        {
            return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) |
                   (std::uint32_t(p[2]) << 8) | p[3];
        };
        check(((packet[2] << 8) | packet[3]) == sequence++ &&
                  be32(packet.data() + 4) == timestamp && be32(packet.data() + 8) == kSsrc,
              "unexpected RTP sequence, timestamp or SSRC");
        std::array<std::uint8_t, 24> nonce{};
        std::copy_n(packet.end() - 4, 4, nonce.begin());
        check(be32(nonce.data()) == ++counter, "unexpected nonce counter");
        Bytes cipher(packet.begin() + 12, packet.end() - 4), plain(cipher.size());
        unsigned long long n = 0;
        auto open = [&]
        {
            return crypto_aead_xchacha20poly1305_ietf_decrypt(
                plain.data(), &n, nullptr, cipher.data(), cipher.size(), packet.data(), 12,
                nonce.data(), key.data());
        };
        if (counter == 1)
        {
            cipher.back() ^= 1;
            check(open() != 0, "accepted a damaged transport tag");
            cipher.back() ^= 1;
        }
        check(open() == 0 && n > 0, "transport authentication failed");
        plain.resize(n);
        const auto type = plain[0] & 31u;
        if (type == 28)
        {
            check(plain.size() > 2 && !(plain[1] & 0x20), "invalid FU-A header");
            const bool start = (plain[1] & 0x80) != 0, end = (plain[1] & 0x40) != 0;
            const auto nal = std::uint8_t((plain[0] & 0xe0) | (plain[1] & 31));
            check(start != fragment && !(start && end) && (nal & 31) > 0 && (nal & 31) < 24,
                  "invalid FU-A boundary");
            if (start)
            {
                fragment_nal = nal;
                frame.insert(frame.end(), {0, 0, 0, 1, nal});
            }
            check(nal == fragment_nal, "FU-A type changed");
            frame.insert(frame.end(), plain.begin() + 2, plain.end());
            fragment = !end;
            ++fragments;
        }
        else
        {
            check(!fragment && type > 0 && type < 24, "invalid single NAL");
            frame.insert(frame.end(), {0, 0, 0, 1});
            frame.insert(frame.end(), plain.begin(), plain.end());
        }
        marked = (packet[1] & 128) != 0;
        check(!marked || !fragment, "marker before the FU-A ended");
    }
};

auto test_receiver(const std::string &identity)
{
    auto dec = dave::CreateDecryptor();
    dec->TransitionToKeyRatchet(std::make_unique<dave::test::StaticKeyRatchet>(identity));
    dec->TransitionToPassthroughMode(false, std::chrono::seconds(0));
    return dec;
}
} // namespace

int main(int argc, char **argv)
{
    check(argc == 5 && sodium_init() >= 0, "expected two input/output pairs and a working cipher");
    const int sink = socket(AF_INET, SOCK_DGRAM, 0), tx = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(addr);
    const timeval timeout{2, 0};
    check(sink >= 0 && tx >= 0 && bind(sink, reinterpret_cast<sockaddr *>(&addr), size) == 0 &&
              getsockname(sink, reinterpret_cast<sockaddr *>(&addr), &size) == 0 &&
              setsockopt(sink, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
              connect(tx, reinterpret_cast<sockaddr *>(&addr), size) == 0,
          "loopback socket setup");
    Receiver rx;
    randombytes_buf(rx.key.data(), rx.key.size());
    dc::stream::RtpSealer sealer(seal);
    sealer.set_key(rx.key.data());
    const auto id = std::to_string(std::uint64_t(randombytes_random()) + 2);
    auto enc = dave::CreateEncryptor();
    enc->AssignSsrcToCodec(kSsrc, dave::Codec::H264);
    enc->SetKeyRatchet(std::make_unique<dave::test::StaticKeyRatchet>(id));
    enc->SetPassthroughMode(false);
    std::uint16_t sequence = rx.sequence;
    for (int sample = 0; sample < 2; ++sample)
    {
        const Bytes raw = read_sample(argv[1 + sample * 2]);
        const auto estimate = enc->GetMaxCiphertextByteSize(dave::Video, raw.size());
        const auto encrypted = dc::stream::protect_frame(*enc, true, kSsrc, raw.data(), raw.size());
        std::size_t written = 0;
        check(!encrypted.empty() && encrypted != raw, "DAVE encryption or unexpected passthrough");
        auto reference = test_receiver(id);
        Bytes direct(reference->GetMaxPlaintextByteSize(dave::Video, encrypted.size()));
        check(reference->Decrypt(dave::Video, {encrypted.data(), encrypted.size()},
                                 dave::MakeArrayView(direct),
                                 &written) == dave::IDecryptor::Success,
              "direct DAVE receiver before RTP");
        direct.resize(written);
        const auto ts = std::uint32_t(9000 + 3000 * sample);
        rx.frame.clear();
        rx.marked = false;
        rx.fragments = 0;
        const auto packets = dc::stream::packetize_h264(
            encrypted.data(), encrypted.size(), ts, kSsrc, &sequence,
            [&](const std::uint8_t *h, std::size_t hl, const std::uint8_t *p, std::size_t pl)
            {
                const auto wire = sealer.seal(h, hl, p, pl);
                check(!wire.empty() &&
                          send(tx, wire.data(), wire.size(), 0) == ssize_t(wire.size()),
                      "local socket send");
                std::array<std::uint8_t, 2048> datagram{};
                const auto n = recv(sink, datagram.data(), datagram.size(), 0);
                check(n > 0 && n < ssize_t(datagram.size()), "local socket receive");
                rx.accept({datagram.data(), std::size_t(n)}, ts);
                return true;
            });
        check(packets > 0 && rx.marked && !rx.fragment, "incomplete reconstructed frame");
        check(rx.frame == encrypted, "RTP reassembly changed the protected frame");
        // Start a fresh receiver for each keyframe; neither can depend on the previous decoded
        // picture.
        auto dec = test_receiver(id);
        auto wrong = test_receiver("1");
        Bytes restored(dec->GetMaxPlaintextByteSize(dave::Video, rx.frame.size()));
        const auto open = [&](auto &peer)
        {
            return peer->Decrypt(dave::Video, {rx.frame.data(), rx.frame.size()},
                                 dave::MakeArrayView(restored), &written);
        };
        check(open(wrong) != dave::IDecryptor::Success, "wrong DAVE key accepted");
        check(open(dec) == dave::IDecryptor::Success && written > 0,
              "DAVE receiver could not decrypt reassembled video");
        restored.resize(written);
        check(restored == direct, "receiver differs from direct DAVE decryption");
        std::ofstream out(argv[2 + sample * 2], std::ios::binary);
        out.write(reinterpret_cast<const char *>(restored.data()), written);
        out.close();
        check(bool(out), "write decoder input");
        std::printf("sample %d: %zu authenticated datagrams, %u FU-A fragments, DAVE decryption "
                    "OK; %s library size estimate\n",
                    sample + 1, packets, rx.fragments,
                    encrypted.size() > estimate ? "above" : "within");
    }
    close(sink);
    close(tx);
}
