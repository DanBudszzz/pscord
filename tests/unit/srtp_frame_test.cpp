// ps5-discord - SRTP framing tests (Discord's aead_*_rtpsize datagram shape).
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/srtp_frame.hpp"

#include <cstdint>
#include <cstring>
#include <vector>

#include <gtest/gtest.h>

namespace
{

// A stand-in cipher that records what it was asked to seal. The real one is
// libsodium's AEAD; the framing on either side of it is what is under test.
struct Call
{
    std::vector<std::uint8_t> plain;
    std::vector<std::uint8_t> ad;
    std::vector<std::uint8_t> nonce;
    std::vector<std::uint8_t> key;
    bool ok = true;
};

Call g_call;
int g_calls = 0;

bool fake_seal(std::uint8_t *out, std::size_t *out_len, const std::uint8_t *plain, std::size_t len,
               const std::uint8_t *ad, std::size_t ad_len, const std::uint8_t *nonce,
               const std::uint8_t *key)
{
    ++g_calls;
    g_call.plain.assign(plain, plain + len);
    g_call.ad.assign(ad, ad + ad_len);
    g_call.nonce.assign(nonce, nonce + 12);
    g_call.key.assign(key, key + 32);
    if (!g_call.ok)
    {
        return false;
    }
    // A tag of 16 bytes keeps the datagram shape the server expects.
    std::memcpy(out, plain, len);
    std::memset(out + len, 0xAA, 16);
    *out_len = len + 16;
    return true;
}

const std::uint8_t kKey[32] = {1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
                               17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};

} // namespace

TEST(SrtpFrame, FailsUntilKeyAndCipherAreInstalled)
{
    dc::stream::RtpSealer sealer(fake_seal);
    const std::uint8_t header[12] = {};
    const std::uint8_t payload[4] = {1, 2, 3, 4};
    EXPECT_TRUE(sealer.seal(header, sizeof(header), payload, sizeof(payload)).empty());

    sealer.set_key(kKey);
    EXPECT_FALSE(sealer.seal(header, sizeof(header), payload, sizeof(payload)).empty());

    dc::stream::RtpSealer no_cipher;
    no_cipher.set_key(kKey);
    EXPECT_TRUE(no_cipher.seal(header, sizeof(header), payload, sizeof(payload)).empty());
}

TEST(SrtpFrame, HeaderIsCleartextPrefixAndIsTheAssociatedData)
{
    g_calls = 0;
    g_call.ok = true;
    dc::stream::RtpSealer sealer(fake_seal);
    sealer.set_key(kKey);

    const std::uint8_t header[12] = {0x80, 0x63, 0x00, 0x2a, 0xde, 0xad,
                                     0xbe, 0xef, 0x11, 0x22, 0x33, 0x44};
    const std::uint8_t payload[5] = {9, 8, 7, 6, 5};
    const auto packet = sealer.seal(header, sizeof(header), payload, sizeof(payload));

    ASSERT_EQ(packet.size(), sizeof(header) + sizeof(payload) + 16 + 4);
    EXPECT_EQ(std::memcmp(packet.data(), header, sizeof(header)), 0);
    EXPECT_EQ(std::memcmp(packet.data() + sizeof(header), payload, sizeof(payload)), 0);
    EXPECT_EQ(std::memcmp(g_call.ad.data(), header, sizeof(header)), 0);
    EXPECT_EQ(g_call.ad.size(), sizeof(header));
    EXPECT_EQ(g_call.plain, (std::vector<std::uint8_t>{9, 8, 7, 6, 5}));
    EXPECT_EQ(g_call.key, std::vector<std::uint8_t>(kKey, kKey + 32));
    EXPECT_EQ(g_calls, 1);
}

TEST(SrtpFrame, CounterIsBigEndianAndDrivesTheNonce)
{
    g_call.ok = true;
    dc::stream::RtpSealer sealer(fake_seal);
    sealer.set_key(kKey);
    const std::uint8_t header[12] = {};
    const std::uint8_t payload[1] = {0};

    const auto first = sealer.seal(header, sizeof(header), payload, sizeof(payload));
    ASSERT_FALSE(first.empty());
    // The trailing counter repeats the nonce's first four bytes.
    const std::uint8_t *tail = first.data() + first.size() - 4;
    EXPECT_EQ(tail[0], 0x00);
    EXPECT_EQ(tail[1], 0x00);
    EXPECT_EQ(tail[2], 0x00);
    EXPECT_EQ(tail[3], 0x01);
    EXPECT_EQ(g_call.nonce[0], 0x00);
    EXPECT_EQ(g_call.nonce[3], 0x01);

    const auto second = sealer.seal(header, sizeof(header), payload, sizeof(payload));
    ASSERT_FALSE(second.empty());
    tail = second.data() + second.size() - 4;
    EXPECT_EQ(tail[3], 0x02);
    EXPECT_EQ(g_call.nonce[3], 0x02);
    EXPECT_NE(first, second);
}

TEST(SrtpFrame, ANewKeyRestartsTheCounter)
{
    g_call.ok = true;
    dc::stream::RtpSealer sealer(fake_seal);
    const std::uint8_t header[12] = {};
    const std::uint8_t payload[1] = {0};

    sealer.set_key(kKey);
    sealer.seal(header, sizeof(header), payload, sizeof(payload));
    sealer.seal(header, sizeof(header), payload, sizeof(payload));

    std::uint8_t rotated[32];
    std::memcpy(rotated, kKey, sizeof(rotated));
    rotated[0] ^= 0xff;
    sealer.set_key(rotated);
    const auto packet = sealer.seal(header, sizeof(header), payload, sizeof(payload));
    ASSERT_FALSE(packet.empty());
    EXPECT_EQ(packet[packet.size() - 1], 0x01);
    EXPECT_EQ(g_call.key, std::vector<std::uint8_t>(rotated, rotated + 32));
}

TEST(SrtpFrame, ACipherFailureProducesNoDatagram)
{
    g_call.ok = false;
    dc::stream::RtpSealer sealer(fake_seal);
    sealer.set_key(kKey);
    const std::uint8_t header[12] = {};
    const std::uint8_t payload[1] = {0};
    EXPECT_TRUE(sealer.seal(header, sizeof(header), payload, sizeof(payload)).empty());
}
