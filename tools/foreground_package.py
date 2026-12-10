#!/usr/bin/env python3
"""PSCord - Select native foreground inputs and verify the exact release ZIP.
Copyright (C) 2026 Desstann
SPDX-License-Identifier: MIT
"""

import argparse
import hashlib
import json
import re
import shutil
import stat
import subprocess
import zipfile
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
SOURCE_DIRS = (
    "app",
    "audio",
    "concepts",
    "core",
    "demo",
    "gfx",
    "i18n",
    "runtime",
    "ui",
    "third_party/qrcodegen",
    "third_party/stb",
    "third_party/yyjson",
)
SPECIFIC = (
    "main.cpp",
    "foreground/services.cpp",
    "foreground/release_check.cpp",
    "foreground/voice_remote.cpp",
    "foreground/remote_control.cpp",
    "voice/engine.cpp",
    "voice/mic.cpp",
    "platform/ps5/audio_out.cpp",
    "platform/ps5/display_egl.cpp",
    "platform/ps5/pad.cpp",
    "platform/ps5/system.cpp",
    "dc/client.cpp",
    "dc/foreground_activity.cpp",
    "dc/markdown.cpp",
    "dc/media.cpp",
    "dc/media_decode.cpp",
    "dc/net/dns.cpp",
    "dc/net/http.cpp",
    "dc/net/tls.cpp",
    "dc/net/utc_clock.cpp",
    "dc/net/websocket.cpp",
    "dc/util/base64.cpp",
    "stream/rtp_video_receiver.cpp",
    "stream/video_receiver.cpp",
    "stream/stream_diagnostics.cpp",
    "stream/stream_dave.cpp",
    "stream/watch_session.cpp",
    "stream/watch_transport.cpp",
)
SCE_ASSETS = ("icon0.png", "pic0.dds", "pic1.dds", "snd0.at9")
ROOT_BINARIES = {"eboot.bin", "sce_module/libc.prx"}
# These are the integrations wired in this source profile. An edited JSON file alone
# cannot turn a foreground-only ZIP into the two-component gameplay edition.
FOREGROUND_FEATURES = {
    "chat",
    "server-voice",
    "one-to-one-voice",
    "app-activity",
    "release-checks",
    "paired-voice-controls",
    "stream-viewing",
}
EXECUTABLE_HEADERS = (b"\x7fELF", bytes.fromhex("4f153d1d"), bytes.fromhex("5415f5ee"))
LEGACY_MARKERS = (
    b"/data/pldmgr/",
    b"/payload/bg-voice.elf",
    b"party-audio-pump.elf",
    b"/data/ps5discord/presence-token.txt",
    b"/data/ps5discord/autostart.on",
)


def require(ok, message):
    if not ok:
        raise ValueError(message)


def sources(root=ROOT):
    src = root / "src"
    files = {src / f for f in SPECIFIC}
    for d in SOURCE_DIRS:
        files.update(p for p in (src / d).rglob("*") if p.suffix in {".c", ".cc", ".cpp"})
    for p in files:
        require(
            p.is_file() and not p.is_symlink() and p.resolve().is_relative_to(src.resolve()),
            f"Missing or external foreground source: {p}",
        )
    return sorted(p.relative_to(root).as_posix() for p in files)


def asset_inputs(root):
    assets = root / "assets"
    files = {assets / "cacert.pem"}
    files.update(p for p in (assets / "fonts").glob("*") if p.suffix in {".huifont", ".txt"})
    files.update(p for p in (assets / "audio").rglob("*") if p.suffix in {".ogg", ".wav"})
    for p in files:
        require(
            p.is_file() and not p.is_symlink() and p.resolve().is_relative_to(assets.resolve()),
            f"Missing or external asset: {p}",
        )
        with p.open("rb") as f:
            require(f.read(4) not in EXECUTABLE_HEADERS, f"Native module in media assets: {p.name}")
    return {p.relative_to(root).as_posix(): p for p in files}


