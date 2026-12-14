#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Receipt acceptance must not infer the presentation path of a custom app."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SUITE = Path(__file__).with_name("suite.sh").resolve()
FIXTURE = r'''#!/bin/sh
printf '%s\n' render_fps=100 frames=100 seconds=1
if [ "$FIXTURE_PATH" != "__missing__" ]; then
    printf '%s\n' "present_path=$FIXTURE_PATH"
fi
'''

class PresentationPath(unittest.TestCase):
    def run_fixture(self, path, *, allow=False):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            fixture = root / "app"
            fixture.write_text(FIXTURE)
            fixture.chmod(0o700)
            target = root / "receipts.jsonl"
            env = dict(PATH=os.defpath, HOME=name, TMPDIR=name, BENCH_HOST="fixture",
                       MALI_UTIL=str(root / "no-util"), MALI_TEMP_ZONE=str(root / "no-temp"),
                       FIXTURE_PATH=path, BENCH_DISPLAYED_FPS="60",
                       BENCH_ALLOW_PRESENTED="1" if allow else "0")
            cmd = ["bash", str(SUITE), "--workloads", "app", "--app-cmd", str(fixture), "--out", str(target)]
            p = subprocess.run(cmd, text=True, capture_output=True, timeout=15, env=env, cwd=root)
            row = json.loads(p.stdout)
            self.assertEqual(p.stdout, target.read_text())
            self.assertEqual(row["render_fps"], 100)
            return p, row

    def test_unknown_modes_are_never_valid_or_report_displayed_fps(self):
        for mode in ("__missing__", "", "unknown", "   ", " UNKNOWN "):
            for allow in (False, True):
                with self.subTest(mode=mode, allow=allow):
                    p, row = self.run_fixture(mode, allow=allow)
                    self.assertNotEqual(p.returncode, 0)
                    self.assertEqual(row["present_path"], "unknown")
                    self.assertFalse(row["valid"])
                    self.assertEqual(row["reason"], "unknown-presentation-path")
                    self.assertNotIn("displayed_fps", row)
                    self.assertIn("INVALID(unknown-presentation-path)", p.stderr)

    def test_explicit_offscreen_is_valid_and_has_no_displayed_fps(self):
        p, row = self.run_fixture("none")
        self.assertEqual(p.returncode, 0)
        self.assertTrue(row["valid"])
        self.assertNotIn("displayed_fps", row)

    def test_known_presented_path_still_requires_opt_in(self):
        _, declined = self.run_fixture("wayland")
        self.assertFalse(declined["valid"])
        self.assertEqual(declined["reason"], "presentation-path")
        p, allowed = self.run_fixture("wayland", allow=True)
        self.assertEqual(p.returncode, 0)
        self.assertTrue(allowed["valid"])
        self.assertEqual(allowed["displayed_fps"], 60)

if __name__ == "__main__":
    unittest.main()
