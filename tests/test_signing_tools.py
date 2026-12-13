#!/usr/bin/env python3
# PSCord - Integration tests for Ed25519 signing and OTA bundle CLI tools.
# Copyright (C) 2026 Desstann
# SPDX-License-Identifier: MIT

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

from ed25519_util import public_key, sign, verify  # noqa: E402


class SigningToolsTest(unittest.TestCase):
    def test_rfc8032_test_vectors(self) -> None:
        # RFC 8032 section 7.1 Test Vectors 1-3
        vectors = [
            (
                "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
                "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
                b"",
                "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
            ),
            (
                "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
                "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
                b"\x72",
                "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
                "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",
            ),
            (
                "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
                "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
                b"\xaf\x82",
                "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
                "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
            ),
        ]
        for seed_hex, pub_hex, msg, sig_hex in vectors:
            seed = bytes.fromhex(seed_hex)
            pub = bytes.fromhex(pub_hex)
            sig = bytes.fromhex(sig_hex)
            self.assertEqual(public_key(seed), pub)
            self.assertEqual(sign(seed, msg), sig)
            self.assertTrue(verify(pub, msg, sig))
            tampered = bytearray(msg or b"\x00")
            tampered[0] ^= 1
            self.assertFalse(verify(pub, bytes(tampered), sig))

    def test_sign_profile_cli_and_tamper_rejection(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            priv = root / "priv.hex"
            pub = root / "pub.hex"
            prof = root / "fw-profiles-v1.json"
            sig = root / "fw-profiles-v1.json.sig"

            subprocess.run(
                [sys.executable, str(ROOT / "tools/sign-profile.py"), "--keygen", str(priv), str(pub)],
                check=True,
                capture_output=True,
            )
            prof.write_text(
                json.dumps(
                    {
                        "schema": 1,
                        "seq": 2,
                        "min_app_version": "01.000.037",
                        "firmwares": {
                            "0x1360": {
                                "enable_syscall_unlock": True,
                                "enable_gamebase": False,
                                "whole_screen_sdr": False,
                                "avcap_mode": "block_1360",
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools/sign-profile.py"),
                    "--sign",
                    str(prof),
                    "--key",
                    str(priv),
                    "--out",
                    str(sig),
                ],
                check=True,
            )
            subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools/sign-profile.py"),
                    "--verify",
                    str(prof),
                    "--pub",
                    str(pub),
                    "--sig",
                    str(sig),
                ],
                check=True,
                capture_output=True,
            )

            # Tampering profile fails verification.
            prof.write_text(prof.read_text(encoding="utf-8").replace("0x1360", "0x1380"), encoding="utf-8")
            bad = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools/sign-profile.py"),
                    "--verify",
                    str(prof),
                    "--pub",
                    str(pub),
                    "--sig",
                    str(sig),
                ],
                capture_output=True,
            )
            self.assertNotEqual(bad.returncode, 0)

            # Invalid schema is rejected before signing.
            bad_prof = root / "bad.json"
            bad_prof.write_text('{"schema":1,"seq":1,"firmwares":{"0x1360":{"avcap_mode":"bad"}}}', encoding="utf-8")
            schema_fail = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools/sign-profile.py"),
                    "--sign",
                    str(bad_prof),
                    "--key",
                    str(priv),
                    "--out",
                    str(sig),
                ],
                capture_output=True,
            )
            self.assertNotEqual(schema_fail.returncode, 0)

    def test_make_update_bundle_emits_verifiable_ed25519_sig(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            app = root / "dist" / "PPSA99190"
            (app / "payload").mkdir(parents=True)
            (app / "eboot.bin").write_bytes(b"\x4f\x15\x3d\x1dtest-eboot")
            (app / "payload" / "bg-voice.elf").write_bytes(b"\x7fELFtest-daemon")
            seed = bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
            key_file = root / "release.key"
            key_file.write_text(seed.hex() + "\n", encoding="utf-8")
            out_dir = root / "release"

            subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools/make-update-bundle.py"),
                    str(app),
                    "--version",
                    "01.000.039",
                    "--url",
                    "https://example.invalid/pscord-update.bin",
                    "--signing-key",
                    str(key_file),
                    "--out",
                    str(out_dir),
                ],
                check=True,
                capture_output=True,
            )
            manifest = json.loads((out_dir / "update.json").read_text(encoding="utf-8"))
            bundle_bytes = (out_dir / "pscord-update.bin").read_bytes()
            self.assertEqual(manifest["size"], len(bundle_bytes))
            self.assertEqual(manifest["sha256"], hashlib.sha256(bundle_bytes).hexdigest())
            msg = f"{manifest['version']}\n{manifest['sha256']}\n{manifest['size']}".encode("utf-8")
            self.assertTrue(verify(public_key(seed), msg, bytes.fromhex(manifest["sig"])))


if __name__ == "__main__":
    unittest.main()
