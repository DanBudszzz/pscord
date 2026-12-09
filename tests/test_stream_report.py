"""PSCord - Sender-report classification and collection boundaries.
Copyright (C) 2026 Desstann
SPDX-License-Identifier: MIT
"""

import importlib.util
import json
import unittest
from pathlib import Path
from unittest.mock import patch

spec = importlib.util.spec_from_file_location(
    "stream_report", Path(__file__).resolve().parents[1] / "tools/stream_report.py"
)
report = importlib.util.module_from_spec(spec)
spec.loader.exec_module(report)


def sample(ms, raw=10, complete=10, idr=1):
    return {
        "ms": ms,
        "run": 1,
        "phase": "live",
        "viewers": 1,
        "dave_active": 1,
        "raw": raw,
        "idr": idr,
        "complete": complete,
        "sent_idr": idr,
        "packets": complete * 3,
        "transform_empty": 0,
        "seal_fail": 0,
        "send_fail": 0,
    }


def active():
    t = {
        "video_inputs": 10,
        "idr_frames": 1,
        "video_complete": 10,
        "video_idr_complete": 1,
        "video_partial": 0,
        "video_packets_sent": 30,
        "video_transform_empty": 0,
        "video_seal_fail": 0,
        "video_send_fail": 0,
        "last_udp_errno": 0,
        "audio_inputs": 2,
        "audio_packets_sent": 2,
        "video_sps_complete": 1,
        "video_pps_complete": 1,
        "keyframe_requests": 1,
    }
    marks = {
        k: {"last_run": 1, "value": 1, "last_ms": 100, "count": 1}
        for k in (
            "media_start",
            "media_ws_connected",
            "udp_discovered",
            "session_description",
            "transport_key_present",
            "video_codec",
            "capture_opened",
            "stream_created",
            "server_assigned",
            "viewer_count",
        )
    }
    return {
        "schema": "pscord.go-live/1",
        "build": "abc1234",
        "attempt": 1,
        "elapsed_ms": 6000,
        "media_run": 1,
        "intent_ended": False,
        "voice_target_at_start": True,
        "requested": {"source": "game", "width": 1280, "height": 720, "fps": 30},
        "milestones": marks,
        "totals": t,
        "recent": [sample(1000, 2, 2, 0), sample(6000)],
    }


class StreamReportTests(unittest.TestCase):
    def test_live_phase_can_have_no_frames(self):
        r = active()
        r["recent"] = [sample(1000), sample(6000)]
        self.assertEqual(report.finding(r)[0], "video capture")

    def test_distinguishes_transform_seal_socket_and_idr(self):
        for field, label in [
            ("transform_empty", "media transform"),
            ("seal_fail", "transport encryption"),
            ("send_fail", "local UDP send"),
        ]:
            with self.subTest(field=field):
                r = active()
                r["recent"][-1]["complete"] = 2
                r["recent"][-1][field] = 5
                self.assertEqual(report.finding(r)[0], label)
        r = active()
        r["totals"]["video_idr_complete"] = 0
        self.assertEqual(report.finding(r)[0], "first keyframe")
        r = active()
        r["totals"]["video_pps_complete"] = 0
        self.assertEqual(report.finding(r)[0], "decoder configuration")

    def test_older_success_does_not_certify_new_media_run(self):
        r = active()
        r["media_run"] = 2
        r["milestones"]["media_ws_failed"] = {"last_run": 2}
        self.assertEqual(report.finding(r)[0], "media connection")

    def test_foreground_fallback_and_viewer_observation_not_assumed(self):
        r = active()
        r["requested"]["source"] = "whole_screen"
        text = report.describe(r, "13.60", "home", "loading", active())
        self.assertIn("sender submitted video", text)
        self.assertIn("viewer=loading", text)
        self.assertIn("falls back to the game image", text)
        self.assertIn("Only the receiver", text)

    def test_pre_media_failure_and_cross_firmware_comparison(self):
        r = active()
        r["media_run"] = 0
        r["recent"] = []
        r["milestones"] = {k: {"last_run": 0} for k in ("create_requested", "create_timeout")}
        r["totals"] = {k: 0 for k in r["totals"]}
        self.assertEqual(report.finding(r)[0], "stream request")
        self.assertIn("missing here: stream announced", report.describe(r, baseline=active()))

    def test_late_viewer_with_old_keyframe_is_not_reported_as_fresh(self):
        r = active()
        r["recent"][0]["sent_idr"] = r["recent"][-1]["sent_idr"]
        self.assertIn("no fresh complete IDR", report.describe(r, viewer="loading"))

    def test_unmatched_build_or_capture_request_cannot_name_a_firmware_divergence(self):
        current = active()
        current["media_options"] = dict(current["requested"])
        for mismatch in (
            "different revision",
            "unknown revision",
            "different request",
            "different media options",
        ):
            base = active()
            base["media_options"] = dict(base["requested"])
            if mismatch == "different revision":
                base["build"] = "def5678"
            elif mismatch == "unknown revision":
                base["build"] = "unknown"
            elif mismatch == "different request":
                base["requested"]["source"] = "whole_screen"
            else:
                base["media_options"]["width"] = 1920
            with self.subTest(mismatch=mismatch):
                text = report.describe(current, "13.60", "game", "loading", base)
                self.assertIn("Comparison withheld", text)
                self.assertNotIn("First sender checkpoint", text)

    def test_negotiated_dave_with_no_active_transition_is_not_proof_of_playback(self):
        r = active()
        r["recent"][-1]["dave_active"] = 0
        self.assertEqual(report.finding(r)[0], "DAVE transition not confirmed")

    def test_collector_reads_only_named_diagnostic_reports(self):
        raw = json.dumps(active()).encode()
        commands = []

        class Server:
            def __init__(self, timeout):
                pass

            def __enter__(self):
                return self

            def __exit__(self, *args):
                pass

            def connect(self, *args):
                pass

            def login(self):
                pass

            def cwd(self, path):
                self.path = path

            def retrbinary(self, cmd, save):
                commands.append((self.path, cmd))
                if cmd.endswith(report.PREVIOUS):
                    raise report.error_perm("550 Missing")
                save(raw)

        with patch.object(report, "FTP", Server):
            out = report.fetch_reports("127.0.0.1", 2121, None)
        self.assertEqual(list(out), [report.LATEST])
        self.assertEqual(
            commands, [(report.FOLDER, "RETR " + n) for n in (report.LATEST, report.PREVIOUS)]
        )

    def test_unrelated_or_oversized_files_are_rejected(self):
        for data in (b'{"passed":1,"phase":"done"}', b"x" * (report.LIMIT + 1)):
            with self.assertRaises(ValueError):
                report.parse(data)


if __name__ == "__main__":
    unittest.main()