def profile(root):
    meta = json.loads((root / "sce_sys/param.json").read_text())
    data = json.loads((root / "release/foreground.json").read_text())
    require(
        data["edition"] == "foreground" and data["channel"] == "prerelease",
        "Invalid release profile",
    )
    require(
        data["titleId"] == meta["titleId"] == "PPSA99190"
        and data["contentVersion"] == meta["contentVersion"],
        "Profile/version mismatch",
    )
    require(
        isinstance(data.get("releaseTag"), str)
        and re.fullmatch(
            re.escape(meta["contentVersion"]) + r"-foreground\.[1-9][0-9]{0,8}",
            data["releaseTag"],
        ),
        "Invalid foreground update tag",
    )
    features = data.get("features")
    require(
        isinstance(features, list)
        and all(isinstance(f, str) for f in features)
        and len(features) == len(FOREGROUND_FEATURES)
        and set(features) == FOREGROUND_FEATURES,
        "Manifest capabilities do not match the compiled foreground edition",
    )
    return data


def stage(folder, root=ROOT):
    profile(root)
    for name, source in asset_inputs(root).items():
        target = folder / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
    shutil.copyfile(root / "release/foreground.json", folder / "edition.json")


# ps5-opengl 1.0.2 / SDK 0.42, taken from the verified graphics and SDK archives.
# The renderer's screen object has two capped writes to the system text console.
# This optional log sink has no process or memory-access operation.
TEXT_SINK = "sceKernelDebugOutText"
GRAPHICS_ARCHIVE_SHA256 = "7fd5d7a1beb7bf5af42e6a6936b88b1266cba3f224d3a60c3a6a09285e339ae1"
SYSTEM_STUB_SHA256 = "c6579f2614d8b8f905a673f810a1b562f1432b07397d61c11e876b5648428753"


def cross_references(linkmap, symbol):
    """Read LLD's references for one exact symbol, not the address map."""
    in_table = False
    selected = False
    entries = []
    with linkmap.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if not in_table:
                in_table = line.strip() == "Cross Reference Table"
                continue
            if not line.strip():
                continue
            if line[0].isspace():
                if selected:
                    entries.append(line.strip())
                continue
            if selected:
                break
            fields = line.split(None, 1)
            selected = len(fields) == 2 and fields[0].split("@", 1)[0] == symbol
            if selected:
                entries.append(fields[1].strip())
    return entries


def pinned_renderer_text(entries, root):
    renderer = (root / ".deps/ps5-opengl/current/lib/libps5_opengl_core33.a").resolve()
    provider = (root / ".deps/native/ps5-payload-sdk/target/lib/libkernel.so").resolve()
    member = "(ps5_screen.o)"
    seen_renderer = False
    for index, entry in enumerate(entries):
        if entry.endswith(member) and (root / entry[: -len(member)]).resolve() == renderer:
            seen_renderer = True
        elif index != 0 or (root / entry).resolve() != provider:
            return False
    return (
        seen_renderer
        and renderer.is_file()
        and provider.is_file()
        and hashlib.sha256(renderer.read_bytes()).hexdigest() == GRAPHICS_ARCHIVE_SHA256
        and hashlib.sha256(provider.read_bytes()).hexdigest() == SYSTEM_STUB_SHA256
    )


def verify_imports(symbols, linkmap, root=ROOT):
    forbidden = re.compile(
        r"^(?:ptrace|ktrace|kernel_(?:copyin|copyout|read|write|set_ucred)\w*|sceKernelDebug\w*)$"
    )
    restricted = {}
    for line in symbols.splitlines():
        fields = line.split()
        if len(fields) >= 2:
            name = fields[-1].split("@")[0]
            if forbidden.fullmatch(name):
                restricted.setdefault(name, set()).add(fields[-2])
    if TEXT_SINK in restricted:
        refs = cross_references(linkmap, TEXT_SINK)
        origins = ", ".join(Path(s).name for s in refs) or "no linker cross-reference"
        require(
            restricted[TEXT_SINK] == {"w"}, "Non-optional text sink in foreground link: " + origins
        )
        require(
            pinned_renderer_text(refs, root), "Unverified foreground text-logger origin: " + origins
        )
        del restricted[TEXT_SINK]
    require(
        not restricted,
        "Unexpected imports in foreground executable: "
        + ", ".join(
            f"{name} ({'/'.join(sorted(kinds))})" for name, kinds in sorted(restricted.items())
        ),
    )


