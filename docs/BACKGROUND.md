# The background core

PSCord's long-term shape is a **core** that keeps the Discord session alive
while a game runs, with the app as its window. This note records why, what is
in place today, and what each remaining milestone needs.

## Why a payload

`sce_sys/param.json` declares PSCord as a game (`applicationCategoryType: 0`).
The console runs one game at a time, so starting a game **closes PSCord** —
its gateway connection goes with it. Voice already solved this: the app hands
the call to `payload/bg-voice.elf`, a privileged payload that is not a title
and therefore survives a game launch.

Presence now uses the same escape hatch. The daemon runs a second, minimal
gateway session and reports the game once the app is gone
(`docs/PRESENCE.md`). That is the first slice of the core.

## What is in place

| Piece | Where | Survives a game launch |
| --- | --- | --- |
| Game detection + activity payload | `src/dc/presence.cpp` | yes (shared by app and daemon) |
| Presence-only gateway | `src/dc/presence_gateway.cpp` | yes (runs in the daemon) |
| Go Live signalling, capture, RTP/SRTP/DAVE | `src/dc/presence_gateway.cpp`, `src/stream/` | yes (daemon-owned) |
| Game Base Go Live card (opt-in) | `src/gamebase/` | yes (daemon-owned) |
| Phone Go Live remote (`:9192`) | `src/gamebase/gamebase_api.cpp` | yes (daemon-owned) |
| User-token handoff and storage | `AUTH` in `payload/bg-voice.cpp` | yes (token persisted for the daemon) |
| Boot autostart through Payload Manager (opt-in) | `src/voice/autostart.cpp`, `tools/autostart.sh` | yes (starts without the app) |
| Voice media (Opus, DAVE, mix) | `src/voice/engine.cpp` | yes |
| Microphone capture | the app, relayed by `src/voice/mic_relay.hpp` | no — see *The microphone* |
| Channels, DMs, friends, the UI | `src/dc/client.cpp`, `src/concepts/` | **no** — dies with the app |

The daemon starts at app launch (presence needs it before the first game) and
opens audio only when a call starts. With `/data/ps5discord/autostart.on` and a
Payload Manager autoload entry, it also starts at boot without the app; see
`docs/PRESENCE.md`.

The payload sets its own process name to `pscord`
(`sceKernelSetProcessName`), so Payload Manager shows `pscord` instead of the
generic `payload.elf`. On restart it replaces only the pid it logged itself,
checked against that process's start time and only while that pid actually
holds port 9191; it never kills every process called `payload.elf`, which would
also hit the frame-generation payload.

When only the daemon is rebuilt, copy the new ELF to **both**
`/data/homebrew/<title-id>/payload/bg-voice.elf` and
`/data/pldmgr/bg-voice.elf`. With `autostart.on`, the daemon republishes the
installed app copy over the pldmgr one at every start, so updating only the
pldmgr file reverts the daemon on the next launch. `tools/autostart.sh enable`
uploads to both when the app folder exists and registers the pldmgr payload.

## Milestone 2 — the session moves into the core

Move the Discord gateway, its caches and the REST calls into the daemon and
turn `dc::Client` into a client of that process. The app then draws a snapshot
pushed over the existing localhost socket.

- The protocol is already line-oriented and versioned (`src/voice/bg_protocol.hpp`,
  bump `kVersion` on a breaking change).
- The gateway, TLS and websocket code (`src/dc/net/`) already builds into the
  payload; `src/dc/presence_gateway.cpp` is a working example of the subset.
- The hard part is state, not transport: `Client` owns messages, channels,
  members and the voice session. Splitting it is a deliberate refactor, not a
  port.
- Payoff: messages and calls keep arriving while a game runs, and the app can
  reconnect to a session that never dropped.

## Milestone 3 — Go Live

The daemon publishes the running game to the call the player is in. The app
arms it (L2 on the call screen); the daemon survives the game launch, so the
stream belongs to the call and not to the app.

