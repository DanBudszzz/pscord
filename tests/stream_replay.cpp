// PSCord - Replay saved H.264 through DAVE and PSCord RTP to an independent host receiver.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#ifdef __PROSPERO__
#error This decoder fixture is host-only
#endif

#include "stream/rtp_packetizer.hpp"
#include "stream/srtp_frame.hpp"
#include "stream/stream_dave.hpp"
#include "stream/stream_session.hpp"
#include "stream/video_receiver.hpp"

#include <arpa/inet.h>
#include <dave/dave_interfaces.h>
#include <dave/logger.h>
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

// Upstream's local test signer supplies the same MLS proposals a voice gateway would send.
#include "external_sender.h"
#include "static_key_ratchet.h"

void check_watch_wire(std::span<const std::uint8_t> sample);

namespace
{
namespace dave = discord::dave;
using VideoViewer = dc::stream::GoLiveVideoReceiver;
using Bytes = std::vector<std::uint8_t>;
constexpr std::uint32_t kSsrc = 73;
constexpr std::uint32_t kAudioSsrc = 14;
constexpr std::uint64_t kGroup = 1234567890;
constexpr auto kPublisher = "1234123412341234";
constexpr auto kViewer = "5678567856785678";
constexpr auto kSecond = "9012901290129012";
constexpr std::uint8_t kOpus[] = {0xf8, 0x12, 0x34, 0x56};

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

    void accept(std::span<const std::uint8_t> packet, std::uint32_t timestamp, VideoViewer &viewer,
                VideoViewer &wrong_viewer)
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
        const bool marker = (packet[1] & 0x80) != 0;
        const dc::stream::VideoRtpPacket input{
            kSsrc, timestamp, std::uint16_t(sequence - 1), dc::stream::kPayloadH264, marker, plain};
        check(viewer.push(input) ==
                  (marker ? VideoViewer::Input::submitted : VideoViewer::Input::pending),
              "production receiver did not reassemble and submit a protected picture");
        check(wrong_viewer.push(input) ==
                  (marker ? VideoViewer::Input::needs_keyframe : VideoViewer::Input::pending),
              "production receiver accepted a wrong MLS key");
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
        marked = marker;
        check(!marked || !fragment, "marker before the FU-A ended");
    }
};

void write_picture(VideoViewer &viewer, const std::string &path, std::uint32_t timestamp)
{
    dc::stream::VideoPicture picture;
    auto result = viewer.next(picture);
    if (result == VideoViewer::Output::need_input)
    {
        check(viewer.finish(), "drain the video codec");
        result = viewer.next(picture);
    }
    check(result == VideoViewer::Output::picture && picture.pts90k == timestamp,
          "expected one decoded picture with the input RTP timestamp");
    std::ofstream yuv(path + ".yuv", std::ios::binary);
    yuv.write(reinterpret_cast<const char *>(picture.yuv420p.data()), picture.yuv420p.size());
    yuv.close();
    std::ofstream shape(path + ".size");
    shape << picture.width << 'x' << picture.height << '\n';
    shape.close();
    check(bool(yuv) && bool(shape), "write decoded video picture");
    check(viewer.next(picture) == VideoViewer::Output::need_input, "unexpected extra picture");
}

auto test_receiver(const std::string &identity)
{
    auto dec = dave::CreateDecryptor();
    dec->TransitionToKeyRatchet(std::make_unique<dave::test::StaticKeyRatchet>(identity));
    dec->TransitionToPassthroughMode(false, std::chrono::seconds(0));
    return dec;
}

Bytes with_id(std::uint16_t id, const Bytes &message)
{
    Bytes result{std::uint8_t(id >> 8), std::uint8_t(id)};
    result.insert(result.end(), message.begin(), message.end());
    return result;
}

auto viewer_decoder(dave::mls::ISession &viewer)
{
    auto ratchet = viewer.GetKeyRatchet(kPublisher);
    check(bool(ratchet), "viewer did not derive the publisher's key");
    auto dec = dave::CreateDecryptor();
    dec->TransitionToKeyRatchet(std::move(ratchet));
    dec->TransitionToPassthroughMode(false, std::chrono::seconds(0));
    return dec;
}

auto new_viewer(const std::string &id, const Bytes &external)
{
    auto viewer = dave::mls::CreateSession(nullptr, "", {});
    std::shared_ptr<::mlspp::SignaturePrivateKey> signing_key;
    viewer->Init(1, kGroup, id, signing_key);
    viewer->SetExternalSender(external);
    return viewer;
}

