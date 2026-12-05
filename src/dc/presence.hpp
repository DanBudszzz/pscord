// ps5-discord - Active PS5/PS4 game detector and Discord Rich Presence.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// The detection and the OP 3 payload are ported from ps5-discord-ng
// (https://github.com/geodox/ps5-discord-ng, MIT): a game is found through
// KERN_PROC_PROC + sceKernelGetAppInfo, its name through the appmeta
// param.json / param.sfo files, and the result is announced to Discord as a
// "Playing on PlayStation 5" activity.
#pragma once

#include <cstdint>
#include <string>

namespace dc::presence
{

struct Game
{
    std::string title_id;
    std::string name;

    bool valid() const
    {
        return !title_id.empty();
    }
};

// PSCord's own title. Inside the app getpid() already identifies it, but a
// payload has no title of its own, so it also skips this ID explicitly. Keep
// in sync with sce_sys/param.json.
inline constexpr const char *kAppTitleId = "PPSA99190";

// Fills game with the title running next to PSCord and returns true; returns
// false on the home screen. PSCord's own process is never reported.
bool detect(Game *game);

// One OP 3 PRESENCE_UPDATE frame. An invalid game clears the activity.
// icon is the "mp:..." asset returned by icon_asset(), or empty.
std::string update_payload(const Game &game, std::int64_t started_ms, const std::string &icon);

// Registers <icon_base>/icon/<TITLE_ID>.png with Discord's external-assets
// endpoint (once per title) and returns the asset to put in the activity.
// Empty while the lookup runs, when it failed, or when no application is
// configured. user_token authenticates the REST call.
std::string icon_asset(const std::string &title_id, const std::string &user_token);

// True once after a background icon lookup finished; the caller re-sends the
// activity so the icon appears without waiting for a game change.
bool take_icon_update();

// Milliseconds since the Unix epoch, corrected by Discord's Date header, for
// the timestamp Discord renders as the elapsed time.
std::int64_t now_ms();

} // namespace dc::presence
