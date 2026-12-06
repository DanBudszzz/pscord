# Game Base card (Go Live)

The Discord voice-chat panel in Game Base can carry a native **Go Live** button
that starts and stops PSCord's stream without opening the app. The card is a
React component injected at runtime into the action-cards bundle; nothing is
installed on disk and no system file is modified.

This feature is **off by default**. It runs code inside `SceShellUI` and is
only verifiable on a console, so it stays behind an opt-in flag.

> **Not available on your firmware?** The daemon also serves a
> firmware-independent phone remote on `http://<PS5-IP>:9192/`; see
> [REMOTE.md](REMOTE.md). It needs no HBC patch and works during games.

## What it does

The card appears in Game Base → Discord while a game is running:

- **Go Live / Stop Go Live** starts or stops the stream in the voice channel
  the daemon already knows about.
- A status line shows `LIVE · 1080p60 · 2 viewers`, `Paused` or `Not streaming`.
- **Stream Quality** offers 720p30, 720p60, 1080p30 and 1080p60. It is
  disabled while a stream is running; the next start uses the new preset.
- **Stream Source** chooses **Game only** (the running title; the stream pauses
  while the Home menu has focus) or **Whole screen** (the composited console
  output, Home menu included). Disabled while a stream is running; the next
  start uses the new source. Whole-screen capture is only enabled for SDR
  output; on HDR it falls back to the game surface.

The card talks to the daemon over a small loopback HTTP API (the daemon already
listens on `127.0.0.1:9191` for the app):

| Request | Effect |
| --- | --- |
| `GET /api/status` | JSON: `state`, `paused`, `preset`, `viewer_count`, `fps`, `bitrate_kbps`, `dave`, `armed`, `in_call`, `source`, `error` |
| `POST /api/toggle` | start the stream if idle and in a call, stop it otherwise |
| `POST /api/preset?i=N` | choose a quality preset (0–3) |
| `POST /api/source?screen=1` | capture the whole screen (`0` = game only) |

Requests are accepted only while the feature is enabled. A request carrying a
foreign `Origin:` header is rejected, so a web page cannot toggle the stream.

## Enabling it

The daemon checks the flag once per second, so no restart is needed:

```text
touch /data/ps5discord/gamebase.on
```

or, over the daemon control socket:

```text
GAMEBASE ON
```

`GAMEBASE STATUS` reports `enabled=`, `installed=`, `pid=`, `patches=` and
`restart=`. `GAMEBASE OFF` stops patching and removes the flag; a hook already
inside the running shell stays until `SceShellUI` restarts.

### If the card does not appear

Game Base evaluates its bundle once, when it first opens. If that happened
before the hook was installed, the button is missing until the shell reloads
the bundle. An explicit second flag authorises the daemon to restart
`SceShellUI` once at an idle moment:

```text
touch /data/ps5discord/gamebase.restart
```

or `GAMEBASE RESTART ON`. The restart waits up to 15 minutes for an idle
moment, is skipped while the app is open or a call/stream is active, is tried
at most twice (the second only after a full minute, so the bundle has time to
come back through the hook), and is cancelled as soon as a bundle is patched.
Remove the flag or call `GAMEBASE RESTART OFF` to cancel it.

If `SceShellUI` dies twice within a minute while the hook is installed, a
crash-loop guard stops reinstalling it and leaves the shell alone. Run
`GAMEBASE OFF` and `GAMEBASE ON` (or remove and recreate
`/data/ps5discord/gamebase.on`) to retry.

## How it works

| File | Role |
| --- | --- |
| `src/gamebase/hermes_ui.c` | Installs a chainable hook on `libhermes-0.11.sprx`'s `evaluateJavaScript` vtable slot, catches large HBC v89 bundles, and patches `NPXS40036` (`rnps-action-cards`) |
| `src/gamebase/hermes_cave.c` | Position-independent hook cave that runs inside `SceShellUI`; signals the daemon through shared memory and swaps in the patched bundle |
| `src/gamebase/hbc_patch.c` | Firmware- and CDN-revision-independent HBC v89 patcher: finds the More module factory and `VoiceChatButtons` memo by string/bytecode anchors, injects the button, rebuilds the sections and footer SHA-1 |
| `src/gamebase/gamebase_install.c` | Finds `SceShellUI`, attaches with `PT_ATTACH`, finds the kernel syscall gadget, maps the cave RWX, installs, detaches |
| `src/gamebase/gamebase.cpp` | Opt-in lifecycle: install, poll the handshake, reinstall after a shell respawn, optional one-time restart |
| `src/gamebase/gamebase_api.cpp` | The loopback JSON API above |
| `src/gamebase/kmem_lock.c` | Serialises the SDK's shared kernel read/write pipe across the daemon's threads |

The patched bundle is written to a 12 MB buffer pre-allocated in `SceShellUI`;
the original HBC is never modified. The JavaScript button is added by the
bundle patch itself; `PRELUDE_AC` in `hermes_ui.c` is the small runtime that
resolves React, the UI library and the JSX runtime by duck-typing, so a new
firmware or CDN revision does not need new offsets.

If the action-cards bundle cannot be identified, the patcher declines and
negative-caches its source hash. Captured bundles are bounded to eight files of
at most 24 MB under `/data/ps5discord/hbc/` for support.

## Risks and limits

- The hook runs inside a system process. A bug can crash or crash-loop
  `SceShellUI`; this is why the feature is opt-in and why the restart has its
  own flag and an idle check.
- Verified on the host: the HBC parser's rejection paths and the exact HBC
  v89 header layout (`tests/unit/hbc_patch_test.cpp`), the whole daemon build
  and the app package.
- **Not verified without hardware:** installation into a real `SceShellUI`,
  the on-console HBC patch, the injected React component, and the shell restart.
  Firmware revisions and CDN bundle revisions can change the anchors.
- The card is only reachable while the background gateway is running, which
  requires a game and a voice channel. With the app in the foreground it is not
  used; the call screen's L2 control still works.

## Credits

The Game Base feature is ported from
[ps5-discord-ng](https://github.com/geodox/ps5-discord-ng), Copyright (c) 2026
geodox, MIT licence (via the `DanBudszzz/ps5-discord-ng` fork). The HBC
patcher and Hermes cave are adapted as published; the installer, lifecycle,
HTTP API and `kmem_lock` integration are rewritten for PSCord's daemon. See
`THIRD_PARTY_NOTICES.md`.
