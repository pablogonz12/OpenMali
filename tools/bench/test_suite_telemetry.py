#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Receipt telemetry tests with synthetic files and a synthetic offscreen app."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SUITE = Path(__file__).with_name("suite.sh").resolve()
APP = """#!/usr/bin/env python3
import os
from pathlib import Path
import time

root = Path(os.environ["TMPDIR"])
def await_sample(expected):
    end = time.monotonic() + 5
    while time.monotonic() < end:
        for path in root.glob("bench-suite.*/util.txt"):
            data = path.read_text()
            if data and (not expected or expected in data.splitlines()):
                return
        time.sleep(0.01)
    raise RuntimeError("no synthetic sensor sample")

await_sample(None)
if os.environ["FIXTURE_MIXED"] == "1":
    Path(os.environ["MALI_UTIL"]).write_text("missing")
    await_sample("invalid")
print("render_fps=100\\nframes=100\\nseconds=1\\npresent_path=none")
"""

class OptionalTelemetry(unittest.TestCase):
    def measure(self, util=b"45\n", temp=b"42\n", *, util_unit="percent",
                temp_unit="celsius", mixed=False):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            gpu_file, temp_file, app = root / "synthetic-gpu", root / "synthetic-temp", root / "app"
            gpu_file.write_bytes(util)
            temp_file.write_bytes(temp)
            app.write_text(APP)
            app.chmod(0o700)
            env = dict(PATH=os.defpath, HOME=name, TMPDIR=name, BENCH_HOST="fixture",
                       MALI_UTIL=str(gpu_file), MALI_TEMP_ZONE=str(temp_file),
                       MALI_UTIL_UNIT=util_unit, MALI_TEMP_UNIT=temp_unit,
                       FIXTURE_MIXED="1" if mixed else "0")
            p = subprocess.run(["bash", str(SUITE), "--json-only", "--workloads", "app",
                                "--app-cmd", str(app)], cwd=root, env=env, text=True,
                               capture_output=True, timeout=15)
            self.assertEqual(p.returncode, 0, (p.stdout, p.stderr))
            r = json.loads(p.stdout)
            self.assertTrue(r["valid"])
            self.assertEqual((r["render_fps"], r["frames"], r["window_s"]), (100, 100, 1))
            self.assertEqual(r["temp_before_c"], r["temp_after_c"])
            return r["gpu_busy_pct"], r["temp_before_c"]

    def test_explicit_units_and_valid_single_scalars(self):
        self.assertEqual(self.measure(), (45, 42))
        self.assertEqual(self.measure(b" 900\t\n", b"42500\n", util_unit="permille",
                                      temp_unit="millicelsius"), (90, 42.5))
        self.assertEqual(self.measure(b"0\n", b"-1000\n", temp_unit="millicelsius"), (0, -1))

    def test_unavailable_unknown_or_out_of_range_telemetry_is_null(self):
        self.assertEqual(self.measure(util_unit="", temp_unit=""), (None, None))
        self.assertEqual(self.measure(util_unit="guess", temp_unit="guess"), (None, None))
        self.assertEqual(self.measure(b"", b""), (None, None))
        self.assertEqual(self.measure(b"900\n", b"42500\n"), (None, None))

    def test_complete_value_is_required(self):
        for util, temp in ((b"-7\n", b"sensor=50C\n"),
                           (b"load=7/10\n", b"42\n43\n"),
                           (b"1.2.3\n", b"42\x00\n"),
                           (b"45\n\n", b" " * 128 + b"42")):
            with self.subTest(util=util, temp=temp):
                self.assertEqual(self.measure(util, temp), (None, None))

    def test_partial_utilization_series_cannot_report_a_partial_average(self):
        self.assertEqual(self.measure(mixed=True), (None, 42))

if __name__ == "__main__":
    unittest.main()
