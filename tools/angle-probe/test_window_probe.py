#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host-only argument and no-display failure checks for the X11 window probe."""
import os
import subprocess
import unittest
from pathlib import Path

EXE = Path(__file__).parent / "out/angle-window-probe"


class WindowProbeTest(unittest.TestCase):
    def run_probe(self, *extra, env=None):
        r = subprocess.run([str(EXE), *extra], capture_output=True, text=True,
                           env=env, timeout=10)
        return r.returncode, r.stdout + r.stderr

    def test_missing_paths(self):
        rc, text = self.run_probe()
        self.assertEqual(rc, 64)
        self.assertIn("usage: angle-window-probe", text)

    def test_invalid_backend(self):
        rc, text = self.run_probe("--egl", "/none", "--gles", "/none",
                                  "--backend", "soft")
        self.assertEqual(rc, 64)

    def test_invalid_es(self):
        rc, _ = self.run_probe("--egl", "/none", "--gles", "/none", "--es", "4")
        self.assertEqual(rc, 64)

    def test_missing_egl_is_diagnostic(self):
        rc, text = self.run_probe("--egl", "/missing-angle-egl.so",
                                  "--gles", "/missing-angle-gles.so")
        self.assertNotEqual(rc, 0)
        self.assertIn("stage=dlopen_egl", text)
        self.assertIn("dlopen_egl_error=", text)
        self.assertIn("result=failed", text)

    def test_chromium_argb_flags_are_parsed(self):
        rc, text = self.run_probe("--egl", "/missing-angle-egl.so",
                                  "--gles", "/missing-angle-gles.so",
                                  "--backend", "vulkan", "--es", "3",
                                  "--argb-window", "--chromium-display-attrs")
        self.assertEqual(rc, 1, text)
        self.assertIn("stage=dlopen_egl", text)
        self.assertNotIn("usage: angle-window-probe", text)


if __name__ == "__main__":
    unittest.main(verbosity=2)
