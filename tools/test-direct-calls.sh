#!/usr/bin/env bash
# PSCord - Exercise private calls with offline Discord and audio transports.
# Copyright (C) 2026 Desstann
# SPDX-License-Identifier: MIT
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"
out=${HOST_DM_BUILD:-build/tests/direct-calls}
gtest=${GTEST_SOURCE:-$(bash tools/setup-test-dependencies.sh)/googletest}
mkdir -p "$out"
"${HOST_CC:-clang}" -std=c11 -O1 -ffunction-sections -fdata-sections -c src/third_party/yyjson/yyjson.c -o "$out/yyjson.o"
"${HOST_CXX:-clang++}" -std=c++20 -DPSCORD_FOREGROUND_ONLY=1 -O1 -pthread -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -Isrc -isystem "$gtest/include" -I"$gtest" "$gtest/src/gtest-all.cc" "$gtest/src/gtest_main.cc" \
    tests/direct_calls.cpp src/dc/client.cpp src/dc/foreground_activity.cpp src/dc/markdown.cpp src/dc/util/base64.cpp src/i18n/i18n.cpp src/stream/watch_session.cpp "$out/yyjson.o" \
    -o "$out/tests"
"$out/tests" "$@"
