# PSCord Self-Healing Architecture & Maintainer Runbook

This guide covers the three-pillar self-healing architecture built onto PSCord (`01.000.037`):

1. **Boot-Crumb Safe Mode & A/B Atomic OTA Rollback** (`BootGuard`, `bundle_installer`, `Updater`)
2. **Capability Probing, Prologue Guards & Circuit Breakers** (`CapabilityRegistry`, `sig_scan`, `stream_avcap`, `gamebase`, `bg_client`)
3. **Ed25519-Signed Remote Firmware Profiles & Health / Recovery UI** (`firmware_profile`, `HealthService`, `:9192`, `Settings -> Health & Recovery`)

---

## 1. Boot-Crumb Safe Mode & A/B Rollback

- **Boot counter (`/download0/hui/boot_state.json`)**: Managed by `hui::health::BootGuard` (`src/core/boot_guard.hpp`). Every launch increments `boot_attempts` **before** opening the display or starting background threads.
- **Stability window (`frames >= 900`, ~15 s)**: When PSCord runs cleanly in normal mode for 900 frames, `src/main.cpp` calls `boot_guard.mark_healthy(version)` and `update::Updater::instance().prune_backups()`.
- **Crash-loop Safe Mode**: If two launches exit or crash before `mark_healthy()` with no pending OTA backup (`boot_attempts >= 2`), `begin_boot()` returns `BootAction::enter_safe_mode`.
  - Background daemon (`bg-voice.elf`), daemon watchdog, OTA updater, and remote profile fetches are paused.
  - An amber Safe Mode banner appears, and `Options` opens `Settings -> Health & Recovery` even before signing into Discord.
  - Safe Mode remains sticky until the user activates **Exit Safe Mode & restart** (`clear_safe_mode()`). Backups are **not** pruned while in Safe Mode.
- **Automatic OTA Rollback & Blocklist**: After installing a new bundle (`PSCUPD1\n`), `Updater` calls `record_pending_update(target, previous)` while keeping `.pscu-prev` copies and `.pscu-backup.json` in `/data/homebrew/PPSA99190` (or `/app0`). If the new version fails twice (`BootAction::rollback_pending_update`), the next boot immediately calls `rollback_now()` + `sys::restart()`, blocklists `bad_version` in `boot_state.json` so `Updater` skips it, and logs `auto_rollback_crash_loop`.
- **External rollback detection**: If the Phone Remote (`POST /api/recover?confirm=rollback`) restores the previous build while the app is closed, the next launch detects the restored `rollback_source_version` without `.pscu-backup.json` and automatically blocklists `pending_update_version` (`external_rollback_detected`).
- **Dismissible updater failure**: If an OTA download/verification fails (`Phase::failed`), pressing `Action::back` dismisses the overlay (`Updater::dismiss()`) instead of trapping the user.

---

## 2. Capability Probing, Prologue Guards & Circuit Breakers

- **Circuit breakers (`CapabilityRegistry`, `src/health/capabilities.hpp`)**: Tracks six features (`daemon_rpc`, `syscall_filter`, `avcap_game`, `avcap_screen`, `bg_audio_pump`, `gamebase_card`) keyed by `(fw_raw, avcap_hash, profile_seq)`. Repeated failures trip the breaker (`tripped`) until the user clicks **Retry paused features** or a signed firmware profile updates `profile_seq`.
- **Guarded `libSceAvcap2.sprx` probing (`src/stream/stream_avcap.c`, `src/health/sig_scan.c`)**:
  - Computes a 16-hex SHA-256 prefix (`avcap_hash`) over the first 64 KiB of `libSceAvcap2.sprx` text via `mdbg_copyout`.
  - `13.60` internal helpers (`AVCAP2_QUERY_BUFFERS`, `AVCAP2_STREAM_BUFFER`) are only defaulted when `fw_hi == 0x1360`, and entry prologues (`push rbp; mov rbp, rsp`, `endbr64`, or profile-supplied prologues) are verified with `mdbg_copyout` + `hui_sig_verify_at` before casting to function pointers.
  - Unmapped firmwares (`fw_hi > 0x1360` without a signed rule) or `avcap2_modules` allowlist mismatches fail closed cleanly (`video_supported = 0`) instead of jumping to stale offsets.
- **Kernel pointer & firmware guard (`payload/bg-voice.cpp`, `payload/party-audio-pump.c`)**: `unlock_syscall_filter()` checks firmware allowance (`rule.enable_syscall_unlock` / `fw_hi <= 0x1360`) and verifies the `kproc + 0x3e8` pointer has canonical kernel upper bits (`0xffff000000000000ULL`) before writing kernel memory.
- **Game Base gating (`src/gamebase/gamebase.cpp`)**: Automatically disables `SceShellUI` patching on `fw_hi >= 0x1160` unless enabled by a signed firmware profile or `/data/ps5discord/gamebase.force`, directing players to the Phone Remote (`:9192`).
- **Daemon watchdog (`src/voice/bg_client.cpp`)**: `start_watchdog()` monitors `bg-voice.elf` with exponential backoff (`2s -> 4s -> 8s`), tripping `daemon_rpc` after 3 failed restarts.

---

## 3. Ed25519 Verification & Maintainer Signing Runbook

