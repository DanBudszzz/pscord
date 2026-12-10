"""PSCord - Check decoded pictures after an encrypted, host-only H.264 replay.
Copyright (C) 2026 Desstann
SPDX-License-Identifier: MIT
"""

import argparse
import hashlib
import os
import random
import re
import shlex
import subprocess
import tempfile
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LIMIT = 1536 * 1024  # Sender's encoded-frame limit.


def ffmpeg_flags(option):
    query = subprocess.run(
        [os.environ.get("PKG_CONFIG", "pkg-config"), option, "libavcodec", "libswscale", "libavutil"],
        capture_output=True,
        text=True,
    )
    if query.returncode != 0:
        raise ValueError(
            "Install host libavcodec, libswscale and libavutil development files, or set PKG_CONFIG_PATH."
        )
    return shlex.split(query.stdout)


def compile_receiver(tmp):
    dave = ROOT / ".deps/src/libdave/cpp"
    mls = ROOT / ".deps/src/mlspp"
    if (
        not (dave / "test/external_sender.cpp").is_file()
        or not (mls / "src/state.cpp").is_file()
    ):
        raise ValueError("Build the foreground app's pinned DAVE dependencies first.")
    # Link the production sender and the pinned libdave/MLS sources. The gateway
    # is upstream's local test signer, not a Discord connection or a capture hook.
    (tmp / "namespace.h").write_text("#pragma once\n#define MLS_NAMESPACE mlspp\n")
    parts = [mls / "lib" / name for name in ("bytes", "hpke", "tls_syntax")]
    core = "codec_utils cryptor cryptor_manager decryptor encryptor frame_processors openssl_cryptor utils/leb128 version"
    group = "mls/session mls/parameters mls/persisted_key_pair_null mls/user_credential mls/util mls_key_ratchet"
    sources = [
        ROOT / "tests/stream_replay.cpp",
        ROOT / "tests/watch_wire.cpp",
        ROOT / "src/stream/stream_dave.cpp",
        ROOT / "src/stream/rtp_packetizer.cpp",
        ROOT / "src/stream/rtp_video_receiver.cpp",
        ROOT / "src/stream/srtp_frame.cpp",
        ROOT / "src/stream/video_receiver.cpp",
        ROOT / "src/stream/watch_transport.cpp",
        ROOT / "src/stream/stream_diagnostics.cpp",
        ROOT / "tools/dave-overlay/logger.cpp",
        *sorted((mls / "src").glob("*.cpp")),
        *(source for part in parts for source in sorted((part / "src").glob("*.cpp"))),
        *(dave / f"src/{name}.cpp" for name in (core + " " + group).split()),
        dave / "test/external_sender.cpp",
        dave / "test/static_key_ratchet.cpp",
    ]
    compiler = os.environ.get("HOST_CXX", "clang++")
    flags = [
        "-std=c++20",
        "-O1",
        "-pthread",
        "-DWITH_OPENSSL3",
        "-DDISABLE_GREASE",
        *ffmpeg_flags("--cflags"),
        *(
            f"-I{path}"
            for path in (
                ROOT / "src",
                ROOT / "tools/dave-overlay",
                dave / "includes",
                mls / "include",
                mls / "third_party",
                *(part / "include" for part in parts),
                dave / "src",
                dave / "test",
                tmp,
                ROOT / ".deps/dave/include",  # nlohmann/json from the pinned app dependencies.
            )
        ),
    ]

    def compile_object(entry):
        index, source = entry
        obj = tmp / f"{index}.o"
        subprocess.run([compiler, *flags, "-c", source, "-o", obj], check=True)
        return obj

    jobs = min(4, os.cpu_count() or 1)
    with ThreadPoolExecutor(max_workers=jobs) as workers:
        objects = list(workers.map(compile_object, enumerate(sources)))
    binary = tmp / "replay"
    subprocess.run(
        [
            compiler,
            "-pthread",
            *objects,
            "-lsodium",
            "-lcrypto",
            *ffmpeg_flags("--libs"),
            "-lm",
            "-o",
            binary,
        ],
        check=True,
    )
    return binary


