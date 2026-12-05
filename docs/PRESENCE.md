# Rich Presence

While PSCord is connected, it reports the PS5 game the console is running to
Discord, so friends see **Playing on PlayStation 5** with the game's name (and,
when configured, its icon).

The detector and the gateway payload are ported from
[ps5-discord-ng](https://github.com/geodox/ps5-discord-ng) (MIT).

## How it works

Every five seconds after the gateway sends `READY`, `src/dc/presence.cpp`:

1. lists the running processes with `sysctl(KERN_PROC_PROC)`;
2. asks `sceKernelGetAppInfo()` for each PID and looks for a PS5/PS4 title ID
   (`PPSA…`, `CUSA…`, `PPXA…`, `CUSB…`) in the returned buffer;
3. reads the display name from
   `/system_data/priv/appmeta/<TITLE_ID>/param.json` (then `/user/appmeta`,
   then `param.sfo`), falling back to the title ID;
4. ignores PSCord's own process and title.

Only a change of game, or a late icon lookup, sends an
`OP 3 PRESENCE_UPDATE`. On the home screen the activity list is sent empty,
which clears the profile status.

Detection uses no firmware offsets: the PID is read at `+72` of each
`KERN_PROC_PROC` entry and the title ID is scanned inside the raw app-info
buffer, the same firmware-independent approach as ps5-discord-ng.

## What it can and cannot show

- PSCord has to be running and connected: the activity is sent over its
  Discord gateway session.
- When the console suspends PSCord (for example while a game is in the
  foreground), the gateway connection stops with it, so the activity stops
  updating. If a game process is still alive beside PSCord (a game parked in
  the PS5 switcher), it is reported normally.
- A title whose `param.json` is not readable in the app sandbox is shown by
  its title ID rather than its name.
- Presence is always on while signed in; there is no in-app switch yet.

This is the same limitation as Discord's own client: presence follows the
connection, not the console's power state.

## Game icons

Name-only presence works with no setup. An icon additionally needs:

1. a Discord application (Developer Portal) whose **Application ID** the
   activity carries;
2. a public HTTPS host that answers `GET /icon/<TITLE_ID>.png` with the game
   icon. ps5-discord-ng's [`icon-worker/`](https://github.com/geodox/ps5-discord-ng/tree/main/icon-worker)
   is a small Cloudflare Worker that looks the title up in the public PSN
   catalog; any equivalent host works.
3. the two constants at the top of `src/dc/presence.cpp`:

   ```cpp
   constexpr const char *kApplicationId = "123456789012345678";
   constexpr const char *kIconBase = "https://icons.example.com";
   ```

On first sight of a title, PSCord registers
`<kIconBase>/icon/<TITLE_ID>.png` through Discord's
`/applications/<id>/external-assets` endpoint with the signed-in user's token,
caches the returned `mp:external/…` asset, and re-sends the activity once the
icon is ready. Discord's media proxy fetches the icon; the console itself
never contacts Sony.

Leaving both constants empty (the default) keeps presence name-only and makes
no extra HTTP requests.

## Debugging

The app log (`/data/ps5discord/app.log`, readable over FTP while the title
runs) prints one line when the reported game changes and one when an icon
lookup finishes:

```text
[presence] playing Astro's Playroom (PPSA01325)
[presence] game icon ready for PPSA01325
```

A failed icon registration is logged with its HTTP status.