def verify_link(image, inventory, linkmap):
    require(
        inventory.read_text().splitlines() == sources(),
        "Linked source inventory is not the foreground profile",
    )
    raw = image.read_bytes()
    require(
        raw.startswith(b"\x7fELF") and not any(x in raw for x in LEGACY_MARKERS),
        "Unexpected service path in native link",
    )
    nm = shutil.which("llvm-nm-18") or shutil.which("llvm-nm") or shutil.which("nm")
    require(nm is not None, "An object symbol reader is required for the foreground link check")
    symbols = subprocess.check_output([nm, "-u", str(image)], text=True)
    verify_imports(symbols, linkmap)


def verify(path, root=ROOT):
    spec = profile(root)
    prefix = spec["titleId"] + "/"
    inputs = asset_inputs(root)
    inputs.update(
        {
            "sce_sys/" + s: root / "sce_sys" / s
            for s in SCE_ASSETS
            if (root / "sce_sys" / s).is_file()
        }
    )
    inputs.update(
        {
            "sce_sys/param.json": root / "sce_sys/param.json",
            "edition.json": root / "release/foreground.json",
        }
    )
    expected = set(inputs) | ROOT_BINARIES
    indices = {
        str(PurePosixPath(n).parent / "index.txt") for n in inputs if n.startswith("assets/audio/")
    }
    indices.add("assets/audio/music/index.txt")
    allowed = expected | indices | {"build-label.txt"}
    directories = {str(parent) for n in allowed for parent in PurePosixPath(n).parents}
    seen = set()
    with zipfile.ZipFile(path) as z:
        require(sum(x.file_size for x in z.infolist()) <= 192 * 1024 * 1024, "Oversized app folder")
        for item in z.infolist():
            require(
                item.filename.startswith(prefix) and "\\" not in item.filename,
                "Unexpected ZIP root",
            )
            name = item.filename[len(prefix) :].rstrip("/")
            require(name not in seen, f"Duplicate ZIP member: {name}")
            seen.add(name)
            require(
                stat.S_IFMT(item.external_attr >> 16) in (0, stat.S_IFREG, stat.S_IFDIR),
                "Non-regular ZIP member",
            )
            if item.is_dir():
                require(not name or name in directories, f"Unexpected directory: {name}")
                continue
            require(name in allowed, f"Unexpected foreground package member: {name}")
            data = z.read(item)
            if name in inputs:
                require(data == inputs[name].read_bytes(), f"Changed input: {name}")
            if name == "eboot.bin":
                require(
                    len(data) > 4096 and data[:4] == bytes.fromhex("4f153d1d"),
                    "Invalid native app container",
                )
                require(
                    not any(s in data for s in LEGACY_MARKERS),
                    "Background component reference in the foreground executable",
                )
            elif name == "sce_module/libc.prx":
                digest = (root / "runtime/libc.prx.sha256").read_text().split()[0]
                require(hashlib.sha256(data).hexdigest() == digest, "Runtime digest mismatch")
            elif name in indices or name == "build-label.txt":
                require(len(data) < 64 * 1024 and b"\0" not in data, "Invalid text member")
                data.decode("utf-8")
        require(expected <= seen, f"Missing app files: {sorted(expected - seen)}")
    return spec


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    subs = parser.add_subparsers(dest="action", required=True)
    subs.add_parser("sources")
    subs.add_parser("stage").add_argument("folder", type=Path)
    check = subs.add_parser("check-link")
    check.add_argument("image", type=Path)
    check.add_argument("inventory", type=Path)
    check.add_argument("linkmap", type=Path)
    subs.add_parser("verify").add_argument("zip", type=Path)
    a = parser.parse_args()
    try:
        if a.action == "sources":
            profile(ROOT)
            print("\n".join(sources()))
        elif a.action == "stage":
            stage(a.folder)
        elif a.action == "check-link":
            verify_link(a.image, a.inventory, a.linkmap)
        else:
            s = verify(a.zip)
            print(
                f"Verified {s['titleId']} {s['contentVersion']} foreground package and runtime checksum"
            )
    except (ValueError, OSError, zipfile.BadZipFile, KeyError) as e:
        parser.exit(1, f"Foreground packaging: {e}\n")


if __name__ == "__main__":
    main()
