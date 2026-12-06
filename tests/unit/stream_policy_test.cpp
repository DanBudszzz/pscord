// PSCord - When Go Live should be running.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "dc/stream_policy.hpp"

#include <gtest/gtest.h>

using dc::presence::stream_should_run;

TEST(StreamPolicy, GameSurfaceNeedsATitle)
{
    EXPECT_FALSE(stream_should_run(false, false, false, false));
    // Armed, but no title: the game-surface tap has nothing to point at.
    EXPECT_FALSE(stream_should_run(true, false, false, false));
    EXPECT_TRUE(stream_should_run(true, false, true, false));
}

TEST(StreamPolicy, WholeScreenStartsWithoutATitle)
{
    // The Home menu is the point of the mode, not an edge case: arming it with
    // no game running has to be enough on its own.
    EXPECT_TRUE(stream_should_run(true, false, false, true));
    EXPECT_TRUE(stream_should_run(true, false, true, true));
}

TEST(StreamPolicy, OneShotStartRunsOnItsOwn)
{
    // request_stream(true) is the app's "start now" and carries no arming.
    EXPECT_TRUE(stream_should_run(false, true, false, false));
    EXPECT_TRUE(stream_should_run(false, true, false, true));
}

TEST(StreamPolicy, DisarmedAndUnrequestedIsOff)
{
    EXPECT_FALSE(stream_should_run(false, false, true, false));
    EXPECT_FALSE(stream_should_run(false, false, true, true));
}
