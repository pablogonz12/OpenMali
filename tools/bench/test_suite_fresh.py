#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Each synthetic mdbench repetition must own its JSON result; no device."""
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import unittest

SUITE = Path(__file__).with_name("suite.sh").resolve()

FAKE_MDBENCH = """#!/usr/bin/env python3
import json
import os
from pathlib import Path
import sys

marker = Path(os.environ["FIXTURE_MARKER"])
count = int(marker.read_text()) + 1 if marker.exists() else 1
marker.write_text(str(count))
output = Path(sys.argv[sys.argv.index("--json") + 1])
with marker.with_name("paths").open("a") as f:
    print(output, file=f)
if count == 1 or os.environ["FIXTURE_WRITE_EVERY"] == "1":
    output.write_text(json.dumps({
        "pass": True,
        "mdbench": {"fps": 100 * count, "frames_measured": 100 * count, "duration_s": 1},
    }))
"""

class FreshAppResult(unittest.TestCase):
    def run_app(self, write_every):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            suite = root / "tools" / "bench" / "suite.sh"
            suite.parent.mkdir(parents=True)
            shutil.copyfile(SUITE, suite)
            arch = "aarch64" if platform.machine() == "aarch64" else "native"
            app = root / "bench" / "mdbench" / "out" / f"mdbench-{arch}"
            app.parent.mkdir(parents=True)
            app.write_text(FAKE_MDBENCH)
            app.chmod(0o700)
            caller_output = root / "caller.json"
            caller_output.write_text("unchanged")
            env = dict(PATH=os.defpath, HOME=name, TMPDIR=name, BENCH_HOST="fixture", APP_JSON=str(caller_output),
                       MALI_UTIL=str(root / "no-util"), MALI_TEMP_ZONE=str(root / "no-temp"),
                       FIXTURE_MARKER=str(root / "calls"), FIXTURE_WRITE_EVERY="1" if write_every else "0")
            p = subprocess.run(["bash", str(suite), "--json-only", "--workloads", "app",
                                "--seconds", "1", "--reps", "2"],
                               cwd=root, env=env, text=True, capture_output=True, timeout=20)
            rows = list(map(json.loads, p.stdout.splitlines()))
            self.assertEqual([row["rep"] for row in rows], [1, 2], p.stderr)
            self.assertEqual(caller_output.read_text(), "unchanged")
            paths = [Path(p) for p in (root / "paths").read_text().splitlines()]
            self.assertEqual(len(paths), 2)
            self.assertTrue(all(path.parent.parent == root and path != caller_output for path in paths))
            return rows, paths

    def test_explicit_fresh_results_are_used(self):
        rows, _ = self.run_app(write_every=True)
        self.assertEqual([row["render_fps"] for row in rows], [100, 200])
        self.assertTrue(all(row["valid"] for row in rows))

    def test_each_call_receives_a_distinct_runner_owned_path(self):
        _, paths = self.run_app(write_every=True)
        self.assertEqual(len(set(paths)), 2)

    def test_successful_exit_without_new_result_does_not_reuse_prior_measurement(self):
        (first, second), _ = self.run_app(write_every=False)
        self.assertTrue(first["valid"])
        self.assertEqual(first["render_fps"], 100)
        self.assertFalse(second["valid"])
        self.assertIsNone(second["render_fps"])
        self.assertEqual(second["reason"], "no-render-fps")

if __name__ == "__main__":
    unittest.main()
