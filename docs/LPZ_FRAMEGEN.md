# LPZ Framegen and Go Live

What happens when LPZ Framegen and PSCord's Go Live capture run at the same
time, what the logs showed, and the settings that keep the two apart. The
observations are from firmware 11.60, GTA VI (PPSA38500 01.002.001) and LPZ
v1.3.3 (MihawkGen + Lossless pack, third buffer, `frame_gen=1`, `guard`).

## What each side touches

- **LPZ Framegen** runs inside the game process. It hooks the title's
  `sceVideoOutSetFlipRate`, presents generated frames through a third output
  buffer, can stage HDR frames, and keeps GPU work going while the game is in
  front. Its own issue tracker records freezes and kernel panics around
  closing a game, changing games and rest mode (`#21`, `#39`, `#41`), and it is
  testing an opt-in "pause generated GPU work on Home" build (`#70`).
- **PSCord Go Live** never writes the game's video output. It asks the
  Resource Arbitrator for the `SCREEN_SHARE` feature (165), opens the system
  `libSceAvcap2` encoder, and reads Annex-B H.264 from it. Capture is torn down
  and reopened when its source goes away.

They share the GPU and the video encoder, but not the same hooks. That makes a
direct crash in PSCord unlikely and a *timing* conflict real: both react to the
same focus/close transitions.

## What the console logs showed

- PSCord's stream log recorded `[stream] capture ended (0x81950009)` when the
  game lost focus, and presence kept reporting GTA VI as running. The session
  treated it as "game closed", paused, and reopened the capture; on the Home
  menu it ended again immediately.
- LPZ's log from the same session shows frame generation still running
  (~33.3 ms per frame, `tela: 167 Hz`, 1.8% dropped frames), so both tools were
  active at once.
- LPZ's previous log says that run ended in the middle of loading ("queda,
  kernel panic, repouso ou console desligado"). GTA VI then crashed with frame
  generation on.
- No kernel dump was captured for that panic (the kernel log had already been
  closed), so the panic cannot be attributed from evidence alone.

## The likely conflict points

1. **Capture teardown on focus loss.** `0x81950009` means the title surface
   ended. LPZ's close/hand-over hooks run at the same moment. This is the most
   plausible path from "go to the Home menu" to a console freeze: LPZ's third
   buffer and PSCord's encoder close compete while the GPU is mid-frame.
2. **Output mode changes.** `vi-patch` and LPZ can switch a title to 1080p or
   120 Hz. `sceAvcap2GetVideoOutMode` then changes and the encoder may refuse
   to reopen (`0x80c78000`, `0x81950008`). Glint documents the same refusal on
   its capture payload, so this is not specific to PSCord.
3. **Frame pacing.** LPZ doubles the title's flip rate while the game still
   asks for 30 Hz. Avcap2 sees a 30-in-60 stream; this is not a crash, but
   timestamps and pacing can drift.
4. **HDR.** PSCord's encoder path is SDR. LPZ's HDR staging plus the third
   buffer is the configuration its own issues call out as the one that freezes
   the console on close. Streaming HDR frame generation is the riskiest mix.

## What PSCord cannot do to LPZ

The daemon renames itself `pscord`, and the background audio pump renames
itself `party-audio` (`sceKernelSetProcessName`). On start, the daemon kills
only `party-audio*` stragglers and its own previous pid (verified against port
9191 and the start time it logged), and `party-audio-pump.elf` kills only
`party-audio*` processes or its own prior verified pid and start time. Neither
ever kills by the generic name `payload.elf`, which is also what LPZ appears as,
so joining voice or restarting the daemon cannot take frame generation down. Go
Live also never writes the game's video output; it only reads the system
encoder.

## What to do

- Use **Whole screen** as the Go Live source when the Home menu has to stay in
  the stream. It avoids the close/reopen cycle on focus loss, which is the
  risky moment. It is SDR-only and falls back to the game surface when the
  firmware refuses the composited tap.
- With **Game only**, stop Go Live before closing a game while LPZ is active.
- Keep HDR off while streaming; the SDR path is the tested one.
- Do not enable 120 Hz output (or a `vi-patch` mode that changes it) during a
  stream.
- LPZ's `LPZ_FOCUS_PAUSE` build (`#70`) is the cooperative fix: it stops
  submitting generated GPU work while Home has focus. Upstream still marks it
  as not console-tested, so it is not a dependency yet.

## Not verified

- Whether PSCord's capture caused or contributed to the kernel panic. There is
  no kernel dump; the evidence only places both tools in the same session.
- Whether the composited tap works on 11.60 and on 13.60+. The 13.60 layout has
  no mapped selector, so whole-screen mode currently logs and stays on the
  game surface there.
- Sustained capture frame rate with frame generation active.
