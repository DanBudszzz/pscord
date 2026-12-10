# A viewer is stuck loading Go Live

The diagnostic build keeps two sender reports on the console:

```text
/data/ps5discord/diagnostics/go-live-latest.json
/data/ps5discord/diagnostics/go-live-previous.json
```

Use the app **and its matching streaming component from the same build**. Stock `01.000.033` does not produce these files. Reports start when the streaming component receives an arm/start command, before Discord assigns a stream or capture opens. One file covers that intent and its signaling retries. A new attempt rotates the previous file. You can copy the latest report while the viewer is still loading. If the button was disabled, the component was unavailable, or the command never reached it, there may be no new file: check the timestamp and build, not just the filename.

## One useful retest

1. Use **Game only**, **720p30**, one ordinary server voice channel, and one viewer on an official Discord client. Have the viewer confirm that the PS5 account joined. Run a game with a moving scene. On **13.60**, this source falls back to the game image when Whole screen is requested; testing the Home screen won't measure gameplay capture.
2. Press Go Live once. Have the viewer open the tile and watch for **30 seconds**. Note whether they saw motion, a black picture, or continuous loading. Collect the report before starting a different attempt.
3. On a phone or computer on the same network, with the console's existing FTP service running:

   ```sh
   python tools/stream_report.py --ftp YOUR_PS5_IP --firmware 13.60 --scene game --viewer loading
   ```

   It copies just the named reports to a dated folder under `~/pscord-logs/` and adds `summary.txt`. Use `--port` or `--user` for a custom FTP setup. You can also copy the JSON with your file manager and run `python tools/stream_report.py go-live-latest.json --firmware 13.60 --viewer loading` offline. The firmware and viewer outcome are **tester observations**, not guesses from the sender. To compare with a known-good run, add `--compare path/to/good/go-live-latest.json` and keep the build, game, source, preset, and viewer comparable.

## Locate the first missing evidence

| Report evidence | Interpretation / next check |
|---|---|
| No `stream_created` | The sender hasn't observed its own stream announcement. Check server voice, game visibility, and `voice_timeout` / `create_timeout`. |
| `stream_created` but no usable `server_assigned` | The announcement is not a media connection. A timed-out half-handshake now retires its route; an assignment for another publisher is ignored. |
| `media_ws_failed`, `udp_socket_failed` or `udp_discovery_failed` | Setup stopped before usable capture. Check the media connection on the same network. |
| `capture_unavailable`, or `capture_opened` with no new `video_inputs` | Separate a capture-open failure from an open encoder that returns no usable frames. Check foreground game, `no_video_data`, `privacy_drops`, and the last sample's phase. |
| `video_inputs` increases but `video_transform_empty` increases and no frames complete | Capture is producing data. Check DAVE negotiated vs. active version and `dave_transition_invalid`; an empty output alone does not identify the reason. A negotiated version of zero is not itself an error. |
| `video_partial`, `video_seal_fail` or `video_send_fail` increases | Some frames did not finish local delivery. `last_udp_errno` is the last socket error across audio/video; a short write can have code zero. |
| No `video_idr_complete`, `video_sps_complete` or `video_pps_complete` | Check H.264 decoder startup. These count fully submitted access units whose **input** contained the corresponding Annex-B unit. The encoder's own keyframe flag is tracked separately. |
| `video_complete` and `video_idr_complete` increase, but the viewer spins | The final RTP marker reached the **local socket**. That does not acknowledge network arrival, decryption or decoding. If the viewer's client exposes stats, compare incoming video packets with decoded frames; check a second viewer. |

In the current sender source, opening capture no longer counts as `live`. That phase starts after the local socket accepts an IDR picture and its H.264 parameter sets (SPS/PPS), including when the sets arrive in separate access units. Startup and resume discard dependent pictures rather than sending part of a group of pictures. The sender reads viewer refresh requests even if capture is not producing frames. None of these checkpoints verifies player playback.

## Capture holds and title switches

