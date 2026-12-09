# PSCord 01.000.034 — Foreground prerelease

Chat, ordinary server voice and one-to-one voice calls while PSCord is open.

- In **Direct Messages**, open a friend's one-to-one conversation and press **R2 · Call**. Incoming calls show **Answer** and **Decline**. In a call, **R2** mutes, **Triangle** hangs up, and **Circle** returns to chat.
- For server voice, select a speaker-icon channel and press **✕**. Both private and server calls use the app's own microphone and speaker path.
- Sign in by scanning the on-screen QR code with the official Discord mobile app. The About screen identifies the foreground edition.
- **Edition scope:** no background calls, game capture/Go Live, phone remote or automatic update. This prerelease is not a fix for a viewer stuck loading a gameplay stream. `01.000.033` is a separate stable release.

**Install:** Download `PPSA99190.zip` and `SHA256SUMS`; `sha256sum -c SHA256SUMS` verifies the ZIP. Fully close PSCord, back up the existing app folder, then replace it with the extracted `PPSA99190` folder using your usual homebrew file manager. The final path is `/data/homebrew/PPSA99190/eboot.bin`. The title ID is unchanged, so this is not a side-by-side installation. Replace the folder rather than overlaying a new edition on old files.

**Hardware check:** Ask a friend to confirm the DM rings, answer, exchange a different word in each direction, and hang up. Offline tests cover signaling and controller flows; live Discord interoperability, microphone routing and PS5 firmware 13.60 audio are not hardware-verified.
