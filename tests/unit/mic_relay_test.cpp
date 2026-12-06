// ps5-discord - Microphone relay queue tests.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "voice/mic_relay.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace
{

// Each test starts from a clean singleton: detach the previous attachment.
struct RelayFixture : testing::Test
{
    voice::MicRelay &relay = voice::MicRelay::instance();

    void SetUp() override
    {
        relay.detach(relay.attach(48000));
    }
};

} // namespace

TEST_F(RelayFixture, IgnoresPcmWithoutAnApp)
{
    EXPECT_FALSE(relay.active());
    const int16_t samples[4] = {1, 2, 3, 4};
    relay.push(samples, 4);
    std::vector<int16_t> frame;
    EXPECT_FALSE(relay.pop(4, frame));
}

TEST_F(RelayFixture, HandsFramesToTheEncoderInOrder)
{
    const unsigned attachment = relay.attach(48000);
    EXPECT_TRUE(relay.active());
    EXPECT_EQ(48000, relay.rate());

    const int16_t first[4] = {10, 20, 30, 40};
    const int16_t second[4] = {50, 60, 70, 80};
    relay.push(first, 4);
    relay.push(second, 4);

    std::vector<int16_t> frame;
    ASSERT_TRUE(relay.pop(4, frame));
    EXPECT_EQ((std::vector<int16_t>{10, 20, 30, 40}), frame);
    ASSERT_TRUE(relay.pop(4, frame));
    EXPECT_EQ((std::vector<int16_t>{50, 60, 70, 80}), frame);
    EXPECT_FALSE(relay.pop(4, frame));

    relay.detach(attachment);
    EXPECT_FALSE(relay.active());
}

TEST_F(RelayFixture, WaitsForAWholeFrame)
{
    const unsigned attachment = relay.attach(16000);
    const int16_t samples[3] = {1, 2, 3};
    relay.push(samples, 3);
    std::vector<int16_t> frame;
    EXPECT_FALSE(relay.pop(4, frame));
    relay.detach(attachment);
}

TEST_F(RelayFixture, AReconnectInvalidatesTheOldReader)
{
    const unsigned old_reader = relay.attach(16000);
    const unsigned new_reader = relay.attach(48000);
    relay.detach(old_reader);
    // The previous socket closing must not detach the replacement.
    EXPECT_TRUE(relay.active());
    EXPECT_EQ(48000, relay.rate());
    relay.detach(new_reader);
    EXPECT_FALSE(relay.active());
}

TEST_F(RelayFixture, KeepsOnlyTheLastSecond)
{
    const unsigned attachment = relay.attach(16000);
    std::vector<int16_t> speech(16000 + 500);
    for (size_t i = 0; i < speech.size(); ++i)
    {
        speech[i] = int16_t(i % 1000);
    }
    relay.push(speech.data(), speech.size());
    std::vector<int16_t> frame;
    ASSERT_TRUE(relay.pop(size_t(16000), frame));
    // The first 500 samples were dropped, the newest 16000 survive.
    EXPECT_EQ(500, frame.front());
    EXPECT_EQ(499, frame.back());
    relay.detach(attachment);
}

TEST_F(RelayFixture, ResetDiscardsSpeechFromBeforeTheCall)
{
    const unsigned attachment = relay.attach(16000);
    const int16_t samples[2] = {5, 6};
    relay.push(samples, 2);
    relay.reset();
    std::vector<int16_t> frame;
    EXPECT_FALSE(relay.pop(2, frame));
    relay.detach(attachment);
}
