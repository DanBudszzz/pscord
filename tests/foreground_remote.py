"""PSCord - Real TLS loopback tests for the synthetic foreground voice fixture.
Copyright (C) 2026 Desstann
SPDX-License-Identifier: MIT
"""

import contextlib
import io
import json
import os
import select
import socket
import ssl
import subprocess
import sys
import time
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import pscord_phone as phone


def intent(op, *, expected_call="31", guild="", channel="", volume=100, live=True):
    return {"op": op, "account": "11", "generation": 41, "expected_call": expected_call,
            "guild": guild, "channel": channel, "volume": volume, "live": live}


class RemoteTest(unittest.TestCase):
    def setUp(self):
        r, w = os.pipe()
        self.secret = os.fdopen(r, "r", encoding="ascii")
        try:
            self.fixture = subprocess.Popen(
                [BINARY, str(w)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                pass_fds=(w,), text=True, encoding="utf-8",
            )
        finally:
            os.close(w)
        self.addCleanup(self.finish)

    def finish(self):
        self.secret.close()
        self.fixture.communicate("quit\n", timeout=4)
        self.assertEqual(self.fixture.returncode, 0)

    def local(self, cmd):
        self.fixture.stdin.write(cmd + "\n")
        self.fixture.stdin.flush()
        self.assertTrue(select.select([self.fixture.stdout], [], [], 3)[0], "Fixture timed out")
        result = self.fixture.stdout.readline().strip()
        self.assertTrue(result, "Fixture exited")
        return result

    def queued(self):
        return json.loads(self.local("intents"))

    def wait_state(self, prefix, seconds=4):
        end = time.monotonic() + seconds
        state = self.local("state")
        while not state.startswith(prefix) and time.monotonic() < end:
            if state.startswith("failed") and not prefix.startswith("failed"):
                break
            time.sleep(0.01)
            state = self.local("state")
        self.assertTrue(state.startswith(prefix), f"Expected {prefix}, got {state}")
        return state

    def offer(self):
        self.local("start")
        self.wait_state("pairing 1")
        self.local("qr")
        pair = phone.parse_pairing(self.secret.readline().strip())
        self.assertEqual(pair.host, "127.0.0.1")  # No test may connect outside this fixture.
        return pair

    def paired(self):
        tls = phone.connect(self.offer())
        self.addCleanup(tls.close)
        self.wait_state("connected 0")
        return tls

    def test_pairing_requires_ready_foreground_account(self):
        self.assertTrue(self.local("state").startswith("off 0"))
        self.local("unscoped")
        self.local("start")
        self.wait_state("failed 0")
        self.local("renew")
        self.local("logout")
        self.local("start")
        self.wait_state("failed 0")
        self.assertEqual(self.queued(), [])

    def test_only_the_qr_key_can_complete_mutual_tls(self):
        pair = self.offer()
        wrong = phone.Pairing(pair.host, pair.port, bytes(b ^ 1 for b in pair.key))
        with self.assertRaises(ssl.SSLError):
            phone.connect(wrong)
        cert_only = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        cert_only.minimum_version = cert_only.maximum_version = ssl.TLSVersion.TLSv1_2
        cert_only.check_hostname = False
        cert_only.verify_mode = ssl.CERT_NONE
        cert_only.set_ciphers("ECDHE-RSA-AES128-GCM-SHA256")
        with socket.create_connection((pair.host, pair.port), 2) as raw, self.assertRaises(ssl.SSLError):
            cert_only.wrap_socket(raw, server_hostname="localhost")
        with socket.create_connection((pair.host, pair.port), 2) as raw:
            raw.sendall(b"mute\n")
        self.assertEqual(self.queued(), [])
        with phone.connect(pair) as tls:
            self.assertEqual(tls.cipher()[0], phone.CIPHER)
            self.assertTrue(phone.request(tls, "status")["in_call"])

    def test_unsuccessful_pairings_retire_the_offer(self):
        pair = self.offer()
        wrong = phone.Pairing(pair.host, pair.port, bytes(b ^ 1 for b in pair.key))
        for _ in range(5):
            with self.assertRaises(ssl.SSLError):
                phone.connect(wrong)
        self.assertIn("unsuccessful", self.wait_state("failed 0"))
        with self.assertRaises(OSError):
            phone.connect(pair)

    def test_expiry_and_qr_rotation(self):
        old = self.offer()
        self.assertIn("expired", self.wait_state("off 0"))
        with self.assertRaises(OSError):
            phone.connect(old)
        new = self.offer()
        self.assertTrue(old.key != new.key, "Each local pairing action needs a fresh secret")
        with self.assertRaises(ssl.SSLError):
            phone.connect(phone.Pairing(new.host, new.port, old.key))
        with phone.connect(new) as tls:
            self.assertTrue(phone.request(tls, "status")["in_call"])

    def test_revocation_during_pairing_and_while_connected(self):
        pair = self.offer()
        with socket.create_connection((pair.host, pair.port), 2):
            start = time.monotonic()
            self.local("stop")
            self.assertLess(time.monotonic() - start, 0.5)
        self.wait_state("off 0")
        with self.assertRaises(OSError):
            phone.connect(pair)
        another = self.offer()
        with phone.connect(another) as tls:
            self.wait_state("connected 0")
            self.local("start")  # Repeated UI activation must not open a second listener.
            with self.assertRaises(OSError):
                phone.connect(another)
            self.assertTrue(phone.request(tls, "mute")["ok"])
            self.local("hold")  # Simulate Client having locked the weak_ptr before revocation.
            self.assertEqual(self.queued(), [intent("mute")])
            start = time.monotonic()
            self.local("stop")
            self.assertLess(time.monotonic() - start, 0.5)
            with self.assertRaises(OSError):
                phone.request(tls, "unmute")
        self.assertEqual(self.queued(), [intent("mute", live=False)])

    def test_idle_socket_expires_even_with_an_unfinished_request(self):
        tls = self.paired()
        self.assertTrue(phone.request(tls, "volume 65")["ok"])
        self.local("hold")
        tls.sendall(b"mu")
        self.assertIn("inactivity", self.wait_state("off 0"))
        with self.assertRaises(OSError):
            phone.request(tls, "te")
        self.assertEqual(self.queued(), [intent("volume", volume=65, live=False)])

    def test_disconnect_spends_queued_join_even_after_another_pairing(self):
        pair = self.offer()
        with phone.connect(pair) as tls:
            self.assertTrue(phone.request(tls, "join 22 61")["ok"])
            self.local("hold")
            self.assertEqual(self.queued(), [intent("join", expected_call="", guild="22", channel="61")])
        self.wait_state("off 0")
        with self.assertRaises(OSError):
            phone.connect(pair)
        tls = self.paired()
        self.assertTrue(phone.request(tls, "leave")["ok"])
        self.assertEqual(self.queued(), [intent("join", expected_call="", guild="22", channel="61", live=False),
                                         intent("leave")])

    def test_controls_queue_scoped_operations_and_report_actual_call_state(self):
        tls = self.paired()
        status = {"phase": "connected", "in_call": True, "muted": False, "deafened": False, "volume": 100}
        self.assertEqual(phone.request(tls, "status"), status)
        for action in ("mute", "deafen", "unmute"):
            self.assertEqual(phone.request(tls, action), {"ok": True})
        self.assertEqual(phone.request(tls, "status"), status)  # The fixture has not dispatched anything.
        for action in ("undeafen", "volume 145", "leave"):
            self.assertEqual(phone.request(tls, action), {"ok": True})
        self.assertEqual(self.queued(), [intent("mute"), intent("deafen"), intent("unmute"),
                                         intent("undeafen"), intent("volume", volume=145), intent("leave")])

    def test_volume_bounds_and_fixed_actions(self):
        tls = self.paired()
        for command in ("volume 201", "volume -1", "volume 2.5", "volume 4 x", "logout", "stream"):
            self.assertIn("error", phone.request(tls, command))
        for val in (0, 200):
            self.assertTrue(phone.request(tls, f"volume {val}")["ok"])
        self.assertEqual(self.queued(), [intent("volume", volume=0), intent("volume", volume=200)])

    def test_room_selection_filters_and_revalidates_current_guild_channel_pair(self):
        tls = self.paired()
        first = phone.request(tls, "rooms 0")
        second = phone.request(tls, f"rooms {first['next']}")
        self.assertEqual(first["next"], 8)
        self.assertIsNone(second["next"])
        listed = first["rooms"] + second["rooms"]
        self.assertEqual({r["channel_id"] for r in listed}, {"31", "61"} | {str(i) for i in range(40, 49)})
        self.assertTrue(all(set(r) == {"guild_id", "channel_id", "guild", "channel"} for r in listed))
        self.assertEqual(listed[0]["channel"], 'Voice "room"\n\x1b 🎵')
        self.assertNotIn("unrelated", str(listed))
        for invalid in ("join 21 61", "join 21 33", "join  81", "join 21 32"):
            self.assertIn("error", phone.request(tls, invalid))
        self.local("hide")
        self.assertIn("error", phone.request(tls, "join 21 31"))
        self.assertTrue(phone.request(tls, "join 22 61")["ok"])
        self.assertEqual(self.queued(), [intent("join", expected_call="", guild="22", channel="61")])

    def test_account_switch_revokes_before_dispatch(self):
        tls = self.paired()
        self.local("swap")
        with self.assertRaises(OSError):
            phone.request(tls, "unmute")
        self.assertIn("account", self.wait_state("off 0"))
        self.assertEqual(self.queued(), [])

    def test_call_move_and_new_generation_of_same_account(self):
        tls = self.paired()
        self.assertTrue(phone.request(tls, "leave")["ok"])
        self.local("hold")
        self.local("move")
        self.assertTrue(phone.request(tls, "unmute")["ok"])
        self.assertEqual(self.queued(), [intent("leave"), intent("unmute", expected_call="61")])
        self.local("renew")
        with self.assertRaises(OSError):
            phone.request(tls, "deafen")
        self.assertIn("session", self.wait_state("off 0"))
        self.assertEqual(self.queued(), [intent("leave", live=False),
                                         intent("unmute", expected_call="61", live=False)])

    def test_request_rate_and_frame_limits(self):
        tls = self.paired()
        for _ in range(8):
            self.assertTrue(phone.request(tls, "status")["in_call"])
        with self.assertRaises(OSError):
            phone.request(tls, "mute")
        self.assertIn("too many requests", self.wait_state("off 0"))
        tls = self.paired()
        tls.sendall(b"x" * 64)
        self.assertIn("invalid", self.wait_state("off 0"))
        self.assertEqual(self.queued(), [])

    def test_interactive_phone_only_joins_the_selected_entry(self):
        tls = self.paired()
        output = io.StringIO()
        with patch("builtins.input", side_effect=["rooms", "more", "join 3", "status", "quit"]), \
                contextlib.redirect_stdout(output):
            phone.controller(tls)
        self.assertIn("A second club / A different channel", output.getvalue())
        self.assertIn("in call: True", output.getvalue())
        self.assertNotIn("\x1b", output.getvalue())
        self.assertEqual(self.queued(), [intent("join", expected_call="", guild="22", channel="61")])

    def test_parser_takes_a_numeric_local_address_and_exactly_one_secret(self):
        demo = "71" * 32
        for prefix in ("http://", "pscord-voice://example.invalid:", "pscord-voice://0.0.0.0:",
                       "pscord-voice://192.0.2.1:", "pscord-voice://127.0.0.1:65536/v1#"):
            with self.assertRaises(ValueError):
                phone.parse_pairing(prefix + "5555/v1#" + demo)
        with self.assertRaises(ValueError):
            phone.parse_pairing("pscord-voice://127.0.0.1:5555/v1#" + demo[:-1])
        self.assertNotIn(demo, repr(phone.parse_pairing("pscord-voice://127.0.0.1:5555/v1#" + demo)))


if __name__ == "__main__":
    BINARY = sys.argv.pop(1)
    unittest.main(verbosity=2)
