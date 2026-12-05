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

- While PSCord is open, the app reports the game over its own gateway session.
  When the console closes PSCord to start a game, the daemon notices at once
  (the socket drops) and reports; if PSCord is instead suspended, it takes over
  after thirty seconds without a heartbeat. The activity survives the game
  launch either way.
- The play timer starts when the daemon first sees the game, not at the
  moment the game was launched, so a session that starts with the game already
  running shows a timer from the takeover.
- The daemon has to hold the user token. It gets it when the app connects,
  so PSCord must be launched (and finish signing in) at least once after this
  version is installed.
- A title whose `param.json` is not readable is shown by its title ID rather
  than its name.
- Presence is always on while signed in; there is no in-app switch yet.

This is the same limitation as Discord's own client: presence follows a
gateway connection, not the console's power state.

## In the background

PSCord is a game (`applicationCategoryType: 0`), so the console closes it when
another title starts, and the app's gateway connection ends with it. To keep
presence alive, the app now starts `payload/bg-voice.elf` at launch, not only
when a voice call begins. The daemon is a privileged payload and is not
suspended when a game starts.

- The app hands the user token over the control socket (`AUTH <token>`), and
  clears it on logout. The app's sandbox has no `/data`, so the daemon keeps
  the token at `/data/ps5discord/presence-token.txt` (mode 0600) for its own
  restarts.
- The app keeps a heartbeat link to the daemon while it runs.
  `src/dc/presence_gateway.cpp` reports only while that link is down — PSCord
  closed for a game, or suspended — so the app and the daemon never race each
  other for the activity.
- It re-detects every five seconds, sends on a title change and refreshes
  every twenty seconds. The refresh repairs an activity another session may
  have cleared.
- The daemon opens its audio ports only when a call starts, so starting it for
  presence does not take the BGM port away from the home screen.
- The same gateway connection carries Go Live's signalling once a game runs
  (see `docs/BACKGROUND.md`). The daemon keeps the voice channel and session
  the app last joined, so the stream survives the app being closed.

Without elfldr (the payload loader), `bg-voice.elf` cannot start; presence
then stays in the app exactly as before and stops when the app closes.

## Starting at boot

Boot autostart is opt-in and uses **Payload Manager** (`pldmgr`). pldmgr starts
the payloads listed in `/data/pldmgr/autoload.txt` whenever it starts, and the
console's autoloader starts pldmgr at boot. Only `bg-voice.elf` needs to be in
that list: presence, Go Live signalling and the Game Base card all run inside
it. The party pump still starts with a voice call, as before.

Enable it from a PC (the tool needs the built daemon):

```bash
make app
PS5_HOST=<console-ip> tools/autostart.sh enable
```

`enable` checks that `/data/pldmgr` exists, uploads `build/bg-voice.elf` to
`/data/pldmgr/bg-voice.elf`, adds that absolute path to `autoload.txt`, sets
`AUTOLOAD_ENABLED=1` in `pldmgr_config.txt`, and creates
`/data/ps5discord/autostart.on`. It backs up both pldmgr files as
`*.pscord.bak` before the first change and records the previous
`AUTOLOAD_ENABLED` value in `/data/ps5discord/autostart.state`. `status` is
read-only; `disable` removes the flag, entry and payload and restores the
previous flag value.

```bash
PS5_HOST=<console-ip> tools/autostart.sh status
PS5_HOST=<console-ip> tools/autostart.sh disable
```

pldmgr applies its list when it starts, so reboot the console or restart
Payload Manager after `enable` or `disable`. Enabling pldmgr's autoload list
also runs any other entries that were already in it, and its web UI shows the
new entry like any other.

The daemon keeps the registration current on its own. On every start while
`/data/ps5discord/autostart.on` exists, it registers itself with pldmgr
(`src/voice/autostart.cpp`): it copies the installed app payload
(`/data/homebrew/PPSA99190/payload/bg-voice.elf`, then `/app0`, then the last
copy in `/data/ps5discord`) over `/data/pldmgr/bg-voice.elf`, adds the
autoload line if missing, and sets `AUTOLOAD_ENABLED=1`. This is idempotent and
does nothing when the flag is absent. After installing an app update, run
`tools/autostart.sh enable` once to replace the boot copy immediately;
otherwise the first boot after the update refreshes it for the next boot.

The same switch is on the daemon control socket (port 9191):

```text
AUTOSTART STATUS   # OK enabled=1 entry=1 autoload=1 payload=1 current=1
AUTOSTART ON       # create the flag and register now
AUTOSTART OFF      # remove the flag and unregister
```

Boot autostart is still presence-oriented: the daemon restores the token the
app saved at `/data/ps5discord/presence-token.txt`, so PSCord must have been
launched and signed in at least once. A payload launched at boot has no voice
call and no Game Base context until the app joins one.

Log lines:

```text
[autostart] copied /data/homebrew/PPSA99190/payload/bg-voice.elf to /data/pldmgr/bg-voice.elf
[autostart] added /data/pldmgr/bg-voice.elf to autoload.txt
[autostart] enabled AUTOLOAD_ENABLED
[autostart] registered (no changes)
```

```text
# /data/ps5discord/bg-voice.log
app link attached
app link lost
[presence] gateway ready
[presence] background playing Astro's Playroom (PPSA01325)
[presence] background cleared

# /data/ps5discord/app.log
[HUI] background daemon up (background daemon started)
```

## Game icons

Icons work with no setup: PSCord registers the game's icon with Discord on
first sight, using ps5-discord-ng's public application and icon worker (the
same values that project ships), and re-sends the activity once Discord has
the asset.

What that path needs:

1. a Discord application whose **Application ID** the activity carries — the
   shared default is `1578099828519469197`;
2. a public HTTPS host that answers `GET /icon/<TITLE_ID>.png` with the game
   icon — the shared default is
   `https://ps5-discord-ng-icons.mcdoogledude.workers.dev`; ps5-discord-ng's
   [`icon-worker/`](https://github.com/geodox/ps5-discord-ng/tree/main/icon-worker)
   is a small Cloudflare Worker that looks the title up in the public PSN
   catalog, and any equivalent host works;
3. the two constants at the top of `src/dc/presence.cpp`:

   ```cpp
   constexpr const char *kApplicationId = "1578099828519469197";
   constexpr const char *kIconBase = "https://ps5-discord-ng-icons.mcdoogledude.workers.dev";
   ```

Replace both with your own application and host to stop sharing the community
ones. Leaving either empty sends name-only presence.

On first sight of a title, PSCord registers
`<kIconBase>/icon/<TITLE_ID>.png` through Discord's
`/applications/<id>/external-assets` endpoint with the signed-in user's token,
caches the returned `mp:external/…` asset, and re-sends the activity once the
icon is ready. Discord's media proxy fetches the icon; the console itself
never contacts Sony.

## The play timer

Discord renders the elapsed time itself from `timestamps.start`. A PS5 whose
clock has drifted (no NTP between boots, a manual time change) sends a start
in the future, and Discord then shows `0:00` and never counts up.

PSCord corrects this: every Discord handshake carries the server's UTC time in
its `Date` header, `src/dc/net/utc_clock.cpp` stores the difference from the
console clock, and every presence timestamp is sent in Discord's time. The
offset is logged only when it is large enough to matter.

## Debugging

The app log (`/data/ps5discord/app.log`, readable over FTP while the title
runs) prints one line when the reported game changes and one when an icon
lookup finishes:

```text
[presence] playing Astro's Playroom (PPSA01325)
[presence] game icon ready for PPSA01325
```

A failed icon registration is logged with its HTTP status.
