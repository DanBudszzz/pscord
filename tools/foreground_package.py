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
    "voice/engine.cpp",
    "voice/mic.cpp",
    "platform/ps5/audio_out.cpp",
    "platform/ps5/display_egl.cpp",
    "platform/ps5/pad.cpp",
    "platform/ps5/system.cpp",
    "dc/client.cpp",
    "dc/markdown.cpp",
    "dc/media.cpp",
    "dc/media_decode.cpp",
    "dc/net/dns.cpp",
    "dc/net/http.cpp",
    "dc/net/tls.cpp",
    "dc/net/utc_clock.cpp",
    "dc/net/websocket.cpp",
    "dc/util/base64.cpp",
)
SCE_ASSETS = ("icon0.png", "pic0.dds", "pic1.dds", "snd0.at9")
ROOT_BINARIES = {"eboot.bin", "sce_module/libc.prx"}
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
    return data


def stage(folder, root=ROOT):
    profile(root)
    for name, source in asset_inputs(root).items():
        target = folder / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
    shutil.copyfile(root / "release/foreground.json", folder / "edition.json")


def verify_link(image, inventory):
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
    forbidden = re.compile(
        r"^(?:ptrace|ktrace|kernel_(?:copyin|copyout|read|write|set_ucred)\w*|sceKernelDebug\w*)$"
    )
    imports = {line.split()[-1].split("@")[0] for line in symbols.splitlines() if line.split()}
    rejected = sorted(name for name in imports if forbidden.fullmatch(name))
    require(not rejected, "Unexpected imports in foreground executable: " + ", ".join(rejected))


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
    subs.add_parser("verify").add_argument("zip", type=Path)
    a = parser.parse_args()
    try:
        if a.action == "sources":
            profile(ROOT)
            print("\n".join(sources()))
        elif a.action == "stage":
            stage(a.folder)
        elif a.action == "check-link":
            verify_link(a.image, a.inventory)
        else:
            s = verify(a.zip)
            print(
                f"Verified {s['titleId']} {s['contentVersion']} foreground package and runtime checksum"
            )
    except (ValueError, OSError, zipfile.BadZipFile, KeyError) as e:
        parser.exit(1, f"Foreground packaging: {e}\n")


if __name__ == "__main__":
    main()
