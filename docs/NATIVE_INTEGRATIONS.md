# Native PS5 integrations (development branch)

The tester's requirement is **native PS5 gameplay in a Discord Go Live tile after switching to another game**. Owning this app's render surface, sending a stream announcement, or passing a loopback RTP test does not establish that property.

The original design **does** have a background owner: `bg-voice.elf`. Its source and capture adapter are still in the repository. The foreground build disables the app-to-daemon handoff and does not link the publisher. The [11.60 / 13.60 build review](GO_LIVE_BUILD_REVIEW.md) traces that difference.

## What the integration build can do

- **Activity:** Settings → Integrations → Show PSCord activity. Off by default. Only the PSCord session's app activity is offered; the client doesn't inspect other titles or borrow other devices' sessions. Discord visibility still applies. “Sent” is local gateway submission, not proof that a friend sees the activity.
- **Updates:** check the project's public foreground release channel manually or opt into a check at launch. A newer compatible build has an official release-page QR. Installation remains manual. Drafts, other editions and releases without the matching app ZIP/checksum are not update candidates. No Discord credential is sent to GitHub.
- **Phone control:** explicitly pair a phone in Integrations while PSCord is open. Pairing is not a Discord sign-in and grants no access to messages or account credentials. Gameplay capture and background control are outside this edition.

## Pair a phone for foreground voice

The [phone controller](../tools/pscord_phone.py) is a separate terminal script. It needs no Discord token or password.

1. Select **Pair phone** and keep the row open. The invitation is valid for one phone for 90 seconds.
2. On the same Wi-Fi, run `python tools/pscord_phone.py` on the phone with PSK-enabled Python 3.13 or later (for example, Termux). Scan the QR as text and paste it at the script's hidden prompt.
3. Type `rooms`, then `join N` to select an ordinary server voice channel. Use `status`, `mute`, `unmute`, `deafen`, `undeafen`, `volume 0–200` or `leave`. Use **Disconnect phone** on the console to revoke access.

Leaving the row cancels an unclaimed invitation. A controller focus loss, Discord session change, disconnect or five minutes of inactivity ends access. If secure randomness or local TLS listening is unavailable in the console sandbox, **Pair phone** displays why. Keep the invitation QR out of support reports.

## What to check on 13.60

For foreground activity, use a second Discord account to observe the profile before enabling the setting, after it is enabled, and after turning it off. For phone voice, have the second account listen while you mute and unmute the console, then confirm that **Disconnect phone** ends control. A displayed status, a QR scan and a received voice change are three different observations.

## Where the native gameplay path stops

| Boundary | Current evidence / required capability |
|---|---|
| Capture another game's video and permitted audio | The normal app can draw its own UI. No supported cross-title capture provider authorized for this title is available in the checkout. |
| Continue after the OS suspends/closes PSCord | An in-app thread, voice engine, or phone connection has the lifetime of the app. Native cross-game voice, presence and publishing require a supported background entitlement or a platform-owned handoff. |
| Publish/receive moving video | Offline sender tests can distinguish capture, transform and socket failures. Only a remote client can attest to decoded moving gameplay. |

Sony documents [PS5 Broadcast](https://www.playstation.com/en-us/support/games/ps5-stream-gameplay-broadcast/) to linked streaming services. Discord documents two native account-linked features: [display the current PSN game as your status and join Discord voice from Game Base](https://support.discord.com/hc/en-us/articles/4419534960919-Discord-and-PlayStation-Network-Connection-FAQ). Those are handled by the platform and do not deliver gameplay frames to PSCord. The [Discord Social SDK](https://docs.discord.com/developers/discord-social-sdk/core-concepts/integration-overview) documents in-game social features; its PS5 support does not establish cross-title capture for a separate app.

**To unblock native integration:** supply the supported provider's public API name or non-confidential contract: who owns the session after title switch, how user-authorized frames/audio are delivered, how a viewer requests a fresh keyframe, and how revocation/stop is reported. No account credentials, firmware offsets, or private SDK files are needed for this discussion.

**Acceptance brief for that implementation:**

```text
On PS5 13.60, start a Discord stream in PSCord, switch to a game, and perform a visible action on cue. Have a second device using official Discord identify the action and see 30 seconds of continuous moving gameplay. Stop sharing and confirm the viewer loses the stream. Repeat after a fresh join. A stream tile or local LIVE indicator alone does not pass.
```
