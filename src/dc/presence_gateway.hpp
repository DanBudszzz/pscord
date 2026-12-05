// ps5-discord - Presence-only gateway session for the background daemon.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// PSCord is a game, so the console closes it when the player starts another
// game. The background payload is not a title and keeps running; this session
// is what keeps Rich Presence (and the play timer) alive after that happens.
// It reports only while the app is gone, so the two never fight over the
// activity; the app keeps owning presence in the foreground.
#pragma once

#include <functional>
#include <string>

namespace dc::presence
{

// Starts the session on its own thread and returns at once. token() returns
// the signed-in user token, or empty when signed out; the session re-reads it
// so a login or logout takes effect without restarting the daemon.
// app_running() is true while the PSCord app owns presence; the session stays
// quiet then, so the two connections never race for the same activity.
void start_background_gateway(std::function<std::string()> token,
                              std::function<bool()> app_running);

} // namespace dc::presence
