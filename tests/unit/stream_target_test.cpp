// PSCord - The scan-in tap selector for Go Live's two capture sources.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/stream_avcap.h"

#include <gtest/gtest.h>

TEST(StreamTarget, GameSourceKeepsTheProvenSelector)
{
    // SDR: the value every working stream uses today. The other two branches
    // were carried over from ps5-discord-ng's 13.60 block unchanged.
    EXPECT_EQ(stream_avcap_tap_selector(0x0, STREAM_AVCAP_SOURCE_GAME), 1u);
    EXPECT_EQ(stream_avcap_tap_selector(0x13c, STREAM_AVCAP_SOURCE_GAME), 1u);
    EXPECT_EQ(stream_avcap_tap_selector(0x1, STREAM_AVCAP_SOURCE_GAME), 5u);
    EXPECT_EQ(stream_avcap_tap_selector(0x2, STREAM_AVCAP_SOURCE_GAME), 7u);
}

TEST(StreamTarget, ScreenSourceUsesTheCompositedTapInSdr)
{
    EXPECT_EQ(stream_avcap_tap_selector(0x0, STREAM_AVCAP_SOURCE_SCREEN), 2u);
    EXPECT_EQ(stream_avcap_tap_selector(0x13c, STREAM_AVCAP_SOURCE_SCREEN), 2u);
}

TEST(StreamTarget, ScreenSourceFallsBackWhenOutputIsNotSdr)
{
    // The composited selector is only reported for SDR output; HDR keeps the
    // selector the game source uses instead of guessing an untested value.
    EXPECT_EQ(stream_avcap_tap_selector(0x1, STREAM_AVCAP_SOURCE_SCREEN), 5u);
    EXPECT_EQ(stream_avcap_tap_selector(0x2, STREAM_AVCAP_SOURCE_SCREEN), 7u);
    EXPECT_EQ(stream_avcap_tap_selector(0x3, STREAM_AVCAP_SOURCE_SCREEN), 5u);
}
