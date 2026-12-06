#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Benchmark metric contract checks with an offline synthetic app."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SUITE = Path(__file__).with_name("suite.sh").resolve()
FIXTURE = r'''#!/bin/sh
printf '%s\n' "render_fps=$FIXTURE_FPS" "frames=$FIXTURE_FRAMES" "seconds=$FIXTURE_SECONDS" "present_path=$FIXTURE_PRESENT"
'''

def reject_constant(token):
    raise ValueError(f"non-standard JSON constant: {token}")

class MetricValidation(unittest.TestCase):
    def run_fixture(self, *, fps="100", frames="100", seconds="1", panel="120",
                    displayed="", present="none", json_only=True):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            fixture = root / "app"
            fixture.write_text(FIXTURE)
            fixture.chmod(0o700)
            target = root / "receipts.jsonl"
            env = dict(PATH=os.defpath, HOME=name, TMPDIR=name, BENCH_HOST="fixture",
                       MALI_UTIL=str(root / "no-util"), MALI_TEMP_ZONE=str(root / "no-temp"),
                       FIXTURE_FPS=fps, FIXTURE_FRAMES=frames, FIXTURE_SECONDS=seconds,
                       FIXTURE_PRESENT=present, BENCH_DISPLAYED_FPS=displayed,
                       BENCH_ALLOW_PRESENTED="1" if present != "none" else "0")
            cmd = ["bash", str(SUITE), "--workloads", "app", "--app-cmd", str(fixture), "--out", str(target)]
            if panel:
                cmd += ["--panel-hz", panel]
            if json_only:
                cmd += ["--json-only"]
            p = subprocess.run(cmd, text=True, capture_output=True, timeout=15, env=env, cwd=root)
            row = json.loads(p.stdout, parse_constant=reject_constant)
            self.assertEqual(p.stdout, target.read_text())
            return p, row

    def test_valid_explicit_and_derived_windows(self):
        for seconds, expected in (("1", 1.0), ("", 1.0), ("1e0", 1.0)):
            with self.subTest(seconds=seconds):
                p, row = self.run_fixture(seconds=seconds)
                self.assertEqual(p.returncode, 0)
                self.assertTrue(row["valid"])
                self.assertEqual(row["frames"], 100)
                self.assertEqual(row["render_fps"], 100.0)
                self.assertEqual(row["window_s"], expected)
                self.assertEqual(row["headroom"], 0.833)
                self.assertNotIn("displayed_fps", row)

    def test_required_metrics_fail_with_strict_diagnostic(self):
        for params, field, reason in (
            ({"fps": ""}, "render_fps", "no-render-fps"),
            ({"fps": "unavailable"}, "render_fps", "invalid-render-fps"),
            ({"fps": "NaN"}, "render_fps", "invalid-render-fps"),
            ({"fps": "Inf"}, "render_fps", "invalid-render-fps"),
            ({"fps": "0"}, "render_fps", "invalid-render-fps"),
            ({"fps": "-3"}, "render_fps", "invalid-render-fps"),
            ({"frames": "2.5"}, "frames", "invalid-frame-count"),
            ({"frames": "-100"}, "frames", "invalid-frame-count"),
            ({"seconds": "unavailable"}, "window_s", "invalid-measurement-window"),
            ({"seconds": "1e9999"}, "window_s", "invalid-measurement-window"),
        ):
            with self.subTest(params=params):
                p, row = self.run_fixture(**params, json_only=False)
                self.assertNotEqual(p.returncode, 0)
                self.assertFalse(row["valid"])
                self.assertEqual(row["reason"], reason)
                self.assertIsNone(row[field])
                self.assertIn(f"INVALID({reason})", p.stderr)

    def test_nonfinite_optional_metrics_do_not_poison_a_valid_measurement(self):
        p, row = self.run_fixture(displayed="NaN", present="wayland", panel="Inf")
        self.assertEqual(p.returncode, 0)
        self.assertTrue(row["valid"])
        self.assertIsNone(row["displayed_fps"])
        self.assertIsNone(row["panel_hz"])
        self.assertIsNone(row["headroom"])

    def test_optional_finite_displayed_fps_keeps_its_own_field(self):
        p, row = self.run_fixture(displayed="59.5", present="wayland")
        self.assertEqual(p.returncode, 0)
        self.assertEqual(row["render_fps"], 100.0)
        self.assertEqual(row["displayed_fps"], 59.5)

    def test_derived_ratio_overflow_emits_null(self):
        _, row = self.run_fixture(fps="1e308", panel="1e-300")
        self.assertIsNone(row["headroom"])

if __name__ == "__main__":
    unittest.main()