Ported from `ps5-discord-ng/stream/` (MIT, Copyright (c) 2026 geodox):

| Piece | Where |
| --- | --- |
| Stream signalling: `OP 18 STREAM_CREATE`, `OP 19 STREAM_DELETE`, `OP 21` ping, `OP 22` pause, and the `STREAM_CREATE` / `STREAM_SERVER_UPDATE` dispatches | `src/dc/presence_gateway.cpp` |
| Second voice websocket, IP discovery, `OP 1` select protocol, `OP 4` session description, `OP 5`/`12`, DAVE ops, pause/resume | `src/stream/stream_session.cpp` |
| DAVE for the stream (its own MLS group, H.264 + Opus SSRCs) | `src/stream/stream_dave.cpp` |
| SRTP datagram framing (`aead_aes256_gcm_rtpsize`) | `src/stream/srtp_frame.cpp` |
| H.264 FU-A / Opus RTP packetization | `src/stream/rtp_packetizer.cpp` |
| Hardware capture (`libSceAvcap2`) | `src/stream/stream_avcap.c` |

`src/stream/` and `src/dc/presence_gateway.cpp` are daemon-only: they call
payload kernel APIs, so `tools/build.sh` leaves them out of the title and
`tools/build-bg-voice.sh` links them.

The stream identifies with the **call's** voice session id, which the daemon
keeps from `JOIN`. In **Game only** the Home screen produces black frames, so
the daemon feeds its game detection into the session; frames are dropped and
the stream is paused (`OP 22`) whenever no game is running, and a keyframe is
requested when video resumes or a viewer asks for one (`RTCP PLI`). **Whole
screen** does not need a title: it keeps running on the Home menu and on an
empty console, which is the point of the mode.

The app hands the call over when the player presses Go Live: it sends
`PRESENCE YIELD 1` on the control link and ignores its own voice updates, so
the daemon can create the stream on its own gateway and take the voice state
without the player closing PSCord. `PRESENCE YIELD 0` gives the channel back
when the stream stops. The app keeps relaying the daemon's call audio.

## The microphone

`sceAudioInOpen` checks the caller's application identity. The daemon is a
payload, so every port is refused with `0x809b0081` even for the foreground
user, while the same call from the app succeeds (the probe in
`ps5/dcord/tools/audio-probe/` records both). Capture therefore stays with
the title: while the app runs it opens the microphone and streams mono S16
PCM as `MICIN <rate>` on the loopback control port. `MicRelay`
(`src/voice/mic_relay.hpp`) feeds those frames to the daemon's Opus encoder,
and the daemon retries the microphone for a moment after a join so a relay
that attaches late still works. The app stops the relay before the in-app
engine takes voice back.

The limit is the title lifecycle. A game closes PSCord, the relay socket
closes with it, and the call has no microphone even though the daemon keeps
the connection. Closing that gap needs capture inside a process that survives
a game launch (SceShellCore or ScePartyDaemon); `inject/mic_shim.c` and
`payload/shellcore-hijack.c` are prototypes for that and are not part of the
build.

The capture source is selectable. **Game only** (the default) opens Avcap2's
title surface; it ends with `0x81950009` when the Home menu takes focus, which
the session treats as a pause and retries. **Whole screen** asks for the
composited scan-in tap instead, so the Home menu and system UI stay in the
stream; it is enabled only for SDR output and falls back to the game surface if
the firmware refuses the tap. See `docs/GAMEBASE.md` for the card and
`docs/LPZ_FRAMEGEN.md` for how the choice interacts with frame generation.

Capture is firmware-specific and console-only: `stream_avcap.c` loads the
system video-encoder module, allocates encoder memory, opens video and audio
encoder handles and reads Annex-B access units, with the `SCREEN_SHARE`
resource-arbitrator feature. It is the same encoder the console's recorder
uses, and it needs the payload's privileges. The module name and call
signatures differ between firmware lines.

`stream_avcap.c` picks the parameter block from `kernel_get_fw_version()`:

