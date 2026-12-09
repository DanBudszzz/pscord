#!/usr/bin/env python3
"""PSCord - Read a Go Live diagnostic report or collect it from your console.
Copyright (C) 2026 Desstann
SPDX-License-Identifier: MIT
"""

import argparse
import json
import os
import re
from datetime import datetime
from ftplib import FTP, all_errors, error_perm
from getpass import getpass
from ipaddress import ip_address
from pathlib import Path
from tempfile import mkdtemp

FOLDER = "/data/ps5discord/diagnostics"
LATEST, PREVIOUS = "go-live-latest.json", "go-live-previous.json"
LIMIT = 128 * 1024
READ_ERRORS = all_errors + (ValueError, KeyError, TypeError)


def parse(data):
    if len(data) > LIMIT:
        raise ValueError("Diagnostic report exceeds the size limit")
    r = json.loads(data)
    if not isinstance(r, dict) or r.get("schema") != "pscord.go-live/1":
        raise ValueError("Expected a PSCord go-live-latest.json or go-live-previous.json")
    if not isinstance(r.get("build"), str) or not re.fullmatch(
        r"unknown|[0-9a-f]{7,64}", r["build"]
    ):
        raise ValueError("Unrecognized diagnostic build revision")
    if (
        not isinstance(r.get("milestones"), dict)
        or not isinstance(r.get("totals"), dict)
        or not isinstance(r.get("recent"), list)
    ):
        raise TypeError("Incomplete Go Live report")
    if any(not isinstance(x, dict) for x in (*r["milestones"].values(), *r["recent"])):
        raise ValueError("Malformed milestone or media sample")
    if any(type(v) is not int or v < 0 for v in r["totals"].values()) or len(r["recent"]) > 12:
        raise ValueError("Malformed media counters")
    return r


def read_file(path):
    with path.open("rb") as f:
        return parse(f.read(LIMIT + 1))


def media_stages(r):
    return {k: v for k, v in r["milestones"].items() if v["last_run"] == r["media_run"]}


def recent_window(r):
    rows = [s for s in r["recent"] if s["run"] == r["media_run"]]
    if not rows:
        return None, None
    last = rows[-1]
    # A final sample and the preceding periodic sample can be the same instant.
    # Use an actual multi-second window so an immediate stop isn't called a stall.
    before = next((s for s in reversed(rows[:-1]) if last["ms"] - s["ms"] >= 4000), None)
    return before, last


