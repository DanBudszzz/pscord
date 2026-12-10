# PSCord 01.000.035 — foreground integrations

**Settings → Integrations** brings back three user-controlled features while PSCord is open:

- **Show PSCord activity** shares the app name on your own Discord session when its visibility settings permit. Off by default; it does not track other titles.
- **Paired phone voice controls:** select **Pair phone**, scan the one-use QR, and enter it in `python tools/pscord_phone.py` on the same Wi-Fi. The terminal controller supports channel selection, mute/deafen, volume and leave. It needs PSK-enabled Python 3.13 or later. **Disconnect phone** revokes the session.
- **Foreground release checks:** check now or opt into checking at launch. When a newer published foreground build and its expected assets are found, scan the release-page QR for manual installation. Installation is not automatic.

Text, DM calls and server voice remain foreground features. There is **no native cross-title gameplay Go Live or background voice** in this ZIP. Unlike the original two-component build, this app does not hand a call to `bg-voice.elf`. The separate sender-source repair was verified with saved 13.60 video on a host; it is not linked into the foreground app. Discord profile visibility, console LAN pairing and live viewer playback require hardware tests.

## Call and voice QA build

- Switching server voice rooms waits for a fresh server assignment. A server failover reconnects only once the replacement supplies both its address and token; incomplete updates no longer drop private calls.
- The call screen shows when audio is still connecting or waiting for encryption. A stalled audio-transport setup tells you to leave and rejoin. If the microphone cannot open, you can still listen and see the microphone error.
- To validate on 13.60, keep PSCord open. Place and answer a one-to-one call in both directions with an official Discord client; confirm that each person can hear the other. Repeat in an ordinary server voice room, then switch rooms and confirm audio resumes. A roster or green connection label is not proof of two-way audio.
