<p align="center">
  <img src="docs/cover.webp" alt="PSCord: an unofficial Discord client for jailbroken PS5">
</p>

# PSCord for PS5

A native Discord client for the jailbroken PS5. It is a standalone homebrew app, drawn with OpenGL and built around the controller.

**Foreground app:** this checkout builds `PPSA99190.zip` for chat, voice, and receive-only stream viewing while PSCord is open. See the [voice test checklist](release/notes-01.000.036.md) for the earlier `.036` package and the [viewer checks](docs/STREAM_DIAGNOSTICS.md#go-live-viewing) for current SDK builds. There is no screen sharing, background voice, or automatic installation of updates in this profile.

**Downloads:** [PSCord releases](https://github.com/DanBudszzz/pscord/releases) · **Source / PRs:** this repository · **Chat:** [Desstann Homebrew Discord](https://discord.gg/wfTch3qUa6)

> PSCord is unofficial and is not affiliated with Discord Inc. Discord's terms do not allow third-party clients, so use it at your own risk.

<p align="center">
  <img src="docs/features.webp" alt="Servers and DMs, rich messages, voice channels, QR sign-in, built-in unblock, self-updating">
</p>

## Features

**Settings → Integrations:** session-scoped PSCord activity, foreground release checks, and paired phone controls for voice. These integrations are in the `.036` build, not the older `.034` ZIP. See [feature scope, pairing, and the native gameplay requirement](docs/NATIVE_INTEGRATIONS.md).

- **Servers and DMs**: server rail, channels with unread and mention badges, member list with role colours, direct messages.
- **Messages drawn like the desktop client**: markdown, mentions, replies, reactions, embeds, GIFs, stickers, custom emoji, attachments and avatars.
- **Write messages** with an on-screen keyboard (Square).
- **Voice channels**: join a call, hear everyone and talk with a headset mic. Call screen with a tile per person and speaking and muted marks, R2 to mute, Triangle to leave. Discord's end-to-end encrypted (DAVE) calls are supported.
- **One-to-one voice calls**: open a friend's conversation under Direct Messages and press **R2 (Call)**. An incoming call shows **Answer** and **Decline**; Circle dismisses and declines it. In a call, **R2** mutes and **Triangle** hangs up. Keep PSCord open during the call.
- **Watch Stream**: in an active server or DM call, press **Square** to watch another member's encrypted H.264 stream. **Circle** stops watching without leaving voice. The viewer plays video; it does not mix the stream's game audio into the call.
- **Sign in from your phone**: scan the QR code with the Discord mobile app. The token stays on the console.
- **Built-in unblock**: works around DNS and SNI-based Discord blocking inside the app (split TLS handshake, unfiltered DNS). No proxy and no system changes on the console.
- **Foreground updates**: check under Settings → Integrations. Published foreground releases open on your phone for manual installation; the checker doesn't switch editions or install updates.
- **Coming back to a call**: if the console suspended PSCord, it rejoins the voice channel when Discord reconnects, and mentions and direct messages raise a system notification.
- **Community**: every few launches, and from Settings, PSCord offers [Desstann Homebrew](https://discord.gg/wfTch3qUa6).

## Roadmap

Checklist of work still ahead. PRs that move any of these forward are welcome.

### Background voice
- [ ] Continue a PSCord call across a title switch through a supported PS5 background-audio session or platform-owned handoff.

### Game streaming
- [ ] Verify [Go Live viewing](docs/STREAM_DIAGNOSTICS.md#go-live-viewing) with an official Discord publisher on PS5 hardware.
- [x] Exercise the sender against a loopback receiver on the separate diagnostics branch.
- [ ] Verify that a friend sees moving gameplay in official Discord after the player switches from PSCord to a game on PS5 13.60. See the [native capture requirement](docs/NATIVE_INTEGRATIONS.md#where-the-native-gameplay-path-stops).

### Security
- [ ] Protect the on-console session token (encrypt `session.txt` or equivalent)
- [ ] Harden LAN web login (`:8090`) with TLS or a one-time code instead of cleartext token handoff

### Voice UX
- [ ] Deafen, server mute, push-to-talk / headset routing, and stage channels

### Chat and media
- [ ] Edit and delete messages, file upload, threads, slash commands / sticker picker
- [ ] Play video attachments; improve GIF and large-embed performance

### Project hygiene
- [ ] Publish a CI ccache snapshot; keep the public repo in sync with the private app tree
- [ ] Keep this roadmap and `docs/PARTY_DAEMON_BG_VOICE.md` accurate as background voice lands

## Go Live troubleshooting

[11.60 versus 13.60: which build, which background ELF, and what the evidence shows](docs/GO_LIVE_BUILD_REVIEW.md).

For the separate diagnostics source branch, [the sender-report guide](docs/STREAM_DIAGNOSTICS.md) explains the Go Live checkpoints. The foreground prerelease does not generate Go Live reports.

## Screenshots

<p align="center">
  <img src="docs/chat.webp" width="49%" alt="A server channel with the member list">
  <img src="docs/voice-call.webp" width="49%" alt="The call screen">
</p>

These are rendered from the app's own interface code with sample data (made-up users and messages). The interface is available in English and Turkish, switchable in the settings.

## Install

1. Use the `PPSA99190.zip` supplied with the [foreground test notes](release/notes-01.000.036.md), or pick the matching foreground tag on [GitHub Releases](https://github.com/DanBudszzz/pscord/releases) if published. Verify the accompanying checksum and back up the current app folder before replacing it; both editions have the same title ID.
2. Extract it and copy the `PPSA99190` folder to `/data/homebrew/`.
3. **PSCord** appears on the home screen, like the other apps in that folder.

## Contributing (PRs welcome)

Pull requests are welcome. **You do not need a local PS5 toolchain.** GitHub Actions builds every PR and push to `main`:

1. Fork and open a PR against `main`.
2. Wait for the **Build** check (lint, host tests, packaged `PPSA99190.zip`).
3. Download the Actions artifact (`pscord-PR…`) to try the build on a console if you can.

Details: [CONTRIBUTING.md](CONTRIBUTING.md) and [docs/PULL_REQUEST_BUILDS.md](docs/PULL_REQUEST_BUILDS.md).

A tag matching `release/foreground.json` → `releaseTag` (`NN.NNN.NNN-foreground.N`) publishes a foreground prerelease from CI. Its numeric prefix matches `sce_sys/param.json` → `contentVersion`.

## Licence

GPL-3.0-or-later (see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)). Built on [ps5-homebrew-ui](https://github.com/blackbearreloaded/ps5-homebrew-ui) and [ps5-native-app-boilerplate](https://github.com/blackbearreloaded/ps5-native-app-boilerplate).

## Support

Questions and bug reports: [Desstann Homebrew Discord](https://discord.gg/wfTch3qUa6) or [GitHub Issues](https://github.com/desstannsoftware/pscord/issues).

PSCord is free. If it is useful, you can [buy me a coffee](https://buymeacoffee.com/desstann).

<img src="docs/buymeacoffee-qr.png" width="160" alt="QR code for buymeacoffee.com/desstann">
