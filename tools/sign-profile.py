#!/usr/bin/env python3
# PSCord - Sign and validate firmware compatibility profiles (fw-profiles-v1.json).
# Copyright (C) 2026 Desstann
# SPDX-License-Identifier: MIT
"""Validates fw-profiles-v1.json against schema and signs/verifies with Ed25519."""

import argparse
import json
import re
import sys
from pathlib import Path

from ed25519_util import keygen, public_key, sign, verify

_FW_RE = re.compile(r"^0x[0-9a-fA-F]{4}$")
_HEX_OFF_RE = re.compile(r"^0x[0-9a-fA-F]+$")
_VER_RE = re.compile(r"^\d{2}\.\d{3}\.\d{3}$")
_AVCAP_MODES = {"base", "delta_1340", "block_1360", "disabled"}


def validate_profile_data(raw: bytes) -> dict:
    data = json.loads(raw.decode("utf-8"))
    if not isinstance(data, dict):
        raise ValueError("profile root must be a JSON object")
    if data.get("schema") != 1:
        raise ValueError("schema must equal 1")
    seq = data.get("seq")
    if isinstance(seq, bool) or not isinstance(seq, int) or seq <= 0:
        raise ValueError("seq must be a positive integer")
    min_ver = data.get("min_app_version", "")
    if min_ver and (not isinstance(min_ver, str) or not _VER_RE.fullmatch(min_ver)):
        raise ValueError("min_app_version must use NN.NNN.NNN")
    fws = data.get("firmwares")
    if not isinstance(fws, dict) or not fws:
        raise ValueError("firmwares must be a non-empty object")
    for key, rule in fws.items():
        if not isinstance(key, str) or not _FW_RE.fullmatch(key):
            raise ValueError(f"invalid firmware key {key!r} (expected 0xNNNN)")
        if not isinstance(rule, dict):
            raise ValueError(f"rule for {key} must be an object")
        for bfield in ("enable_syscall_unlock", "enable_gamebase", "whole_screen_sdr"):
            if bfield in rule and not isinstance(rule[bfield], bool):
                raise ValueError(f"{key}.{bfield} must be boolean")
        mode = rule.get("avcap_mode", "disabled")
        if mode not in _AVCAP_MODES:
            raise ValueError(f"{key}.avcap_mode invalid: {mode!r}")
        mods = rule.get("avcap2_modules", [])
        if not isinstance(mods, list):
            raise ValueError(f"{key}.avcap2_modules must be a list")
        for idx, mod in enumerate(mods):
            if not isinstance(mod, dict):
                raise ValueError(f"{key}.avcap2_modules[{idx}] must be an object")
            prefix = mod.get("sha256_prefix", "")
            if not isinstance(prefix, str) or not re.fullmatch(r"[0-9a-f]{8,64}", prefix):
                raise ValueError(f"{key}.avcap2_modules[{idx}].sha256_prefix invalid")
            for ofield in ("query_buffers_off", "stream_buffer_off"):
                if ofield in mod and (not isinstance(mod[ofield], str) or not _HEX_OFF_RE.fullmatch(mod[ofield])):
                    raise ValueError(f"{key}.avcap2_modules[{idx}].{ofield} must be 0x... hex")
            for pfield in ("query_prologue_hex", "stream_prologue_hex"):
                if pfield in mod:
                    hx = mod[pfield]
                    if not isinstance(hx, str) or len(hx) % 2 != 0 or not re.fullmatch(r"[0-9a-fA-F]*", hx):
                        raise ValueError(f"{key}.avcap2_modules[{idx}].{pfield} must be even hex")
    return data


def _read_hex(path: Path, expected_len: int) -> bytes:
    raw = bytes.fromhex(path.read_text(encoding="utf-8").strip())
    if len(raw) != expected_len:
        raise ValueError(f"{path} must decode to {expected_len} bytes, got {len(raw)}")
    return raw


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate and Ed25519-sign fw-profiles-v1.json")
    parser.add_argument("--keygen", nargs=2, metavar=("PRIV_HEX", "PUB_HEX"))
    parser.add_argument("--sign", metavar="PROFILE_JSON")
    parser.add_argument("--verify", metavar="PROFILE_JSON")
    parser.add_argument("--key", metavar="PRIV_HEX")
    parser.add_argument("--pub", metavar="PUB_HEX")
    parser.add_argument("--sig", metavar="SIG_FILE")
    parser.add_argument("--out", metavar="SIG_OUT")
    args = parser.parse_args()

    if args.keygen:
        seed, pub = keygen()
        priv_path = Path(args.keygen[0])
        pub_path = Path(args.keygen[1])
        priv_path.write_text(seed.hex() + "\n", encoding="utf-8")
        pub_path.write_text(pub.hex() + "\n", encoding="utf-8")
        try:
            priv_path.chmod(0o600)
        except OSError:
            pass
        cpp_bytes = ", ".join(f"0x{b:02x}" for b in pub)
        print(f"Wrote private seed -> {priv_path}")
        print(f"Wrote public key   -> {pub_path}")
        print(f"C++ key array:\n{{ {cpp_bytes} }}")
        return 0

    if args.sign:
        if not args.key:
            parser.error("--sign requires --key")
        profile_path = Path(args.sign)
        raw = profile_path.read_bytes()
        validate_profile_data(raw)
        seed = _read_hex(Path(args.key), 32)
        sig_hex = sign(seed, raw).hex()
        out_path = Path(args.out) if args.out else Path(str(profile_path) + ".sig")
        out_path.write_text(sig_hex + "\n", encoding="utf-8")
        print(f"Signed {profile_path} (pub={public_key(seed).hex()[:16]}...) -> {out_path}")
        return 0

    if args.verify:
        if not args.pub:
            parser.error("--verify requires --pub")
        profile_path = Path(args.verify)
        raw = profile_path.read_bytes()
        validate_profile_data(raw)
        sig_path = Path(args.sig) if args.sig else Path(str(profile_path) + ".sig")
        sig = _read_hex(sig_path, 64)
        pub = _read_hex(Path(args.pub), 32)
        if not verify(pub, raw, sig):
            print("Signature verification FAILED", file=sys.stderr)
            return 1
        print(f"Verified {profile_path} OK")
        return 0

    parser.print_help()
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
