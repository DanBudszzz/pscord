// ps5-discord - When Go Live should be running.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// Game-surface Go Live needs a title: the capture tap points at its own
// surface. Whole-screen Go Live is the opposite - the Home menu, another app
// and an empty console are exactly what it exists for - so it cannot be gated
// on a detected game the way the game-surface mode is. Keeping the rule in one
// constexpr keeps the daemon and its tests from disagreeing about it again.
#pragma once

namespace dc::presence
{

// `armed` is the sticky auto-start, `requested` the app's one-shot "start now",
// `game_valid` whether a title is currently detected, `whole_screen` the
// capture source the next session would use.
constexpr bool stream_should_run(bool armed, bool requested, bool game_valid, bool whole_screen)
{
    return requested || (armed && (game_valid || whole_screen));
}

} // namespace dc::presence