- **Fail-closed public key (`src/health/signing_key.hpp`)**: `kMaintainerEd25519PubKey[32]` holds the release Ed25519 public key (private seed kept offline in `~/.secrets/pscord-ed25519.key`). `hui::health::crypto::ed25519_verify()` rejects all-zero keys fail-closed so unconfigured builds never accept bogus signatures.
- **Signature policies**:
  - **Firmware profiles (`fw-profiles-v1.json`)**: **Strict Ed25519 required immediately** (`load_signed_profile`), plus monotonic `seq` anti-rollback enforcement and `enable_*` / `avcap_mode` validation.
  - **OTA bundles (`update.json`)**: **Transitional policy** (`require_signature = false` in `Updater::install`): verifies Ed25519 over `"<version>\n<sha256_hex>\n<bundle_bytes>"` strictly whenever `"sig"` is present in `update.json`, while still validating SHA-256 and ELF/FSELF headers for unsigned transitional bundles.

### Generating a Maintainer Signing Key

```bash
python3 tools/sign-profile.py --keygen ~/.secrets/pscord-ed25519.key ~/.secrets/pscord-ed25519.pub
```

Copy the printed 32-byte array into `kMaintainerEd25519PubKey` in `src/health/signing_key.hpp` before building a release (never commit `.key`).

### Signing & Publishing `fw-profiles-v1.json`

Create `fw-profiles-v1.json` (bump `seq` monotonically on every publish):

```json
{
  "schema": 1,
  "seq": 2,
  "min_app_version": "01.000.037",
  "firmwares": {
    "0x1360": {
      "enable_syscall_unlock": true,
      "enable_gamebase": false,
      "whole_screen_sdr": false,
      "avcap_mode": "block_1360",
      "avcap2_modules": [
        {
          "sha256_prefix": "<16-char-hex-from-health-report>",
          "query_buffers_off": "0x1b90",
          "stream_buffer_off": "0x1dc0",
          "query_prologue_hex": "554889e5",
          "stream_prologue_hex": "554889e5"
        }
      ]
    }
  }
}
```

Validate and sign it cleanly with zero external Python dependencies (`tools/ed25519_util.py`):

```bash
python3 tools/sign-profile.py --sign fw-profiles-v1.json \
    --key ~/.secrets/pscord-ed25519.key --out fw-profiles-v1.json.sig
python3 tools/sign-profile.py --verify fw-profiles-v1.json \
    --pub ~/.secrets/pscord-ed25519.pub --sig fw-profiles-v1.json.sig
```

Upload both `fw-profiles-v1.json` and `fw-profiles-v1.json.sig` to `https://github.com/DanBudszzz/pscord/releases/latest/download/`.

### Packing Signed OTA Releases

```bash
python3 tools/make-update-bundle.py dist/PPSA99190 \
    --version 01.000.038 \
    --url https://github.com/DanBudszzz/pscord/releases/latest/download/pscord-update.bin \
    --signing-key ~/.secrets/pscord-ed25519.key \
    --out dist/ota
```

Upload `dist/ota/pscord-update.bin` and `dist/ota/update.json` to GitHub Releases.

---

## 4. Recovery Surfaces (`Settings` & Phone Remote `:9192`)

- **In-app (`Options -> Health & Recovery`)**: Shows Safe Mode/Healthy status, firmware hex, active profile sequence, `avcap_hash`, 6-feature status cards, a QR code for `http://<PS5-IP>:9192/`, **Retry paused features**, **Export health report** (writes redacted JSON to `/download0/hui/health-report.json` and `/download0/hui/dev/health-report.json` without tokens/secrets), **Exit Safe Mode & restart**, and 2-step **Roll back previous version**.
- **Phone Remote (`http://<PS5-IP>:9192/`)**:
  - `GET /api/health` displays non-nominal capability notices in `#healthBanner` and exposes backup metadata.
  - `POST /api/recover?confirm=rollback` restores `.pscu-prev` backups in `/data/homebrew/PPSA99190` when `Origin` matches the `Host`, confirmation equals `rollback`, and no in-app call owns the voice socket.

---

## 5. Verification Coverage

- **Host-verified (Termux aarch64 + clang + ASan/UBSan)**: `BootGuard` state machine & external rollback detection, A/B `PSCUPD1\n` bundle install/swap/rollback/tamper/ELF-magic rejection, `CapabilityRegistry` breakers & `(fw_raw, avcap_hash, profile_seq)` cache invalidation, `hui_sig_find_unique` / `hui_sig_verify_at`, OpenSSL `EVP_PKEY_ED25519` signed profile verification & anti-rollback, `:9192` `/api/health` + `/api/recover` + CSP/Origin checks, `:9191` strict host-part `same_origin()`, RFC 8032 Ed25519 Python test vectors 1–3, and `-fno-exceptions -fno-rtti` syntax checks.
- **Requires CI Linux runner & PS5 console hardware**: Full `make app` / `tools/build-bg-voice.sh` / `party-audio-pump.elf` links (requiring `ps5-payload-sdk` v0.50 + PacBrew + OpenGL SDK) and on-device testing on PS5 11.60 and 13.60 (probing `libSceAvcap2.sprx`, kernel filter unlock, `bg-voice.elf` restarts, OTA `sys::restart()`, controller UX, and frame timings).
