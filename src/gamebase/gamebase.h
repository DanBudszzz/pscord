/* PSCord - Game Base action-card manager.
 * Copyright (C) 2026 Desstann
 * SPDX-License-Identifier: MIT
 *
 * The card itself is a JS button injected into the action-cards bundle by the
 * Hermes hook; this module decides when the hook is installed and serves the
 * patching handshake. It is opt-in because the hook runs inside SceShellUI.
 */
#ifndef GAMEBASE_H
#define GAMEBASE_H

#include <functional>
#include <string>

namespace gamebase
{

struct Status
{
    bool enabled = false;
    bool installed = false;
    int pid = 0;
    unsigned patches = 0;
    bool restart_armed = false;
};

// Starts the manager thread. `busy` is consulted before the optional
// SceShellUI restart; return true while a call, stream or the app is active.
void start(std::function<bool()> busy);
void stop();

// The opt-in flag is /data/ps5discord/gamebase.on, so it can be set over FTP
// before the daemon starts. set_enabled() adds or removes it.
bool enabled();
bool set_enabled(bool on);

// Firmware compatibility gate: on FW >= 11.60 Game Base HBC patching is
// gated off unless a signed profile permits it or /data/ps5discord/gamebase.force exists.
void set_firmware_allowed(bool allowed);
bool firmware_allowed();

Status status();

} // namespace gamebase

#endif
