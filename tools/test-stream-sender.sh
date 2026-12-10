#!/usr/bin/env bash
# PSCord - Confirm the report identifies distinct viewer-spinner fixtures.
# Copyright (C) 2026 Desstann
# SPDX-License-Identifier: MIT
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/pscord-sender-XXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
cd "$root"
"${HOST_CXX:-clang++}" -std=c++20 -O1 -pthread -Wall -Wextra -Wpedantic -Werror -Isrc \
    '-DPSCORD_DIAG_DIR="reports"' tests/stream_sender.cpp src/stream/{stream_session,stream_diagnostics,rtp_packetizer,srtp_frame}.cpp \
    -lsodium -o "$tmp/sender"
cd "$tmp"
for scenario in healthy late-keyframe resume no-input no-transform ws-close dave-recovery invalid-key missing-dave focus-hold privacy-reopen; do
    "$tmp/sender" "$scenario"
    python3 - "$root" "$scenario" <<'PY'
import json, sys
from pathlib import Path
sys.path.insert(0, str(Path(sys.argv[1])/'tools'))
from stream_report import read_file, finding
name=sys.argv[2]; path=Path('reports/go-live-latest.json'); r=read_file(path)
expected={
    'healthy':'sender submitted video','late-keyframe':'sender submitted video',
    'resume':'sender submitted video','no-input':'video capture','no-transform':'media transform',
    'ws-close':'media connection closed','dave-recovery':'sender submitted video',
    'focus-hold':'sender submitted video','privacy-reopen':'sender submitted video',
    'invalid-key':'transport key','missing-dave':'negotiation',
}
assert finding(r)[0]==expected[name], (name, finding(r))
assert r['totals']['video_complete']=={
    'healthy':8,'late-keyframe':3,'resume':2,'ws-close':8,'dave-recovery':8,
    'focus-hold':2,'privacy-reopen':2,
}.get(name,0)
if name == 'no-input':
    assert r['totals']['rtcp_refresh_batches'] == 1, r['totals']
if name == 'dave-recovery':
    assert 'dave_transition_invalid' in r['milestones']
if name in ('focus-hold','privacy-reopen'):
    assert r['totals']['audio_packets_sent'] >= 6, r['totals']
if name == 'privacy-reopen':
    assert 'capture_ended' in r['milestones']
assert r['viewer_playback']=='unverified'
for private in ('TEST-TOKEN','TEST-SESSION','media.invalid','127.0.0.1','do-not-export'):
    assert private not in path.read_text()
print('Report:', finding(r)[0])
PY
done
