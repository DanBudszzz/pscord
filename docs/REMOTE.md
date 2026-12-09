# Phone remote (Go Live)

This is the older background daemon's remote. Its **11.60 hardware observations** are recorded under [Verification](#verification). The [01.000.035 phone controller](NATIVE_INTEGRATIONS.md#pair-a-phone-for-foreground-voice) is a different integration for foreground voice.

The daemon serves a small control page on the LAN. A phone opens it and starts
or stops Go Live while a game is running, on **every firmware**: it never
touches Game Base, `SceShellUI` or a Hermes bundle.

```text
http://<PS5-IP>:9192/
```

The daemon prints the exact address when it starts
(`remote on http://<PS5-IP>:9192` in `/data/ps5discord/bg-voice.log`).
It names its process `pscord`, so Payload Manager lists it separately from the
other payloads that fall back to the generic `payload.elf` name.

## Why a second surface

The Game Base card ([GAMEBASE.md](GAMEBASE.md)) is a React component injected
into the action-cards bundle. Each firmware revision can rename or restructure
that bundle; FW 11.60 did, so the card's patcher no longer matches. The phone
remote uses only the daemon's own HTTP API, which is firmware-independent and
already existed for the card.

## Using it

1. PSCord has been signed in at least once, so the daemon has the user token
   and knows the voice channel (`JOIN`).
2. The daemon (`bg-voice.elf`) is running; `autostart.on` keeps it alive after
   a reboot.
3. The phone and the console are on the same network.
4. Open `http://<PS5-IP>:9192/` and press **Go Live**. The page follows the
   stream through `connecting` → `live` → idle.

The page answers a tap before it asks the console: the button, the channel row
and the preset highlight change on the tap itself, and one request follows.
While something is in flight it polls `GET /api/snapshot` four times a second
(once every 1.2 s when idle), so the next state replaces the guess within a
few hundred milliseconds instead of a second or two later. One snapshot
carries the status, the current call and the server list, so a tap never queues
behind three other polls. `GET /api/status`, `/api/call`, `/api/guilds` and
`/api/channels` still exist for the card and for anything else that wants one
piece.

The page shows state, viewers, FPS and bitrate, and offers the four quality
presets (720p30, 720p60, 1080p30, 1080p60) and the source (game only or whole
screen).

**Quality and source apply to the next start.** A running stream keeps the
settings it started with; changing a preset does not restart it and does not
interrupt viewers. The page says so under the quality row. To apply a new
quality now, stop the stream and start it again (two taps, no console trip).

**Go Live** needs a joined voice channel: the button stays disabled with
"Join a Discord voice channel first" until the daemon knows one. Starting from
the remote is an explicit one-shot; it does not arm auto-start, so a later game
will not start a stream nobody asked for. The page sends the state it wants
(`/api/start` or `/api/stop`), never a toggle: two quick taps used to start and
immediately cancel a stream, which read as "Go Live works half the time".

Starting from the phone goes through the app when PSCord is open. The app hands
the gateway session to the daemon (`yield`) and arms auto-start, exactly as its
own Go Live button does, because Discord only accepts `STREAM_CREATE` from the
session that owns the voice state. Stopping has to run in the app even after
that handover — only the app can take the call back and rejoin voice — so the
daemon never applies a stop itself.

## Servers and voice channels

Below the controls the page lists the Discord servers the account is in and the
voice/stage channels of the selected server, with the people currently in each
one. Tapping **Join** moves the call to that channel; the channel you are in
shows **Leave**. This works whether PSCord is open or closed:

