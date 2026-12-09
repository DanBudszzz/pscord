#!/usr/bin/env bash
# PSCord - Exercise the foreground remote over real, host-only loopback TLS.
# Copyright (C) 2026 Desstann
# SPDX-License-Identifier: MIT
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root"
build=$(mktemp -d "${TMPDIR:-/tmp}/foreground_remote.XXXXXXXX")
trap 'rm -rf -- "$build"' EXIT
cxx=${HOST_CXX:-clang++}
flags=(-std=c++20 -O1 -g -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Werror -pthread -Isrc -DPSCORD_FOREGROUND_ONLY=1)
san=()
if [[ ${REMOTE_SANITIZE:-0} == 1 ]]; then
    san=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${HOST_CC:-clang}" -std=c11 -O1 "${san[@]}" -c src/third_party/yyjson/yyjson.c -o "$build/yyjson.o"
# Also compile the actual LAN address/deadline path, without opening any non-loopback socket.
"$cxx" "${flags[@]}" -fsyntax-only src/foreground/voice_remote.cpp
"$cxx" "${flags[@]}" "${san[@]}" -DPSCORD_FOREGROUND_REMOTE_TEST=1 tests/foreground_remote.cpp \
    src/foreground/voice_remote.cpp src/foreground/remote_control.cpp "$build/yyjson.o" \
    -lssl -lcrypto -o "$build/foreground_remote"
python3 -B tests/foreground_remote.py "$build/foreground_remote" "$@"
