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
| User-token handoff and storage | `AUTH` in `payload/bg-voice.cpp` | yes (token persisted for the daemon) |
| Voice media (Opus, DAVE, mic, mix) | `src/voice/engine.cpp` | yes |
| Channels, DMs, friends, the UI | `src/dc/client.cpp`, `src/concepts/` | **no** — dies with the app |

The daemon starts at app launch (presence needs it before the first game) and
opens audio only when a call starts.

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

Two parts, very different in risk.

1. **Discord side** (portable, MIT): `ps5-discord-ng/stream/` implements the
   signalling — `OP 18 STREAM_CREATE` / `OP 19 STREAM_DELETE`, the stream's own
   voice websocket and UDP, a separate DAVE group, H.264 RTP and Opus. It is
   MIT-licensed, so it can be ported into this GPL-3.0-or-later project the
   way `presence.c` was. `src/voice/engine.cpp` already speaks the voice
   gateway, DAVE and Opus, which is most of the vocabulary.
2. **Capture** (firmware-specific, console-only): `stream/stream_avcap.c` loads
   the system video-encoder module, allocates encoder memory, opens video and
   audio encoder handles and reads Annex-B access units, with the
   `SCREEN_SHARE` resource-arbitrator feature. This is not Remote Play: it is
   the same encoder the console's own recorder uses, and it needs the payload's
   privileges. It cannot be validated without hardware, and the module name and
   call signatures differ between firmware lines.

`abhi245y/dcord` reaches a similar result by looping a Remote Play session back
into the console and taking over a USB DualSense. Its Go Live code is
AGPL-3.0-or-later; it was consulted for behaviour, not copied. The Remote Play
route also needs pairing and controller takeover, which is more moving parts
than the encoder route for this project.

Until capture is proven on a console, a Go Live button would be a lie. The
button ships with the capability, not before it.

## Milestone 4 — Game Base

"Accessible from Game Base" has two honest interpretations:

- **A card or button in the Game Base UI.** `ps5-discord-ng` does this by
  patching the Game Base title's React Native bundle at runtime: it finds the
  `rnps-action-cards` HBC module in memory and rewrites the More module factory
  (`src/hbc_patch.h`, `src/hermes_ui.c`), which is firmware- and
  revision-specific and touches a system title. A payload can do it; an app
  cannot. High risk, high reward, console-only verification.
- **PSCord's own panel reachable while a game runs.** This needs Milestone 2:
  once the session lives in the core, the app is only a view. Opening it over
  the game is still a title switch on this console, so this alone does not put
  PSCord inside Game Base.

Neither is attempted here. The order is deliberate: presence and voice are
already useful, the core makes them durable, and Game Base is the last layer.

## What is verified where

| Claim | Verified by |
| --- | --- |
| Builds, links, packages | `make app` on the pinned toolchain |
| No host regressions | `make test-unit`, `make test-integration` |
| Daemon starts and answers `PING`/`AUTH` | console only |
| Presence appears on Discord while a game runs | console only, with a signed-in account |
| Encoder capture, Go Live, Game Base patch | console only, per firmware |