def finding(r):
    m, t = r["milestones"], r["totals"]
    if not r["media_run"]:
        timeout = m.get("create_timeout", {})
        deleted = m.get("stream_deleted", {})
        if timeout and timeout.get("last_ms", 0) >= deleted.get("last_ms", 0):
            if timeout.get("value") == 2:
                return (
                    "server assignment",
                    "A stream was announced, but the media assignment did not arrive before the deadline.",
                )
            return (
                "stream request",
                "Discord did not complete the stream handshake before the deadline.",
            )
        if deleted and "stop_requested" not in m:
            return (
                "gateway refusal/end",
                "Discord ended or rejected the stream before a media worker started.",
            )
        if "create_write_failed" in m:
            return (
                "stream request",
                "The creation request failed to send or timed out. Check the voice-channel join first.",
            )
        if "stream_created" in m and m.get("server_assigned", {}).get("value") != 1:
            return (
                "server assignment",
                "Discord announced a stream, but usable media connection details were not observed.",
            )
        if "stream_created" in m:
            return (
                "media handoff",
                "A stream was announced, but no sender worker started during this attempt.",
            )
        if "create_requested" in m:
            return (
                "stream request",
                "A request was issued. No stream announcement was observed yet.",
            )
        if "gateway_connect_failed" in m or "waiting_for_login" in m:
            return (
                "gateway connection",
                "No usable Discord gateway connection was observed for the stream.",
            )
        if "voice_timeout" in m or "voice_requested" in m or not r["voice_target_at_start"]:
            return (
                "server voice",
                "Confirm a peer sees the PS5 in the same ordinary server voice channel.",
            )
        if "waiting_for_game" in m:
            return "game visibility", "The stream was armed but no running game was detected."
        if "remote_handoff" in m:
            return (
                "phone-to-app handoff",
                "The phone requested Go Live but no stream creation was observed; check that the app applied the request and a game is running.",
            )
        return (
            "before media",
            "The request has not reached stream creation. Check the active game and voice-channel target.",
        )

    s = media_stages(r)
    if "media_ws_failed" in s or "media_ws_connected" not in s:
        return "media connection", "The media WebSocket did not connect."
    if "udp_discovered" not in s:
        return (
            "UDP setup",
            "Check the media handshake and UDP discovery; capture has not been established here.",
        )
    if "session_description" not in s:
        return (
            "negotiation",
            "UDP discovery succeeded but a media session description was not observed.",
        )
    if s.get("transport_key_present", {}).get("value") != 1:
        return "transport key", "A valid transport key was not observed in the session description."
    if s.get("video_codec", {}).get("value") == 2:
        return (
            "video negotiation",
            "The reported video codec was not H.264; this sender emits H.264.",
        )
    if "capture_opened" not in s:
        return (
            "capture open",
            "No successful capture open was observed. Use Game only and keep a game in the foreground.",
        )

    older, last = recent_window(r)
    if "media_ws_closed" in s and (
        not r.get("intent_ended") or "media_failed" in s or (last and last["phase"] == "failed")
    ):
        return (
            "media connection closed",
            "The media WebSocket closed; its numeric close code is in the milestones.",
        )
    if last and last["phase"] == "paused":
        return (
            "capture paused",
            "Capture was paused at the last sample. Check game focus and privacy state.",
        )

    def growth(short, total):
        return last[short] - older[short] if older else t[total]

    if not growth("raw", "video_inputs"):
        return (
            "video capture",
            "No new usable game frames in the sampled interval. An open capture or LIVE badge alone is insufficient.",
        )
    send_errors = growth("send_fail", "video_send_fail")
    seal_errors = growth("seal_fail", "video_seal_fail")
    if send_errors:
        return (
            "local UDP send",
            "One or more video datagrams were not accepted by the socket. Check the partial-frame count and last_udp_errno.",
        )
    if seal_errors:
        return (
            "transport encryption",
            "One or more transport packets could not be sealed before sending.",
        )
    if not growth("complete", "video_complete"):
        if growth("transform_empty", "video_transform_empty"):
            return (
                "media transform",
                "Video arrived from capture, but the DAVE/media transform returned no output for one or more frames. Check negotiated and active versions.",
            )
        return (
            "frame delivery",
            "No complete video access unit reached the local socket during the sampled interval.",
        )
    if not t["video_idr_complete"]:
        return (
            "first keyframe",
            "Frames were submitted, but no complete frame containing an Annex-B IDR was observed.",
        )
    if last and s["session_description"]["value"] > 0 and last["dave_active"] == 0:
        return (
            "DAVE transition not confirmed",
            "The session requested DAVE but the last sampled active version was zero. Check a later sample and receiver decryption before blaming capture.",
        )
    if not t["video_sps_complete"] or not t["video_pps_complete"]:
        return (
            "decoder configuration",
            "A complete IDR was submitted, but not both SPS and PPS in completed input units. Check decoder startup at the viewer.",
        )
    return (
        "sender submitted video",
        "Complete frames including an IDR reached the local socket. Only the receiver can confirm packet arrival, decryption and decoded motion.",
    )


def checks(r):
    m, s, t = r["milestones"], media_stages(r), r["totals"]
    return [
        ("stream announced", "stream_created" in m),
        ("media server assigned", m.get("server_assigned", {}).get("value") == 1),
        ("UDP discovered", "udp_discovered" in s),
        ("capture opened", "capture_opened" in s),
        ("video input observed", t["video_inputs"] > 0),
        ("complete RTP frame submitted", t["video_complete"] > 0),
        ("complete IDR submitted", t["video_idr_complete"] > 0),
        (
            "SPS and PPS in submitted units",
            t["video_sps_complete"] > 0 and t["video_pps_complete"] > 0,
        ),
    ]


