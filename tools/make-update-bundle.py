#!/usr/bin/env python3
# ps5-discord - Packs an app folder into an OTA bundle and writes its update.json.
# Layout (little-endian, read by src/update/bundle_installer.cpp): "PSCUPD1\n", u32
# file count, then per file u16 path length, UTF-8 path, u64 size, bytes.
# SPDX-License-Identifier: MIT
import argparse
import hashlib
import json
import struct
from pathlib import Path

from ed25519_util import sign

parser = argparse.ArgumentParser()
parser.add_argument("app", type=Path, help="built app folder (dist/PPSA99190)")
parser.add_argument("--version", required=True)
parser.add_argument("--url", required=True, help="where the bundle will be downloaded from")
parser.add_argument("--notes", default="")
parser.add_argument("--signing-key", type=Path, default=None,
                    help="optional 32-byte hex Ed25519 seed to emit manifest 'sig'")
parser.add_argument("--out", type=Path, required=True)
args = parser.parse_args()

files = sorted(p for p in args.app.rglob("*") if p.is_file() and p.name != ".DS_Store")
# eboot.bin goes last so everything it loads is already written.
files.sort(key=lambda p: p.name == "eboot.bin")
args.out.mkdir(parents=True, exist_ok=True)
bundle = args.out / "pscord-update.bin"
digest = hashlib.sha256()
with bundle.open("wb") as out:
    def put(data: bytes) -> None:
        out.write(data)
        digest.update(data)

    put(b"PSCUPD1\n" + struct.pack("<I", len(files)))
    for path in files:
        rel = path.relative_to(args.app).as_posix().encode()
        data = path.read_bytes()
        put(struct.pack("<H", len(rel)) + rel + struct.pack("<Q", len(data)))
        put(data)

bundle_size = bundle.stat().st_size
sha_hex = digest.hexdigest()
manifest = {
    "version": args.version,
    "bundle": args.url,
    "size": bundle_size,
    "sha256": sha_hex,
    "notes": args.notes,
}
if args.signing_key is not None:
    seed = bytes.fromhex(args.signing_key.read_text(encoding="utf-8").strip())
    msg = f"{args.version}\n{sha_hex}\n{bundle_size}".encode("utf-8")
    manifest["sig"] = sign(seed, msg).hex()

(args.out / "update.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")
print(f"{bundle} {bundle_size} bytes, {len(files)} files, sha256 {sha_hex}")