def codec(*args):
    subprocess.run(
        [
            os.environ.get("FFMPEG", "ffmpeg"),
            "-nostdin",
            "-v",
            "error",
            "-xerror",
            "-y",
            *args,
        ],
        check=True,
        timeout=45,
    )


def samples(tmp, archive):
    paths = [tmp / f"frame_{i}.h264" for i in (1, 2)]
    if archive is None:
        for i, path in enumerate(paths):
            yuv = tmp / "source.yuv"
            yuv.write_bytes(
                random.Random(857 + i).randbytes(192 * 128)
                + bytes([128]) * (192 * 128 // 2)
            )
            codec(
                "-f",
                "rawvideo",
                "-pixel_format",
                "yuv420p",
                "-video_size",
                "192x128",
                "-i",
                yuv,
                "-frames:v",
                "1",
                "-c:v",
                "libx264",
                "-threads",
                "1",
                "-x264-params",
                "slices=4:repeat-headers=1",
                "-f",
                "h264",
                path,
            )
    else:
        if archive.stat().st_size > 64 * 1024 * 1024:
            raise ValueError("Oversized diagnostic archive")
        with zipfile.ZipFile(archive) as z:
            for path in paths:
                found = [
                    entry
                    for entry in z.infolist()
                    if Path(entry.filename).name == path.name
                ]
                if len(found) != 1 or not 0 < found[0].file_size <= LIMIT:
                    raise ValueError(f"Expected one bounded {path.name}")
                path.write_bytes(z.read(found[0]))
    return paths


def picture(path):
    dest = path.with_suffix(".framehash")
    codec(
        "-threads",
        "1",
        "-max_pixels",
        "8847360",
        "-f",
        "h264",
        "-i",
        path,
        "-frames:v",
        "2",
        "-c:v",
        "rawvideo",
        "-threads",
        "1",
        "-pix_fmt",
        "yuv420p",
        "-f",
        "framehash",
        "-hash",
        "sha256",
        dest,
    )
    text = dest.read_text()
    dimensions = re.search(r"^#dimensions\s+0:\s*(\d+x\d+)$", text, re.MULTILINE)
    frames = [
        line.rsplit(",", 1)[-1].strip()
        for line in text.splitlines()
        if line and not line.startswith("#")
    ]
    if (
        not dimensions
        or len(frames) != 1
        or not re.fullmatch("[0-9a-f]{64}", frames[0])
    ):
        raise ValueError(
            "Expected exactly one independently decodable picture per sample"
        )
    return dimensions[1], frames[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--archive",
        type=Path,
        help="local ZIP containing frame_1.h264 and frame_2.h264 (default: synthetic pictures)",
    )
    args = parser.parse_args()
    try:
        with tempfile.TemporaryDirectory(prefix="pscord-replay-") as work:
            tmp = Path(work)
            a, b = samples(tmp, args.archive)
            received = [tmp / f"received_{i}.h264" for i in (1, 2)]
            reference = [picture(p) for p in (a, b)]
            subprocess.run(
                [compile_receiver(tmp), a, received[0], b, received[1]],
                check=True,
                timeout=30,
            )
            for i, (before, path) in enumerate(zip(reference, received), 1):
                if picture(path) != before:
                    raise ValueError(f"Decoded picture {i} changed in transit")
                decoded = Path(str(path) + ".yuv")
                shape = Path(str(path) + ".size").read_text().strip()
                if (shape, hashlib.sha256(decoded.read_bytes()).hexdigest()) != before:
                    raise ValueError(f"PSCord's H.264 decoder picture {i} differs from FFmpeg")
                print(
                    f"sample {i}: {before[0]}, PSCord decoded YUV420P SHA-256 {before[1]} (matches input)"
                )
            distinct = len(set(reference))
            if not args.archive and distinct != 2:
                raise ValueError(
                    "Synthetic fixture did not contain two distinct pictures"
                )
            print(
                f"Host replay passed: 2 pictures decoded, {distinct} distinct. Live Discord playback untested."
            )
    except (OSError, ValueError, zipfile.BadZipFile, subprocess.SubprocessError) as exc:
        parser.exit(1, f"Stream replay: {exc}\n")


if __name__ == "__main__":
    main()