bool opens_opus(dave::IDecryptor &decoder, const Bytes &encrypted)
{
    if (encrypted.empty())
        return false;
    Bytes decoded(decoder.GetMaxPlaintextByteSize(dave::Audio, encrypted.size()));
    std::size_t written = 0;
    return decoder.Decrypt(dave::Audio, {encrypted.data(), encrypted.size()},
                           dave::MakeArrayView(decoded), &written) == dave::IDecryptor::Success &&
           written == sizeof(kOpus) &&
           std::equal(std::begin(kOpus), std::end(kOpus), decoded.begin());
}

void check_epoch_changes(dc::stream::StreamDave &publisher, dave::mls::ISession &viewer,
                         dave::test::ExternalSender &gateway, const Bytes &external)
{
    using Change = dc::stream::StreamDave::Change;
    auto audio = [&] { return publisher.encrypt(false, kAudioSsrc, kOpus, sizeof(kOpus)); };
    const Bytes raw(std::begin(kOpus), std::end(kOpus));
    auto before = viewer_decoder(viewer);
    check(opens_opus(*before, audio()), "initial epoch Opus");

    // Both IDs are prepared before execution. The first is for the current
    // group; the second adds a viewer and must not replace the first ID's key.
    check(publisher.prepare_transition(9, 1).change == Change::ready, "unchanged-epoch prepare");
    auto second = new_viewer(kSecond, external);
    const std::set<std::string> members{kPublisher, kViewer, kSecond};
    publisher.add_user(kSecond);
    const auto add = gateway.ProposeAdd(1, second->GetMarshalledKeyPackage());
    const auto proposed = publisher.proposals(add.data(), add.size());
    check(!proposed.empty(), "second-viewer commit");
    const auto [commit, welcome] = gateway.SplitCommitWelcome(proposed);
    (void)viewer.ProcessProposals(add, members);
    check(std::holds_alternative<dave::RosterMap>(viewer.ProcessCommit(commit)), "viewer rekey");
    check(second->ProcessWelcome(welcome, members).has_value(), "second viewer welcome");
    const auto event = with_id(10, commit);
    check(publisher.on_commit(event.data(), event.size()).change == Change::ready, "prepare rekey");
    auto after = viewer_decoder(*second);
    const auto still_old = audio();
    check(opens_opus(*before, still_old) && !opens_opus(*after, still_old),
          "a prepared rekey changed the outgoing epoch before execute");
    check(publisher.execute_transition(9).change == Change::active && opens_opus(*before, audio()),
          "the earlier ID no longer resolved to its own ratchet, or reused its nonce");
    check(publisher.execute_transition(10).change == Change::active, "execute rekey");
    check(publisher.execute_transition(9).change == Change::ignored, "reject a stale execute");
    const auto new_audio = audio();
    check(opens_opus(*after, new_audio) && !opens_opus(*before, new_audio), "new epoch Opus");

    // A rejected commit must block both media paths until a fresh welcome.
    const auto bad = with_id(11, {});
    check(publisher.on_commit(bad.data(), bad.size()).change == Change::invalid && audio().empty(),
          "invalid commit did not suspend publication");
    const auto new_package = publisher.recover();
    check(!new_package.empty() && audio().empty(), "new package must not allow plaintext");
    auto recovered = new_viewer(kViewer, external);
    const std::set<std::string> peers{kPublisher, kViewer};
    const auto join = gateway.ProposeAdd(0, new_package);
    const auto response = recovered->ProcessProposals(join, peers);
    check(response.has_value(), "recovery proposal");
    const auto [new_commit, new_welcome] = gateway.SplitCommitWelcome(*response);
    check(std::holds_alternative<dave::RosterMap>(recovered->ProcessCommit(new_commit)),
          "recovery peer commit");
    const auto welcome_event = with_id(12, new_welcome);
    check(publisher.on_welcome(welcome_event.data(), welcome_event.size()).change ==
                  Change::ready &&
              audio().empty(),
          "fresh welcome must wait for execute");
    check(publisher.execute_transition(12).change == Change::active, "recovery execute");
    auto restored = viewer_decoder(*recovered);
    check(opens_opus(*restored, audio()), "recovered publisher Opus");

    check(publisher.prepare_transition(13, 0).change == Change::ready &&
              publisher.active_version() == 1 && opens_opus(*restored, audio()),
          "preparing a negotiated downgrade must not send unencrypted media");
    check(publisher.execute_transition(13).change == Change::active && audio() == raw,
          "an explicit v0 execute did not switch to transport-only encryption");
    check(!publisher.prepare_epoch(1, 1).empty() && audio() == raw,
          "a prepare must keep the active v0 until execution");
    check(publisher.prepare_transition(0, 1).change == Change::waiting && audio().empty(),
          "the immediate group reset continued to publish without a new E2EE epoch");
    std::puts("MLS replay: Opus rekey, stale execute, recovery, and downgrade passed");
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
    dave::SetLogSink([](dave::LoggingSeverity, const char *, int, const std::string &) {});
    dave::test::ExternalSender gateway(1, kGroup);
    const auto external = gateway.GetMarshalledExternalSender();
    dc::stream::StreamDave publisher;
    publisher.set_external_sender(external.data(), external.size());
    publisher.add_user(kViewer);
    check(!publisher.init(1, kGroup, kPublisher, kSsrc, kAudioSsrc).empty(), "initial key package");
    const auto first = read_sample(argv[1]);
    check(publisher.encrypt(false, kAudioSsrc, kOpus, sizeof(kOpus)).empty() &&
              publisher.encrypt(true, kSsrc, first.data(), first.size()).empty(),
          "DAVE v1 published media before possessing an MLS key");

    auto viewer = new_viewer(kViewer, external);
    const auto add = gateway.ProposeAdd(0, viewer->GetMarshalledKeyPackage());
    const auto proposed = publisher.proposals(add.data(), add.size());
    check(!proposed.empty(), "publisher did not commit the signed add proposal");
    const auto [commit, welcome] = gateway.SplitCommitWelcome(proposed);
    using Change = dc::stream::StreamDave::Change;
    const auto commit_event = with_id(7, commit);
    check(publisher.on_commit(commit_event.data(), commit_event.size()).change == Change::ready,
          "initial commit acknowledgement");
    check(viewer->ProcessWelcome(welcome, {kPublisher, kViewer}).has_value(), "viewer welcome");
    check(publisher.execute_transition(8).change == Change::ignored &&
              publisher.encrypt(false, kAudioSsrc, kOpus, sizeof(kOpus)).empty(),
          "an unrelated execute activated a prepared key");
    check(publisher.execute_transition(7).change == Change::active &&
              publisher.active_version() == 1,
          "publisher did not activate the prepared epoch");

    auto enc = dave::CreateEncryptor();
    std::uint16_t sequence = rx.sequence;
    for (int sample = 0; sample < 2; ++sample)
    {
        const Bytes raw = read_sample(argv[1 + sample * 2]);
        const auto estimate = enc->GetMaxCiphertextByteSize(dave::Video, raw.size());
        const auto encrypted = publisher.encrypt(true, kSsrc, raw.data(), raw.size());
        std::size_t written = 0;
        check(!encrypted.empty() && encrypted != raw, "DAVE encryption or unexpected passthrough");
        auto reference = viewer_decoder(*viewer);
        Bytes direct(reference->GetMaxPlaintextByteSize(dave::Video, encrypted.size()));
        check(reference->Decrypt(dave::Video, {encrypted.data(), encrypted.size()},
                                 dave::MakeArrayView(direct),
                                 &written) == dave::IDecryptor::Success,
              "direct DAVE receiver before RTP");
        direct.resize(written);
        const auto ts = std::uint32_t(9000 + 3000 * sample);
        VideoViewer decoder(kSsrc, dc::stream::kPayloadH264);
        VideoViewer wrong_viewer(kSsrc, dc::stream::kPayloadH264);
        check(decoder.install_ratchet(viewer->GetKeyRatchet(kPublisher)) &&
                  wrong_viewer.install_ratchet(std::make_unique<dave::test::StaticKeyRatchet>("1")),
              "initialize the codec and receiver ratchets");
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
                rx.accept({datagram.data(), std::size_t(n)}, ts, decoder, wrong_viewer);
                return true;
            });
        check(packets > 0 && rx.marked && !rx.fragment, "incomplete reconstructed frame");
        check(rx.frame == encrypted, "RTP reassembly changed the protected frame");
        // Start a fresh receiver for each keyframe; neither can depend on the previous decoded
        // picture.
        auto dec = viewer_decoder(*viewer);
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
        dc::stream::VideoPicture blocked;
        check(wrong_viewer.next(blocked) == VideoViewer::Output::need_input,
              "wrong MLS key left a picture queued for display");
        write_picture(decoder, argv[2 + sample * 2], ts);
        std::printf("sample %d: %zu authenticated datagrams, %u FU-A fragments, DAVE decryption "
                    "OK; %s library size estimate\n",
                    sample + 1, packets, rx.fragments,
                    encrypted.size() > estimate ? "above" : "within");
    }
    check_epoch_changes(publisher, *viewer, gateway, external);
    check_watch_wire(first);
    close(sink);
    close(tx);
}
