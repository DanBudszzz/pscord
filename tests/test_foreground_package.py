"""PSCord - Check foreground input selection and the shipped archive contract.
Copyright (C) 2026 Desstann
SPDX-License-Identifier: MIT
"""

import hashlib
import importlib.util
import json
import os
import subprocess
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("fgpkg", ROOT / "tools/foreground_package.py")
fg = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fg)


class ForegroundPackageTests(unittest.TestCase):
    def test_only_the_pinned_renderer_may_weakly_reference_the_text_sink(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            archive = root / ".deps/ps5-opengl/current/lib/libps5_opengl_core33.a"
            provider = root / ".deps/native/ps5-payload-sdk/target/lib/libkernel.so"
            for file in (archive, provider):
                file.parent.mkdir(parents=True)
                file.write_bytes(file.name.encode())
            linkmap = root / "app.map"
            header = f"Cross Reference Table\n\nSymbol  File\n{fg.TEXT_SINK}  {provider}\n"
            record = f"    {archive}(ps5_screen.o)\n"
            weak = f"    w {fg.TEXT_SINK}\n"
            with (
                patch.object(
                    fg, "GRAPHICS_ARCHIVE_SHA256", hashlib.sha256(archive.read_bytes()).hexdigest()
                ),
                patch.object(
                    fg, "SYSTEM_STUB_SHA256", hashlib.sha256(provider.read_bytes()).hexdigest()
                ),
            ):
                linkmap.write_text(header + record + "unrelated   app.o\n")
                fg.verify_imports(weak, linkmap, root)
                for symbols in (
                    f"U {fg.TEXT_SINK}",
                    weak + " U ptrace",
                    weak + " w sceKernelDebugOther",
                ):
                    with self.subTest(symbols=symbols), self.assertRaises(ValueError):
                        fg.verify_imports(symbols, linkmap, root)
                for wrong in ("", f"    {archive}(unreviewed.o)\n", record + "    app.o\n"):
                    linkmap.write_text(header + wrong)
                    with self.subTest(refs=wrong), self.assertRaises(ValueError):
                        fg.verify_imports(weak, linkmap, root)
                linkmap.write_text(header + record)
                archive.write_bytes(b"another renderer build")
                with self.assertRaises(ValueError):
                    fg.verify_imports(weak, linkmap, root)

    def test_foreground_logger_needs_only_application_stdout(self):
        # Link the real logger with no console debug service or test double.
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "app-log"
            subprocess.run(
                [
                    os.environ.get("HOST_CXX", "clang++"),
                    "-std=c++20",
                    "-DPSCORD_FOREGROUND_ONLY=1",
                    "-ffunction-sections",
                    "-fdata-sections",
                    "-Wl,--gc-sections",
                    "-I",
                    str(ROOT / "src"),
                    str(ROOT / "src/platform/ps5/system.cpp"),
                    "-x",
                    "c++",
                    "-",
                    "-o",
                    str(exe),
                ],
                input='#include "platform/ps5/system.hpp"\nint main() { hui::sys::log("call state %d", 34); }\n',
                text=True,
                check=True,
            )
            self.assertEqual(subprocess.check_output([exe], text=True), "call state 34\n")

    def test_compilation_and_ci_select_the_foreground_application(self):
        files = set(fg.sources())
        self.assertTrue(
            {
                "src/main.cpp",
                "src/dc/client.cpp",
                "src/voice/engine.cpp",
                "src/voice/mic.cpp",
                "src/foreground/services.cpp",
                "src/foreground/release_check.cpp",
                "src/foreground/remote_control.cpp",
                "src/foreground/voice_remote.cpp",
                "src/dc/foreground_activity.cpp",
            }
            <= files
        )
        self.assertFalse(any("/gamebase/" in f for f in files))
        self.assertEqual(
            {f for f in files if f.startswith("src/stream/")},
            {
                "src/stream/rtp_video_receiver.cpp",
                "src/stream/video_receiver.cpp",
                "src/stream/stream_diagnostics.cpp",
                "src/stream/stream_dave.cpp",
                "src/stream/watch_session.cpp",
                "src/stream/watch_transport.cpp",
            },
        )
        self.assertFalse(
            {
                "src/voice/bg_client.cpp",
                "src/voice/autostart.cpp",
                "src/dc/presence.cpp",
                "src/update/updater.cpp",
                "src/dc/net/http_server.cpp",
            }
            & files
        )
        workflow = (ROOT / ".github/workflows/tooling.yml").read_text()
        self.assertIn("run: make app-foreground\n", workflow)
        self.assertIn('gh release create "$TAG"', workflow)
        self.assertIn("TAG=$RELEASE_TAG", workflow)
        builder = (ROOT / "tools/build-foreground.sh").read_text()
        self.assertNotIn("build-bg-voice.sh", builder)
        self.assertIn('foreground_package.py" verify', builder)

    def test_only_selected_assets_are_staged(self):
        assets = fg.asset_inputs(ROOT)
        self.assertIn("assets/cacert.pem", assets)
        self.assertIn("assets/fonts/inter-regular.huifont", assets)
        self.assertFalse(any(p.endswith((".elf", ".prx", ".sprx")) for p in assets))

    def test_archive_checks_native_files_runtime_and_resource_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = {
                "edition": "foreground",
                "channel": "prerelease",
                "contentVersion": "01.000.034",
                "releaseTag": "01.000.034-foreground.1",
                "titleId": "PPSA99190",
                "features": json.loads((ROOT / "release/foreground.json").read_text())[
                    "features"
                ],
            }
            for n in ("release", "sce_sys", "assets", "runtime"):
                (root / n).mkdir()
            (root / "release/foreground.json").write_text(json.dumps(data))
            (root / "sce_sys/param.json").write_text(json.dumps(data))
            (root / "assets/cacert.pem").write_text("fixture trust data")
            runtime = b"sample runtime"
            (root / "runtime/libc.prx.sha256").write_text(
                hashlib.sha256(runtime).hexdigest() + " *libc.prx\n"
            )
            normal = {
                "edition.json": (root / "release/foreground.json").read_bytes(),
                "sce_sys/param.json": (root / "sce_sys/param.json").read_bytes(),
                "assets/cacert.pem": b"fixture trust data",
                "sce_module/libc.prx": runtime,
                "eboot.bin": bytes.fromhex("4f153d1d") + b"\x00" * 5000,
            }

            def bundle(extra):
                f = root / "sample.zip"
                with zipfile.ZipFile(f, "w") as z:
                    for name, body in (normal | extra).items():
                        z.writestr("PPSA99190/" + name, body)
                return f

            self.assertEqual(fg.verify(bundle({}), root)["edition"], "foreground")
            for bad in (
                {"payload/addon.elf": b"x"},
                {"assets/extra.sprx": b"x"},
                {"sce_module/libc.prx": b"mismatch"},
                {"assets/cacert.pem": b"changed"},
                {"eboot.bin": normal["eboot.bin"] + b"/payload/bg-voice.elf"},
            ):
                with self.subTest(names=list(bad)), self.assertRaises(ValueError):
                    fg.verify(bundle(bad), root)
            for tag in (
                "01.000.034",
                "01.000.033-foreground.1",
                "01.000.034-foreground.0",
            ):
                (root / "release/foreground.json").write_text(
                    json.dumps(data | {"releaseTag": tag})
                )
                with (
                    self.subTest(tag=tag),
                    self.assertRaisesRegex(ValueError, "update tag"),
                ):
                    fg.profile(root)

    def test_foreground_cannot_advertise_gameplay_or_background_features(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "release").mkdir()
            (root / "sce_sys").mkdir()
            data = json.loads((ROOT / "release/foreground.json").read_text())
            (root / "sce_sys/param.json").write_text(json.dumps(data))
            for extra in ("go-live", "background-voice", data["features"][0]):
                manifest = data | {"features": [*data["features"], extra]}
                (root / "release/foreground.json").write_text(json.dumps(manifest))
                with (
                    self.subTest(extra=extra),
                    self.assertRaisesRegex(ValueError, "capabilities"),
                ):
                    fg.profile(root)


if __name__ == "__main__":
    unittest.main()