def describe(r, firmware=None, scene="unknown", viewer="unobserved", baseline=None):
    label, message = finding(r)
    t, m = r["totals"], r["milestones"]
    older, last = recent_window(r)
    options = r.get("media_options") or r["requested"]
    lines = [
        f"PSCord Go Live | build {r['build']} | attempt {r['attempt']} | elapsed {r['elapsed_ms'] / 1000:.1f}s",
        f"Tester observations: firmware={firmware or 'not supplied'}, scene={scene}, viewer={viewer}",
        f"Requested: {options['source']}, {options['width']}x{options['height']} @ {options['fps']} fps",
        f"Boundary: {label}. {message}",
        f"Video: {t['video_inputs']} input, {t['idr_frames']} with IDR; {t['video_complete']} complete locally sent, {t['video_idr_complete']} with IDR, {t['video_partial']} partial.",
        f"Decoder startup: {t['video_sps_complete']} completed inputs with SPS, {t['video_pps_complete']} with PPS; {t['keyframe_requests']} capture keyframe requests.",
        f"Transport: {t['video_packets_sent']} video datagrams, {t['video_transform_empty']} empty transforms, {t['video_seal_fail']} seal failures, {t['video_send_fail']} send failures (last errno {t['last_udp_errno']}).",
        f"Audio: {t['audio_inputs']} Opus inputs, {t['audio_packets_sent']} datagrams locally sent.",
    ]
    if last:
        ver = media_stages(r).get("session_description", {}).get("value", "unknown")
        lines.append(
            f"Last sample: phase={last['phase']}, DAVE negotiated={ver}, active={last['dave_active']}, viewers reported={last['viewers']} (-1 = unknown)."
        )
    if older:
        lines.append(
            f"Last {(last['ms'] - older['ms']) / 1000:.1f}s: {last['raw'] - older['raw']} new inputs, {last['complete'] - older['complete']} complete frames, {last['sent_idr'] - older['sent_idr']} complete IDRs."
        )
    if "viewer_count" in m and last and "media_start" in m:
        join_ms = m["viewer_count"]["last_ms"]
        prior = [s for s in r["recent"] if s["run"] == r["media_run"] and s["ms"] >= join_ms]
        if last["viewers"] > 0 and len(prior) > 1:
            first = prior[0]
            if last["sent_idr"] > first["sent_idr"]:
                lines.append(
                    "A new complete IDR was submitted after a positive viewer count was reported; playback still needs peer confirmation."
                )
            elif (
                viewer == "loading"
                and last["ms"] - first["ms"] >= 4000
                and last["complete"] > first["complete"]
            ):
                lines.append(
                    "Frames advanced with a viewer present but no fresh complete IDR appeared between these samples. Compare the keyframe requests with encoder output."
                )
    if firmware and firmware.startswith("13.60") and options["source"] == "whole_screen":
        lines.append(
            "On 13.60 this build falls back to the game image for Whole screen. Retest in a moving game; the source field is the request, not proof of Home capture."
        )
    if baseline is not None:
        prior_options = baseline.get("media_options") or baseline["requested"]
        if (
            r["build"] == "unknown"
            or baseline["build"] != r["build"]
            or r["requested"] != baseline["requested"]
            or options != prior_options
        ):
            lines.append(
                "Comparison withheld: build revision or capture settings differ or are unknown. These runs do not isolate firmware."
            )
        else:
            missing = [
                name
                for (name, ok), (_, here) in zip(checks(baseline), checks(r))
                if ok and not here
            ]
            lines.append(
                "First sender checkpoint present in baseline but missing here: "
                + (missing[0] if missing else "none")
                + ". Compare the same game, scene and observation interval."
            )
    return "\n".join(lines)


def fetch_reports(host, port, user):
    reports = {}
    with FTP(timeout=12) as ftp:
        ftp.connect(str(ip_address(host)), port)
        if user:
            ftp.login(user, getpass("FTP password: "))
        else:
            ftp.login()
        ftp.cwd(FOLDER)
        for name in (LATEST, PREVIOUS):
            content = bytearray()

            def accept(block, target=content):
                if len(target) + len(block) > LIMIT:
                    raise ValueError("Diagnostic report exceeds the size limit")
                target.extend(block)

            try:
                ftp.retrbinary("RETR " + name, accept)
            except error_perm as exc:
                if name == PREVIOUS and str(exc).startswith("550"):
                    continue
                raise
            parse(content)
            reports[name] = content
    return reports


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("report", nargs="?", type=Path)
    p.add_argument(
        "--ftp",
        metavar="PS5_IP",
        help="collect the latest two diagnostic JSON files via the existing FTP service",
    )
    p.add_argument("--port", type=int, default=2121)
    p.add_argument("--user")
    p.add_argument("--out", type=Path, default=Path.home() / "pscord-logs")
    p.add_argument("--firmware", help="tester-reported version, e.g. 13.60")
    p.add_argument("--scene", choices=("game", "home", "unknown"), default="unknown")
    p.add_argument("--viewer", choices=("loading", "moving", "unobserved"), default="unobserved")
    p.add_argument("--compare", type=Path, metavar="KNOWN_GOOD_JSON")
    a = p.parse_args()
    if bool(a.report) == bool(a.ftp):
        p.error("supply a report file or --ftp PS5_IP")
    if a.firmware and not re.fullmatch(r"\d{1,3}(?:\.\d{1,3}){1,3}", a.firmware):
        p.error("use the numeric firmware version shown by the console")
    if not 1 <= a.port <= 65535:
        p.error("invalid FTP port")
    try:
        reports = fetch_reports(a.ftp, a.port, a.user) if a.ftp else None
        r = parse(reports[LATEST]) if reports else read_file(a.report)
        text = describe(
            r, a.firmware, a.scene, a.viewer, read_file(a.compare) if a.compare else None
        )
        if reports:
            os.umask(0o077)
            a.out.mkdir(parents=True, exist_ok=True)
            dest = Path(mkdtemp(prefix=datetime.now().strftime("%Y%m%d-%H%M%S-"), dir=a.out))
            for name, content in reports.items():
                (dest / name).write_bytes(content)
            (dest / "summary.txt").write_text(text + "\n", encoding="utf-8")
            print("Saved:", dest)
        print(text)
    except READ_ERRORS as exc:
        p.exit(
            1,
            f"Could not read Go Live diagnostics: {exc}\nCheck the diagnostic build, press Go Live in server voice, and verify the report timestamp.\n",
        )


if __name__ == "__main__":
    main()
