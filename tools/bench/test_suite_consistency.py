#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Explicit external FPS and window must describe the same frame count."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SUITE = Path(__file__).with_name("suite.sh").resolve()
APP = r"""#!/bin/sh
printf '%s\n' "render_fps=$FIXTURE_FPS" "frames=$FIXTURE_FRAMES" "seconds=$FIXTURE_WINDOW" present_path=none
"""

class ExplicitWindow(unittest.TestCase):
    def measure(self, fps, frames, window):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            app = root / "app"
            app.write_text(APP)
            app.chmod(0o700)
            target = root / "receipts.jsonl"
            env = dict(PATH=os.defpath, HOME=name, TMPDIR=name, BENCH_HOST="fixture",
                       MALI_UTIL=str(root / "no-util"), MALI_TEMP_ZONE=str(root / "no-temp"),
                       FIXTURE_FPS=fps, FIXTURE_FRAMES=frames, FIXTURE_WINDOW=window)
            p = subprocess.run(["bash", str(SUITE), "--json-only", "--workloads", "app",
                                "--app-cmd", str(app), "--out", str(target)], cwd=root,
                               env=env, text=True, capture_output=True, timeout=15)
            row = json.loads(p.stdout)
            self.assertEqual(p.stdout, target.read_text())
            self.assertEqual((row["render_fps"], row["frames"]), (float(fps), int(frames)))
            if window:
                self.assertEqual(row["window_s"], float(window))
            return p, row

    def test_explicit_mismatches_are_retained_but_invalid(self):
        for values in (("100", "1000", "12"), ("100", "1200", "10"), ("1e308", "100", "1e308")):
            with self.subTest(values=values):
                p, row = self.measure(*values)
                self.assertNotEqual(p.returncode, 0)
                self.assertFalse(row["valid"])
                self.assertEqual(row["reason"], "frame-rate-window-mismatch")

    def test_control_records_keep_advertised_decimal_rounding(self):
        for values in (("100", "1000", "10"), ("119.988", "1200", "10.001"),
                       ("166666.667", "100", "0.001"), ("1.66666667e5", "100", "1e-3")):
            with self.subTest(values=values):
                p, row = self.measure(*values)
                self.assertEqual(p.returncode, 0)
                self.assertTrue(row["valid"])

    def test_equal_float_values_respect_the_precision_of_the_actual_tokens(self):
        p, coarse = self.measure("100", "1020", "10")
        self.assertEqual(p.returncode, 0)
        self.assertTrue(coarse["valid"])
        p, fine = self.measure("100.00", "1020", "10.00")
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(fine["reason"], "frame-rate-window-mismatch")
        self.assertEqual((coarse["render_fps"], coarse["window_s"]),
                         (fine["render_fps"], fine["window_s"]))

    def test_omitted_window_retains_derived_measurement(self):
        p, row = self.measure("100", "1000", "")
        self.assertEqual(p.returncode, 0)
        self.assertTrue(row["valid"])
        self.assertEqual(row["window_s"], 10)

    def test_precision_work_is_bounded(self):
        p, row = self.measure("1." + "0" * 130, "1", "1")
        self.assertNotEqual(p.returncode, 0)
        self.assertEqual(row["reason"], "invalid-measurement-precision")

if __name__ == "__main__":
    unittest.main()
