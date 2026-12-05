#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Receipt persistence checks on a synthetic app; no Vulkan device required."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SUITE = Path(__file__).with_name("suite.sh").resolve()

class ReceiptOutput(unittest.TestCase):
    def run_fixture(self, directory, output, mode):
        fixture = directory / "app"
        fixture.write_text(
            "#!/bin/sh\n"
            'if test "$FIXTURE_MODE" = recover && test -f "$FIXTURE_ROOT/called"; then\n'
            '  mkdir -p "$FIXTURE_ROOT/results"\nfi\n'
            'touch "$FIXTURE_ROOT/called"\n'
            "printf '%s\\n' render_fps=100 frames=100 seconds=1 present_path=none\n"
        )
        fixture.chmod(0o700)
        env = dict(PATH=os.defpath, HOME=str(directory), TMPDIR=str(directory),
                   BENCH_HOST="fixture", MALI_UTIL=str(directory / "no-util"),
                   MALI_TEMP_ZONE=str(directory / "no-temp"), FIXTURE_MODE=mode,
                   FIXTURE_ROOT=str(directory))
        return subprocess.run(["bash", str(SUITE), "--json-only", "--workloads", "app",
                               "--app-cmd", str(fixture), "--reps", "2", "--out", str(output)],
                              cwd=directory, env=env, text=True, capture_output=True, timeout=20)

    def test_append_succeeds(self):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            destination = root / "receipts.jsonl"
            destination.write_text('{"existing":true}\n')
            p = self.run_fixture(root, destination, "normal")
            self.assertEqual(p.returncode, 0, p.stderr)
            rows = list(map(json.loads, p.stdout.splitlines()))
            self.assertEqual([row["rep"] for row in rows], [1, 2])
            self.assertEqual(list(map(json.loads, destination.read_text().splitlines())),
                             [{"existing": True}, *rows])

    def test_later_success_does_not_hide_lost_receipt(self):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            destination = root / "results" / "receipts.jsonl"
            p = self.run_fixture(root, destination, "recover")
            rows = list(map(json.loads, p.stdout.splitlines()))
            self.assertEqual([row["rep"] for row in rows], [1, 2])
            self.assertEqual(list(map(json.loads, destination.read_text().splitlines())), rows[1:])
            self.assertNotEqual(p.returncode, 0, "could not save repetition 1 but suite reported success")

if __name__ == "__main__":
    unittest.main()