- **PSCord open.** The app owns the voice state, and Discord ties a voice state
  to the gateway session that sent the OP 4. The daemon therefore keeps the
  command until the app polls it (`REMOTE` on the daemon's loopback protocol),
  and the app sends the OP 4 and gives the daemon the new voice token exactly
  as it does when the player joins from the console UI. The app polls every
  400 ms, so a tap lands in well under a second.
- **PSCord open, but an older build.** If the app has not taken a join, leave
  or flag change after 3.5 s the daemon applies it on its own session instead
  of leaving the button dead. A stream command never falls back that way: it
  belongs to the app.
- **PSCord closed, or Go Live has taken the call.** The daemon claims the
  channel on its own gateway session and the voice engine restarts on the new
  channel.

The data comes from the gateway session the daemon already runs for presence
(`READY`, `GUILD_CREATE`, `VOICE_STATE_UPDATE`), so no extra Discord request and
no token is exposed to the phone. While the page is open the daemon keeps that
session connected even when PSCord is closed and no game is running; it drops
it again 45 seconds after the last request.

## Voice controls

The voice card is a small mixer for the call:

- **Mic** and **Sound** set the self mute/deafen flags. The daemon's audio
  engine follows immediately; Discord's voice state follows through the app
  (open) or the daemon's own OP 4 (closed).
- **Call volume** scales everything the daemon plays, from 0 % to 100 %.
- Each other person has their own **level** and a **Mute** button. These are
  local to the daemon's mixer: they never send an OP 4, never tell Discord or
  the other person, and are keyed by user id so a level survives a reconnect.
  Mute is the same slider at 0, so unmuting restores the level you set.

A person's own mute/deafen and Go Live state come from `VOICE_STATE_UPDATE` and
are shown next to their name.

## Notifications

The daemon sends a system toast when the phase changes:

| Transition | Toast |
| --- | --- |
| `connecting` → `live` | PSCord — You are live on Discord |
| `live`/`paused` → idle | PSCord — Go Live ended |
| → `failed` (at most once per 10 s) | PSCord Go Live failed — reason |

This is the feedback that survives a game covering the screen. It uses
`sceNotificationSend` with the `InteractiveToastTemplateB` schema from the
SDK's `samples/notify` payload. Toasts are best-effort: a refused call is
logged once as `notification failed rc=…` and never blocks the stream.

## Deploying it

Two artefacts move together: the **app** (it runs the remote commands when it
is open) and the **daemon** (it serves the page and owns Go Live). A daemon
newer than the app still works with the app closed, but with the app open an
old build never polls `REMOTE`, so join/leave wait for the daemon's 3.5 s
fallback and Go Live's `stream start` is refused by the app's own gateway.
Update both.

```bash
# from the repository root, with the PS5 payload SDK in the environment
make app                                   # dist/PPSA99190/ (app folder)
bash tools/build-bg-voice.sh build/bg-voice.elf

PS5_HOST=<PS5-IP> tools/deploy.sh          # FTP: /data/homebrew/PPSA99190/
```

The daemon is a payload, not part of the app folder. Copy it to **both**
locations the console reads, or the next autostart reverts it:

| FTP path | Why |
| --- | --- |
| `/data/homebrew/PPSA99190/payload/bg-voice.elf` | the installed app's own copy |
| `/data/pldmgr/bg-voice.elf` | Payload Manager's copy, started at boot |

```bash
curl -s -X POST -H 'X-PLDMGR-Request: 1' --data-binary @/dev/null \
  http://<PS5-IP>:1111/loadpayload:/data/pldmgr/bg-voice.elf
```

Payload Manager replaces only the daemon it started, so the phone remote
survives the restart. If the daemon is not running at all, start it from
Payload Manager or enable the boot entry with `PS5_HOST=<PS5-IP>
tools/autostart.sh enable` (that uploads the same ELF to both paths and
registers it).

The daemon prints its address on start:

```text
remote on http://<PS5-IP>:9192
```

Open that page on a phone. No configuration, account or pairing step: the page
uses the daemon's session. Check `/api/status` from a PC first when something
looks wrong; if that answers, the page and the network are fine.

## Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| Page loads, every tap says "Command failed" | the daemon restarted and the phone kept a dead keep-alive | reload the page |
| "Go Live failed — Discord refused the stream" | the gateway session lost its voice claim | tap Go Live again; the daemon claims voice before retrying |
| Button stuck on "Starting…" and then "Go Live did not start" | the app is open on a build without the remote relay | install the current app build |
| Join/Leave takes ~4 s | same as above: the daemon's fallback applied it | install the current app build |
| Tap on a channel does nothing | PSCord is open but not signed in to the gateway yet | open PSCord once, then retry |
| `403 cross-origin` / `403 host` in the daemon log | the request did not come from the served page | open `http://<PS5-IP>:9192/` directly, not through a proxy |
| Nothing on port 9192 | the daemon is not running, or another payload holds it | `ps -p <pid>` for `pscord`; check `bg-voice.log` |

## API

Same JSON as the card, on a separate listener:

| Request | Effect |
| --- | --- |
| `GET /` | the self-contained control page |
| `GET /api/status` | `state`, `paused`, `preset`, `viewer_count`, `fps`, `bitrate_kbps`, `dave`, `armed`, `in_call`, `source`, `error`, plus `mute`, `deaf`, `volume`, `app_on`, `owner`, `pending`, `guild`, `channel` |
| `GET /api/snapshot?guild=ID` | one response with `status`, `call`, `guilds` and that server's `channels`; what the page polls |
| `GET /api/guilds` | servers: `ready`, `current`, `guilds` (`id`, `name`, `channels`) |
| `GET /api/channels?guild=ID` | that server's voice/stage channels, `category`, `position`, `type` and `members` (objects with `id`, `name`, `mute`, `deaf`, `stream`, `self`, `gain`) |
| `GET /api/call` | the current call: `guild_id`, `channel_id`, names and the same member objects |
| `POST /api/start` | start Go Live; idempotent, and no-op without a joined channel |
| `POST /api/stop` | stop Go Live; idempotent |
| `POST /api/toggle` | start if idle and in a call, stop otherwise; kept for the card |
| `POST /api/preset?i=N` | choose a quality preset (0–3) |
| `POST /api/source?screen=1` | whole screen (`0` = game only) |
| `POST /api/join?guild=ID&channel=ID` | move to a voice channel (no-op without a channel id) |
| `POST /api/leave` | leave the current call |
| `POST /api/mute?on=1` | self mute (`0` unmutes) |
| `POST /api/deafen?on=1` | self deafen (`0` undeafens) |
| `POST /api/volume?v=0..1` | master call level, applied to the next mixed buffer |
| `POST /api/gain?user=ID&v=0..2` | one person's local level; `0` is the page's Mute |

Unlike the card, the remote does **not** depend on
`/data/ps5discord/gamebase.on`; it works with the Game Base feature off.

## Firmware support

The remote page, the JSON API and the toasts are firmware-independent. Only
video capture differs, and `stream_avcap.c` chooses the layout from
`kernel_get_fw_version()` at startup:

| Firmware | Capture path |
| --- | --- |
| 11.60 / 13.00 | base parameter block (`needs_delta=0`, `is_1360=0`) |
| 13.40 and later (before 13.60) | 13.00-style block shifted by 8 bytes (`needs_delta=1`) |
| 13.60 and later | 0x2e8-byte 13.60 block, plus the optional scan-in and bitrate entry points |

The 13.60 block and its two internal buffer helpers are ported from
`dcord` #13 and the community notes. They are **implemented but unconfirmed on
13.60 hardware**; this console is 11.60 (`fw=0x11600005`), which uses the base
path. A firmware revision that changes the block again would need the same
re-derivation as [GAMEBASE-11.60.md](GAMEBASE-11.60.md).

## Security

- The remote is a **separate** listener on `9192`. The daemon's line protocol
  (`LINK`, `RELAY`, `PUMP`, `STREAM`, `AUTH`) stays on `127.0.0.1:9191`, so a
  LAN client cannot reach it.
- `Host` must be a dotted-quad IPv4 address (or `localhost`). A DNS name is
  refused, so DNS rebinding cannot make an attacker page same-origin.
- A request with an `Origin` header must name exactly the `Host` it addressed.
  A page on any other site is refused with `403 cross-origin`.
- There is no password: anyone who can reach the port on the LAN can toggle
  the stream. Do not expose `9192` to the internet.

## Verification

Host tests cover the page, the routes, the directory JSON, the voice routes
(join/leave/mute/deafen/gain/volume) and the `Host`/`Origin` checks
(`tests/unit/gamebase_web_test.cpp`), and the toast JSON
(`tests/unit/notify_toast_test.cpp`).

The page itself was driven in headless Chromium against a fixture daemon that
answers the same JSON: twenty-two checks, including that a Join tap shows
"Joining…" before the request returns, that channel rows keep their DOM nodes
across polls (a rebuild under the finger is what made taps miss), that Go Live
sends `/api/start` exactly once and reaches "Stop Go Live", that a retry after
a refused stream is not cancelled by the error still on screen, and that
leaving from the call card responds at once. That is a page check, not a
console check: it does not prove how a phone's touch stack behaves.

On the console (FW 11.60) the page and the Go Live path have been exercised
from a PC and a phone: the page is served, `/api/status` follows the stream,
a foreign `Origin` and a hostname `Host` are refused, presets and source
switch, and Go Live reaches `phase=live` at ~30 fps. The server browser was
checked against the live account: `/api/guilds` returned the joined servers and
`/api/channels` their voice/stage channels with categories, sorted; the page
rendered both. Nobody was in a voice channel during that check, so occupant
names have only been exercised by the host tests. The voice controls
(join/leave, self flags, per-person levels) compile for the console and pass
the host tests, but have **not** yet been exercised in a real call; treat the
first console test as the confirmation. Payload Manager lists the daemon as
`pscord`. The toast call is wired and linked (`libSceNotification`); its
on-screen appearance has not been confirmed yet.
