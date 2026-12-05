// ps5-discord - RTP packetization tests (H.264 Annex-B and Opus).
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/rtp_packetizer.hpp"

#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

namespace
{

struct Packet
{
    std::vector<std::uint8_t> header;
    std::vector<std::uint8_t> payload;
};

std::vector<Packet> collect(const std::uint8_t *data, std::size_t len, std::uint16_t *sequence)
{
    std::vector<Packet> out;
    dc::stream::packetize_h264(
        data, len, 9000, 0x11223344, sequence,
        [&](const std::uint8_t *h, std::size_t hl, const std::uint8_t *p, std::size_t pl)
        {
            out.push_back(
                Packet{std::vector<std::uint8_t>(h, h + hl), std::vector<std::uint8_t>(p, p + pl)});
            return true;
        });
    return out;
}

std::vector<std::uint8_t> annexb(const std::vector<std::vector<std::uint8_t>> &nals)
{
    std::vector<std::uint8_t> out;
    std::size_t index = 0;
    for (const auto &nal : nals)
    {
        const std::uint8_t sc[4] = {0, 0, 0, 1};
        const std::size_t sc_len = index == 0 ? 4 : 3; // mixed 3/4-byte start codes
        out.insert(out.end(), sc + (4 - sc_len), sc + 4);
        out.insert(out.end(), nal.begin(), nal.end());
        ++index;
    }
    return out;
}

} // namespace

TEST(RtpPacketizer, HeaderCarriesVersionMarkerAndFields)
{
    const auto h =
        dc::stream::rtp_header(0x1234, 0xdeadbeef, 0x0a0b0c0d, true, dc::stream::kPayloadH264);
    ASSERT_EQ(h.size(), 12u);
    EXPECT_EQ(h[0], 0x80);
    EXPECT_EQ(h[1], 0x80 | dc::stream::kPayloadH264);
    EXPECT_EQ(h[2], 0x12);
    EXPECT_EQ(h[3], 0x34);
    EXPECT_EQ(h[4], 0xde);
    EXPECT_EQ(h[7], 0xef);
    EXPECT_EQ(h[8], 0x0a);
    EXPECT_EQ(h[11], 0x0d);
}

TEST(RtpPacketizer, SplitsNalsAndMarksOnlyTheLastPacket)
{
    const auto frame = annexb({{0x67, 0x42, 0x00, 0x1f}, {0x68, 0xce, 0x3c}, {0x65, 0x88, 0x84}});
    std::uint16_t sequence = 7;
    const auto packets = collect(frame.data(), frame.size(), &sequence);

    ASSERT_EQ(packets.size(), 3u);
    EXPECT_EQ(sequence, 10);
    EXPECT_EQ(packets[0].payload, (std::vector<std::uint8_t>{0x67, 0x42, 0x00, 0x1f}));
    EXPECT_EQ(packets[1].payload, (std::vector<std::uint8_t>{0x68, 0xce, 0x3c}));
    EXPECT_EQ(packets[2].payload, (std::vector<std::uint8_t>{0x65, 0x88, 0x84}));
    EXPECT_EQ(packets[0].header[1] & 0x80, 0x00);
    EXPECT_EQ(packets[1].header[1] & 0x80, 0x00);
    EXPECT_EQ(packets[2].header[1] & 0x80, 0x80);
}

TEST(RtpPacketizer, FragmentsLargeNalWithFuA)
{
    std::vector<std::uint8_t> big(3000, 0x55);
    big[0] = 0x65; // IDR slice header, NRI=3, type=5
    const auto frame = annexb({big});
    std::uint16_t sequence = 0;
    const auto packets = collect(frame.data(), frame.size(), &sequence);

    ASSERT_EQ(packets.size(), 3u); // 2999 payload bytes / 1148 per fragment
    // RFC 6184 FU-A: the indicator keeps F|NRI and takes type 28; the FU header
    // keeps the original NAL type and gains the start/end bits.
    EXPECT_EQ(packets[0].payload[0], 0x7c); // F|NRI (0x60) | 28
    EXPECT_EQ(packets[0].payload[0] & 0x1f, 28);
    EXPECT_EQ(packets[0].payload[1] & 0x1f, 5);
    EXPECT_EQ(packets[0].payload[1] & 0x80, 0x80); // start
    EXPECT_EQ(packets[0].payload[1] & 0x40, 0x00);
    EXPECT_EQ(packets.back().payload[1] & 0x80, 0x00);
    EXPECT_EQ(packets.back().payload[1] & 0x40, 0x40); // end
    EXPECT_EQ(packets[2].header[1] & 0x80, 0x80);      // marker on the last fragment

    std::vector<std::uint8_t> rebuilt{0x65};
    for (const auto &packet : packets)
    {
        rebuilt.insert(rebuilt.end(), packet.payload.begin() + 2, packet.payload.end());
    }
    EXPECT_EQ(rebuilt, big);
}

TEST(RtpPacketizer, KeepsTheTailOfAnOverlongFrame)
{
    // More than kMaxNals slices: the overflow (and the DAVE trailer after it)
    // must survive instead of being dropped.
    std::vector<std::vector<std::uint8_t>> nals;
    for (std::size_t i = 0; i < dc::stream::kMaxNals + 8; ++i)
    {
        nals.push_back({0x41, std::uint8_t(i & 0xff)});
    }
    const auto frame = annexb(nals);
    std::uint16_t sequence = 0;
    const auto packets = collect(frame.data(), frame.size(), &sequence);

    ASSERT_EQ(packets.size(), dc::stream::kMaxNals);
    EXPECT_EQ(packets.back().payload[packets.back().payload.size() - 1], 0x07);
    EXPECT_EQ(packets.back().header[1] & 0x80, 0x80);
}

TEST(RtpPacketizer, StopsWhenTheSocketDies)
{
    const auto frame = annexb({{0x41, 0x01}, {0x41, 0x02}, {0x41, 0x03}});
    std::uint16_t sequence = 0;
    std::size_t calls = 0;
    const auto sent = dc::stream::packetize_h264(
        frame.data(), frame.size(), 1, 2, &sequence,
        [&](const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t)
        {
            ++calls;
            return calls < 2;
        });
    EXPECT_EQ(sent, 1u);
    EXPECT_EQ(calls, 2u);
}

TEST(RtpPacketizer, OpusIsExactlyOnePacket)
{
    const std::uint8_t opus[5] = {0x01, 0x02, 0x03, 0x04, 0x05};
    std::uint16_t sequence = 41;
    std::size_t calls = 0;
    const auto sent =
        dc::stream::packetize_opus(opus, sizeof(opus), 480, 9, &sequence,
                                   [&](const std::uint8_t *header, std::size_t header_len,
                                       const std::uint8_t *payload, std::size_t payload_len)
                                   {
                                       ++calls;
                                       EXPECT_EQ(header_len, 12u);
                                       EXPECT_EQ(header[1] & 0x7f, dc::stream::kPayloadOpus);
                                       EXPECT_EQ(payload_len, sizeof(opus));
                                       EXPECT_EQ(payload[4], 0x05);
                                       return true;
                                   });
    EXPECT_EQ(sent, 1u);
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(sequence, 42);
}
