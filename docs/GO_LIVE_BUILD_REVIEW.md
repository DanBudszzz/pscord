# Which PSCord build was tested on 11.60 and 13.60?

**11.60 is a useful working baseline for the original app and its background ELF.** It is not a baseline for a foreground-only ZIP. They reach different code before firmware-specific capture is even considered.

## Trace from the release to the sender

| Build | What the files and code establish |
|---|---|
| `01.000.033`, tag at `da0d174` | The release lists both `PPSA99190.zip` (31,630,045 bytes) and `bg-voice.elf` (11,922,000 bytes). The original folder builder also placed the background component in the app folder. `Client::toggle_stream` handed the server voice session to the daemon. The daemon's gateway and media worker owned publishing when the app closed. |
| Diagnostics, `c50f8f7` | Same numeric `contentVersion` as `.033`; different gateway/session source with per-attempt sender reports. Stock `.033` does not produce those JSON reports. A version string alone cannot distinguish the two builds. |
| Published `01.000.034-foreground.1` | Exact ZIP inventory: no background ELF. Foreground voice runs in the app. |
| Local `01.000.035`, foreground | Exact ZIP inventory: no background ELF. Activity, release checks and paired voice controls are in the app. The foreground manifest verifier rejects a claim of Go Live or background voice. |

The foreground builder [sets `PSCORD_FOREGROUND_ONLY`](../tools/build-foreground.sh). The [controller handler](../src/concepts/discord.cpp) gates the Go Live action on `!dc::edition::foreground`; [`Client::toggle_stream`](../src/dc/client.cpp) returns immediately for the foreground edition, and [`voice::bg::available()`](../src/foreground/services.cpp) returns false. Loading an older ELF separately cannot make that app send the handoff.

The legacy capture source has the **same Git blob `a04192a3e6c4`** at `.033`, `c50f8f7`, the foreground base `b157991` and in the reviewed checkout. The packetizer and transport framing also compare equal to `.033`. Before the repair below, so did the DAVE adapter. The gateway and media session changed in the diagnostics branch; the [foreground link inventory](../tools/foreground_package.py) excludes the streamer. The historical ELF combines its media work with process-credential changes and system-process access. There is no new standalone gameplay ELF in this handoff.

## What the two firmware records actually show

- **PSCord on 11.60:** the tester reports working Go Live on an earlier build. Independently, [the repository's console notes](REMOTE.md#verification) document the daemon's `phase=live` and about **30 fps**. The notes do not include a remote decoder trace. The [focus-change notes](LPZ_FRAMEGEN.md#what-the-console-logs-showed) distinguish a running title from a capture that ended when focus changed. The [11.60 Game Base document](GAMEBASE-11.60.md) concerns the optional system card; it is not the video renderer.
- **PSCord on 13.60:** the original source already selects a distinct capture path for 13.60. [Its own documentation](BACKGROUND.md#milestone-3--go-live) calls the port unconfirmed on hardware; [Whole screen falls back to the game image there](LPZ_FRAMEGEN.md#not-verified). A Home-menu check cannot establish that gameplay capture is broken. No failing PSCord sender report from this firmware was available for this review.
- **Supplied 13.60 archive:** the log identifies **`ps5-discord-ng`**, not the PSCord daemon. `report.json` records 191 video frames, 3 keyframes and 160 audio packets. Each of the two saved Annex-B samples contains 34 NAL units, including SPS, PPS and IDR data. Those are usable inputs for a media compatibility test, not observations made at a friend's Discord client.

## Receiver-checked sender repair

The original media adapter allocated the library's generic ciphertext estimate. On the supplied, independently decodable multi-slice keyframes that estimate did not cover the complete protected picture. The first replay reached the receiver but DAVE rejected the reassembled frame. The smaller synthetic fixture did not expose this difference.

[`StreamDave::encrypt`](../src/stream/stream_dave.cpp) now uses a [bounded output buffer](../src/stream/dave_frame.hpp) that accounts for H.264 prefix normalization and the complete DAVE trailer. It retains the library's estimate when larger and checks the written length before publishing. The receiver replay calls this same production routine. No firmware capture changes were needed for this repair.

| Supplied keyframe | Authenticated localhost datagrams | Independent decoder result | Decoded YUV420P SHA-256 (prefix) |
|---|---:|---|---|
| `frame_1.h264` (18,149 bytes) | 34 | 1920×1080; matches direct decode | `105571d8142e6f7d` |
| `frame_2.h264` (19,213 bytes) | 34 | 1920×1080; matches direct decode | `5ae177e7a91cee8a` |

Each keyframe exceeded the old estimate. The received encrypted bytes matched the pre-RTP bytes; a fresh libdave decryptor with the correct test ratchet succeeded and the wrong key failed. FFmpeg compared raw picture hashes, not encoded file sizes. The two pictures are distinct. The real-sample replay passed with AddressSanitizer and UndefinedBehaviorSanitizer; the synthetic cases exercised FU-A fragmentation as well. The media adapter and media session compiled against the PS5 SDK. Signaling, live MLS group membership, the running PSCord capture adapter, and 30 seconds of viewer playback on 13.60 were **not** tested by this replay. The archives and decoded pictures are not distributed with the build.

The [current DAVE replay](STREAM_DIAGNOSTICS.md#dave-sender-checks) also exercises the production sender's group handshake with a separate local MLS viewer. On the previous source it failed because a negotiated DAVE v1 sender produced media before it had a key. The repaired sender withheld media until execution and reproduced both 1080p hashes above. The fixture also checked Opus across a viewer-join rekey and after recovery from an invalid transition. This confirms local protocol and media handling, not interoperability with Discord's live gateway.

## Passing the actual request

```text
On PS5 13.60, use an identified PSCord app and matching background sender. Start Go Live in server voice, switch to a game and perform a visible action on the viewer’s cue. Pass when a second account in official Discord identifies the action, sees 30 seconds of moving gameplay, can leave and rejoin, and sees the stream end when stopped.
```

For an already observed failure, record the **app and running ELF revision**, scene, first sender status/error, and whether the viewer saw no tile, loading, a frozen picture or motion. For the diagnostics build the content-free `go-live-latest.json` ties these to one attempt. The comparison tool withholds a firmware-divergence finding for different/unknown revisions or different capture settings. Neither an artifact checksum nor a successful local send is a receiver acknowledgment.
