#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Receipt window provenance with an isolated synthetic mdbench producer."""
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import unittest

SUITE = Path(__file__).with_name("suite.sh")
FAKE = """#!/usr/bin/env python3
import os
from pathlib import Path
import sys
out = Path(sys.argv[sys.argv.index("--json") + 1])
out.write_text(os.environ["FIXTURE_RESULT"], encoding="utf-8")
"""

class WindowProvenance(unittest.TestCase):
    def run_mdbench(self, data):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            suite = root / "tools" / "bench" / "suite.sh"
            suite.parent.mkdir(parents=True)
            shutil.copyfile(SUITE, suite)
            arch = "aarch64" if platform.machine() == "aarch64" else "native"
            app = root / "bench" / "mdbench" / "out" / f"mdbench-{arch}"
            app.parent.mkdir(parents=True)
            app.write_text(FAKE)
            app.chmod(0o700)
            target = root / "results.jsonl"
            env = dict(PATH=os.defpath, HOME=name, TMPDIR=name, BENCH_HOST="fixture",
                       MALI_UTIL=str(root / "no-util"), MALI_TEMP_ZONE=str(root / "no-temp"),
                       FIXTURE_RESULT=json.dumps({"pass": True, "mdbench": data}, allow_nan=False))
            p = subprocess.run(["bash", str(suite), "--json-only", "--workloads", "app",
                                "--out", str(target)], cwd=root, env=env, text=True,
                               capture_output=True, timeout=15)
            row = json.loads(p.stdout)
            self.assertEqual(p.stdout, target.read_text())
            return p, row

    def test_measured_duration_wins_over_whole_loop_time(self):
        p, row = self.run_mdbench(dict(fps=100, frames_measured=1000, frames_total=1200,
                                      duration_s=12, measured_duration_s=10))
        self.assertEqual(p.returncode, 0)
        self.assertTrue(row["valid"])
        self.assertEqual(row["frames"], 1000)
        self.assertEqual(row["window_s"], 10)
        self.assertEqual(row["loop_duration_s"], 12)
        self.assertEqual(row["window_source"], "mdbench-frame-intervals")

    def test_old_producer_labels_estimate_from_measured_frames_only(self):
        p, row = self.run_mdbench(dict(fps=100, frames_measured=1000, frames_total=1200,
                                      duration_s=12))
        self.assertEqual(p.returncode, 0)
        self.assertTrue(row["valid"])
        self.assertEqual(row["window_s"], 10)
        self.assertEqual(row["loop_duration_s"], 12)
        self.assertEqual(row["window_source"], "estimated-from-frames-and-fps")

    def test_invalid_new_window_or_total_only_does_not_invent_a_measurement(self):
        samples = (dict(frames_measured=1000, measured_duration_s=0), {})
        for fields in samples:
            with self.subTest(fields=fields):
                p, row = self.run_mdbench(dict(fps=100, frames_total=1200, duration_s=12, **fields))
                self.assertNotEqual(p.returncode, 0)
                self.assertFalse(row["valid"])
                self.assertIsNone(row["window_s"])
                self.assertEqual(row["loop_duration_s"], 12)

if __name__ == "__main__":
    unittest.main()
