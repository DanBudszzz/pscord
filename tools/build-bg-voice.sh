#!/usr/bin/env bash
# ps5-discord - Build the background voice daemon (payload ELF).
# Copyright (C) 2026 Desstann
# SPDX-License-Identifier: MIT
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-"$root/build/bg-voice.elf"}
sdk=${PS5_PAYLOAD_SDK:-"$root/.deps/native/ps5-payload-sdk"}
pacbrew=$(echo "$root"/.deps/pacbrew/*/sysroot/user/homebrew)
cxx="$sdk/bin/prospero-clang++"
cc="$sdk/bin/prospero-clang"
dave="$root/.deps/dave"

[[ -x $cxx && -f $dave/libdave.a && -d $pacbrew/include ]] || {
    echo "bg-voice: SDK, libdave or PacBrew is missing (run make deps && make dave)" >&2
    exit 1
}

build="$root/build/bg-voice"
rm -rf "$build"
mkdir -p "$build" "$(dirname "$out")"
bash "$root/tools/build-gamebase-cave.sh" "$root/build/gamebase"

stub_cc=${PS5_CLANG:-$(command -v clang-18 || command -v clang || true)}
[[ -n $stub_cc ]] || {
    echo "bg-voice: clang-18 or clang is required for import stubs" >&2
    exit 1
}
"$stub_cc" --target=x86_64-pc-freebsd -fPIC -shared -nostdlib -fuse-ld=lld \
    -Wl,-soname,libSceAudioIn.sprx -o "$build/libSceAudioIn.so" \
    "$root/tools/stubs/libSceAudioIn.c"

flags=(-std=c++20 -O2 -Wall -Wextra -fexceptions -frtti
    -I"$root/src" -I"$root/build/gamebase" -I"$dave/include"
    -I"$pacbrew/include" -I"$pacbrew/include/opus")

sources=(
    "$root/payload/bg-voice.cpp"
    "$root/src/core/save_file.cpp"
    "$root/src/health/capabilities.cpp"
    "$root/src/health/crypto_verify.cpp"
    "$root/src/health/firmware_profile.cpp"
    "$root/src/health/sig_scan.c"
    "$root/src/update/bundle_installer.cpp"
    "$root/src/voice/autostart.cpp"
    "$root/src/voice/engine.cpp"
    "$root/src/voice/mic.cpp"
    "$root/src/audio/mixer.cpp"
    "$root/src/platform/ps5/audio_out.cpp"
    "$root/src/platform/ps5/system.cpp"
    "$root/src/dc/net/dns.cpp"
    "$root/src/dc/net/http.cpp"
    "$root/src/dc/net/tls.cpp"
    "$root/src/dc/net/utc_clock.cpp"
    "$root/src/dc/net/websocket.cpp"
    "$root/src/dc/presence.cpp"
    "$root/src/dc/presence_gateway.cpp"
    "$root/src/dc/util/base64.cpp"
    "$root/src/i18n/i18n.cpp"
    "$root/src/stream/stream_avcap.c"
    "$root/src/stream/stream_log.c"
    "$root/src/stream/rtp_packetizer.cpp"
    "$root/src/stream/srtp_frame.cpp"
    "$root/src/stream/stream_dave.cpp"
    "$root/src/stream/stream_session.cpp"
    "$root/src/gamebase/gamebase.cpp"
    "$root/src/gamebase/gamebase_api.cpp"
    "$root/src/gamebase/gamebase_install.c"
    "$root/src/gamebase/hbc_patch.c"
    "$root/src/gamebase/hermes_ui.c"
    "$root/src/gamebase/kmem_lock.c"
    "$root/src/third_party/yyjson/yyjson.c"
)

objects=()
for source in "${sources[@]}"; do
    object="$build/$(basename "$source").o"
    if [[ $source == *.c ]]; then
        # Vendored C (yyjson, the capture/log modules) is compiled as published.
        "$cc" -std=c11 -O2 -w -I"$root/src" -I"$root/build/gamebase" \
            -I"$pacbrew/include" -I"$pacbrew/include/opus" \
            -c "$source" -o "$object"
    else
        "$cxx" "${flags[@]}" -c "$source" -o "$object"
    fi
    objects+=("$object")
done

# Every SDK kernel read/write entry point goes through kmem_lock.c.
kernel_wraps=()
for symbol in mdbg_copyout kernel_proc_copyin kernel_get_vmem_protection \
              kernel_set_vmem_protection kernel_mprotect kernel_dynlib_handle \
              kernel_dynlib_resolve kernel_dynlib_mapbase_addr kernel_get_fw_version \
              kernel_get_ucred_authid kernel_set_ucred_authid kernel_get_ucred_caps \
              kernel_set_ucred_caps; do
    kernel_wraps+=("-Wl,--wrap=$symbol")
done

"$cxx" "${flags[@]}" -o "$out" "${objects[@]}" "${kernel_wraps[@]}" \
    -Wl,--start-group \
    "$dave/libdave.a" \
    "$pacbrew/lib/libssl.a" "$pacbrew/lib/libcrypto.a" \
    "$pacbrew/lib/libopus.a" "$pacbrew/lib/libsodium.a" "$pacbrew/lib/libz.a" \
    "$sdk/target/lib/libc++abi.a" "$sdk/target/lib/libunwind.a" \
    -Wl,--end-group \
    "$build/libSceAudioIn.so" \
    -lSceAudioOut -lSceUserService -lSceSystemService -lSceNet -lSceSsl \
    -lSceNotification -lkernel_sys -pthread

echo "bg-voice: $out"
