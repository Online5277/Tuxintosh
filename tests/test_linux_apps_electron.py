#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for universal Electron/Chromium detection and GPU flags in desktop/linux-apps."""
import importlib.machinery
import importlib.util
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("linux_apps_mod", str(ROOT / "desktop" / "linux-apps"))
spec = importlib.util.spec_from_loader("linux_apps_mod", loader)
linux_apps = importlib.util.module_from_spec(spec)
loader.exec_module(linux_apps)


class TestLinuxAppsElectron(unittest.TestCase):
    def test_detects_shell_wrapped_electron_app(self):
        with tempfile.TemporaryDirectory() as tmp:
            wrapper = Path(tmp) / "custom-music-app"
            wrapper.write_text("#!/bin/bash\nexec electron42 /usr/lib/pear-desktop/app.asar \"$@\"\n", encoding="utf-8")
            wrapper.chmod(0o755)
            app = {"desktop_id": "org.example.custom-music.desktop", "name": "Custom Music", "terminal": False}
            self.assertTrue(linux_apps.looks_chromium(app, [str(wrapper)]))
            argv = linux_apps.wayland_argv(app, [str(wrapper)])
            self.assertIn("--ozone-platform=wayland", argv)
            self.assertIn("--enable-gpu-rasterization", argv)
            self.assertIn("--enable-zero-copy", argv)
            self.assertIn("--enable-accelerated-2d-canvas", argv)
            feat = next(a for a in argv if a.startswith("--enable-features="))
            self.assertIn("CanvasOopRasterization", feat)
            self.assertIn("WaylandWindowDecorations", feat)
            dis = next(a for a in argv if a.startswith("--disable-features="))
            self.assertIn("Vulkan", dis)

    def test_ignores_non_electron_shell_wrapper(self):
        with tempfile.TemporaryDirectory() as tmp:
            wrapper = Path(tmp) / "plain-tool"
            wrapper.write_text("#!/bin/sh\nexec /usr/bin/python3 -m http.server\n", encoding="utf-8")
            wrapper.chmod(0o755)
            app = {"desktop_id": "org.example.plain.desktop", "name": "Plain Tool", "terminal": False}
            self.assertFalse(linux_apps.looks_chromium(app, [str(wrapper)]))
            self.assertEqual(linux_apps.wayland_argv(app, [str(wrapper)]), [str(wrapper)])

    def test_nvidia_shader_disk_cache_enabled(self):
        self.assertEqual(linux_apps.NVIDIA_ENV.get("__GL_SHADER_DISK_CACHE"), "1")
        self.assertGreaterEqual(int(linux_apps.NVIDIA_ENV.get("__GL_SHADER_DISK_CACHE_SIZE", "0")), 1 << 30)
        self.assertEqual(linux_apps.NVIDIA_ENV.get("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP"), "1")

    def test_portal_and_launcher_preexec_helpers_spawn_cleanly(self):
        import subprocess
        # Verify linux-apps, desktop.py, and tuxintosh-launch have no undefined globals
        # inside preexec_fn callbacks (e.g., missing contextlib import).
        for rel in ("desktop/linux-apps", "desktop/desktop.py", "scripts/tuxintosh-launch"):
            src = (ROOT / rel).read_text(encoding="utf-8")
            compile(src, rel, "exec")
        loader2 = importlib.machinery.SourceFileLoader("tux_launch_mod", str(ROOT / "scripts" / "tuxintosh-launch"))
        spec2 = importlib.util.spec_from_loader("tux_launch_mod", loader2)
        tux_launch = importlib.util.module_from_spec(spec2)
        loader2.exec_module(tux_launch)
        p = subprocess.run(
            ["/usr/bin/true"],
            preexec_fn=tux_launch.nice_preexec(5),
            check=True,
        )
        self.assertEqual(p.returncode, 0)


if __name__ == "__main__":
    unittest.main()