The pause-and-resume behavior follows the separation of capture and publishing in [twitch-ng's streamer at `5bb3925`](https://github.com/Tenno6/ps5-twitch-ng/blob/5bb392561ff2a35778dbb31e651ab49db9e04496/common/streamer.c). PSCord keeps its Discord media connection open and reports a pause rather than borrowing the BRB clip, RTMP transport, or capture implementation.

- Game-only sharing waits for confirmed focus. A reported focus loss holds both video and audio. An explicit privacy signal from capture also holds both, even if Whole screen was selected.
- Capture reads that straddle a hold are discarded. Audio is drained while held and can publish only after a fresh IDR with fresh decoder configuration has reached the local socket. Packets already sent before the hold cannot be recalled.
- Reopening capture on the same stream preserves the audio and video RTP clocks. The clocks advance past the gap instead of resetting when an encoder is reopened.

The loopback receiver in `make test-stream-sender` checks both focus and capture privacy, decrypts the tagged audio packets to detect leakage, and verifies that both RTP clocks advance across a reopen. These checks do not establish when a PS5 capture provider reports privacy, nor that a real Discord client resumes playback.

`milestones` gives the first and last elapsed milliseconds, count, last media run and a numeric value for each observed stage. `create_timeout.value` is a missing-parts mask: 1 = stream announcement/RTC server, 2 = usable server assignment, 3 = both. `stream_created.value` marks presence of an RTC server ID, `server_assigned.value` marks usable connection details, `stream_deleted.value` is 1 for unauthorized, 2 for user-requested, 3 for stream-ended, otherwise 0. No endpoint, credential, or actual ID is stored. `video_codec.value` is 0 for unspecified, 1 for H.264, 2 for another codec; `transport_mode.value` is 1 for AES-GCM, 2 for XChaCha20-Poly1305, otherwise 0. `session_description.value` is the negotiated DAVE version; `transport_key_present.value` is whether a key was installed. `viewer_count` is a count only; a media-client connection is a separate signal.

`totals` covers the latest media worker; `recent` retains 12 timed samples with their run number. Sampling is at most once per two seconds in the first minute, then once per five seconds, plus a final sample on exit. Initial setup stages are saved even without media. No frame images, audio, packet contents, tokens, names, IDs or addresses are written to these JSON reports. The legacy `app.log`, `bg-voice.log` and `stream.log` are separate files with different content.

## Comparing firmware versions

Use application-level checkpoints common to every version: voice target and stream assignment → media handshake → supported capture opens → H.264 input / SPS / PPS / IDR → media transform → locally accepted RTP → peer decodes motion. `requested.source` is what the user asked for, not a claim about the effective capture surface. A difference only after local packet sends is not evidence of a missing firmware capture hook. A difference before the first input frame narrows the investigation to the supported capture path or the selected scene. The earlier `ps5-discord-ng` self-test is a different sender and cannot serve as a same-build PSCord baseline.

The useful **capture-adapter callbacks** are open/pause/resume/close, encoded-video delivery (including keyframe indication), keyframe requests on viewer join or RTCP feedback, and encoded-audio delivery. Those are media contracts, not firmware-specific patch points. The Discord gateway, DAVE and RTP stages can be tested independently of the console. Compare one known-good firmware against 13.60 through these interfaces before attributing the spinner to a platform change.

**Host verification:** `make test-stream-sender` runs the actual PSCord sender/packetizer/SRTP writer against synthetic capture, scripted signaling/DAVE and an independent loopback UDP receiver. It checks startup with delayed decoder parameters, a refresh request while capture is idle, an empty transform, and a dropped media connection. This is not a PS5 or Discord playback test.

## DAVE sender checks

Go Live has an MLS group separate from the voice call. For an encrypted stream, PSCord sends no H.264 or Opus until the announced transition is active. A prepare event does not change the sender's current key or permit early passthrough. An invalid commit or welcome suspends output and sends an invalid-transition report and a new key package. Output resumes after a valid transition, with a fresh keyframe request. A transport-only stream requires an explicitly negotiated version zero; missing DAVE fields do not stand in for zero.

`make test-stream-sender` also checks one-time transport selection, missing DAVE and invalid transport keys, and the recovery messages sent over the gateway. Its DAVE adapter is a test double. For actual encryption, `make test-stream-replay` links PSCord's production `StreamDave`, pinned libdave/MLS, and an independent MLS viewer. The local fixture exercises an initial commit, rekey while a viewer joins, stale execute rejection, invalid-commit recovery through a welcome, and an explicit downgrade. The receiver authenticates and reassembles the H.264 before FFmpeg compares the decoded pictures; it also verifies Opus decryption across epoch changes. There is no live Discord account or console capture in this test.

For a saved self-test archive use `python3 tools/verify_stream_replay.py --archive <archive.zip>`. It reads only `frame_1.h264` and `frame_2.h264` in a temporary directory. It needs FFmpeg, `pkg-config` with host libavcodec/libswscale/libavutil development files, a host C++20 compiler, OpenSSL, libsodium and the libdave/mlspp sources from the normal foreground build. The default synthetic fixture also needs FFmpeg's libx264 encoder. See the [firmware/build review](GO_LIVE_BUILD_REVIEW.md) for the distinction between replay and console playback.

## Go Live viewing

[`GoLiveVideoReceiver`](../src/stream/video_receiver.hpp) takes ordered, transport-authenticated H.264 RTP for one negotiated source, plus a publisher ratchet from an authorized DAVE session. It accepts single NAL, STAP-A and FU-A payloads. An incomplete picture is discarded on a gap; recovery waits for a fresh IDR and decoder parameters. After DAVE authentication, libavcodec returns packed YUV420 planes with a 90 kHz timestamp. No capture, account, or system-process access is performed by this module.

The call screen enables **Square — Watch Stream** for another member marked live. Choose a person if more than one is live. The main gateway waits for matching stream assignments; a separate receive-only media connection subscribes to the selected video SSRC. The Watch panel updates its texture on the existing OpenGL framebuffer. **Circle** stops watching; **R2** and **Triangle** still mute and leave the parent call. Pausing or ending the subscription clears the picture. This feature does not send media, capture a screen, run in another title, or decode stream audio.

`make test` covers DM and server signaling and texture update/clear decisions. The host replay exercises the production media receiver with a scripted WebSocket and real localhost SRTP, then compares its decoded picture hashes with a separate FFmpeg decode. A wrong MLS key yields no picture. On PS5 13.60, verify with a second consenting account on official Discord: watch 30 seconds of moving video, speak in both directions while watching, then exercise Circle and broadcaster stop separately. No live Discord session or PS5 console is used by the host tests.