| Firmware | Capture path |
| --- | --- |
| 11.60 / 13.00 | base block (`needs_delta=0`, `is_1360=0`) |
| 13.40–13.5x | 13.00-style block shifted by 8 bytes (`needs_delta=1`) |
| 13.60 and later | 0x2e8-byte 13.60 block and its optional scan-in/bitrate helpers |

This console is 11.60 (`fw=0x11600005`) and uses the base path. The 13.60 path is
ported from `dcord` #13; it is implemented but has not been run on 13.60
hardware. The phone remote and the toasts do not depend on any of this.

`abhi245y/dcord` reaches a similar result by looping a Remote Play session back
into the console and taking over a USB DualSense. Its Go Live code is
AGPL-3.0-or-later; it was consulted for behaviour, not copied.

## Milestone 4 — Game Base

"Accessible from Game Base" has two honest interpretations:

- **A card or button in the Game Base UI.** Implemented in `src/gamebase/` by
  patching the Game Base title's React Native bundle at runtime: the daemon
  hooks `libhermes-0.11.sprx`, finds the `rnps-action-cards` HBC module in
  memory and rewrites the More module factory. It touches a system title, so it
  is **off by default** and documented in `docs/GAMEBASE.md`; a payload can do
  it, an app cannot.
- **PSCord's own panel reachable while a game runs.** This needs Milestone 2:
  once the session lives in the core, the app is only a view. Opening it over
  the game is still a title switch on this console, so this alone does not put
  PSCord inside Game Base.

The card is implemented but opt-in; the panel interpretation still needs
Milestone 2. The order is deliberate: presence and voice are already useful,
the core makes them durable, and Game Base is the last layer.

## What is verified where

| Claim | Verified by |
| --- | --- |
| Builds, links, packages | `make app` on the pinned toolchain |
| No host regressions | `make test-unit`, `make test-integration` |
| RTP packetization and SRTP framing | host unit tests (`rtp_packetizer_test`, `srtp_frame_test`) |
| Daemon starts and answers `PING`/`AUTH` | console only |
| Daemon starts at boot through Payload Manager | console only, after `tools/autostart.sh enable` |
| Presence appears on Discord while a game runs | console only, with a signed-in account |
| Encoder capture and Go Live reach viewers | console only, with a signed-in account and a voice channel |
| Game Base patch | console only, per firmware |

## Go Live controls

On the call screen:

- **R2** mutes the microphone.
- **L2** arms Go Live ("Go Live"), or disarms it ("Stop Stream"). The button
  turns green when armed and red while publishing. The daemon starts
  publishing once a game is running, or at once in whole-screen mode; leaving
  the call stops it and clears the arm.
- **Triangle** leaves the call, which also ends the stream.

The app talks to the daemon over `STREAM START|STOP|AUTO|SOURCE|PRESET`,
`PRESENCE YIELD` and `MICIN <rate>` (`src/voice/bg_protocol.hpp`, `kVersion`
7). `STATUS` carries `stream=`, `stream_armed=`, `stream_viewers=`,
`stream_fps=`, `stream_kbps=` and `stream_dave=` for the call screen. The
Streaming settings page offers the source and the four quality presets
(720p30, 720p60, 1080p30, 1080p60); a change applies to the next start.

The same controls are available without the app, from a phone on the LAN:
`http://<PS5-IP>:9192/` serves a self-contained page backed by the daemon's
`/api/*` JSON. It works on every firmware and while a game is running, and the
daemon raises a system toast when the stream goes live, ends or fails. The page
also lists the account's servers and each server's voice channels with their
occupants, read from the same gateway session the daemon already keeps for
presence. From the page the player can move between channels, leave the call,
set self mute/deafen, and mix each person's level locally. A quality or source
change applies to the next start, not to a running stream. See
[REMOTE.md](REMOTE.md).

The daemon logs the stream to `/data/ps5discord/stream.log` (redacted like
`bg-voice.log`).
