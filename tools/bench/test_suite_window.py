#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Receipt provenance and verdict checks with a synthetic mdbench producer."""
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
print(os.environ["FIXTURE_STDOUT"], end="")
"""

class WindowProvenance(unittest.TestCase):
    def run_mdbench(self, data, *, envelope=None, stdout=""):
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
            receipt = dict({"pass": True} if envelope is None else envelope, mdbench=data)
            env = dict(PATH=os.defpath, HOME=name, TMPDIR=name, BENCH_HOST="fixture",
                       MALI_UTIL=str(root / "no-util"), MALI_TEMP_ZONE=str(root / "no-temp"),
                       FIXTURE_RESULT=json.dumps(receipt, allow_nan=False), FIXTURE_STDOUT=stdout)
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

    def test_explicit_mdbench_failure_or_malformed_status_cannot_be_valid(self):
        data = dict(fps=100, frames_measured=100, duration_s=1.2, measured_duration_s=1)
        for status, reason in ((False, "mdbench-reported-failure"), ("false", "invalid-mdbench-status"),
                               (None, "invalid-mdbench-status"), (1, "invalid-mdbench-status")):
            with self.subTest(status=status):
                p, row = self.run_mdbench(data, envelope={"pass": status})
                self.assertNotEqual(p.returncode, 0)
                self.assertFalse(row["valid"])
                self.assertEqual(row["reason"], reason)
                self.assertEqual((row["render_fps"], row["frames"], row["window_s"]), (100, 100, 1))

    def test_stdout_metrics_do_not_override_mdbench_failure(self):
        p, row = self.run_mdbench({}, envelope={"pass": False},
                                  stdout="render_fps=100\nframes=100\nseconds=1\n")
        self.assertNotEqual(p.returncode, 0)
        self.assertFalse(row["valid"])
        self.assertEqual(row["reason"], "mdbench-reported-failure")
        self.assertEqual(row["render_fps"], 100)

    def test_legacy_receipt_with_no_pass_flag_remains_compatible(self):
        p, row = self.run_mdbench(dict(fps=100, frames_measured=100, duration_s=1.2), envelope={})
        self.assertEqual(p.returncode, 0)
        self.assertTrue(row["valid"])
        self.assertEqual(row["window_s"], 1)

if __name__ == "__main__":
    unittest.main()
