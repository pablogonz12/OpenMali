#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""host test for tools/frametime row()/buckets()/variants() on a synthetic mdbench result (no phone)"""
import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

HERE = os.path.dirname(os.path.abspath(__file__))
ld = importlib.machinery.SourceFileLoader("frametime", os.path.join(HERE, "frametime"))
spec = importlib.util.spec_from_loader("frametime", ld)
FT = importlib.util.module_from_spec(spec)
ld.exec_module(FT)


def res(scene, shadow=1.0, post=0.5, gpu=4.0, p50=8.3, p99=9.0, present=0.3, width=1920, height=1080):
    pc = lambda v: {"n": 10, "mean": v, "min": v, "p50": v, "p90": v, "p95": v, "p99": v, "max": v}
    return {"mdbench": {"fps": 120.0, "budget_ms": 8.3333, "over_budget": 3, "over_budget_pct": 3.0,
                        "width": width, "height": height,
                        "frame_time_ms": {"all": pc(p50) | {"p99": p99}}, "gpu_ms": pc(gpu),
                        "gpu_pass_ms": {"shadow": pc(shadow), "scene": pc(scene), "post": pc(post)},
                        "cpu_ms": {"record": pc(1.0), "submit": pc(0.2), "present_acquire": pc(present), "fence_wait": pc(2.0)}}}


class T(unittest.TestCase):
    def test_buckets(self):
        rows = {"full": FT.row(res(3.0)), "scissor64": FT.row(res(1.2)), "offscreen": FT.row(res(3.0))}
        b = FT.buckets(rows)
        self.assertAlmostEqual(b["fragment_scene_ms"], 1.8)       # full scene minus scissored scene
        self.assertAlmostEqual(b["gpu_scene_scissored_ms"], 1.2)
        self.assertNotIn("tiler_cpu_scene_ms", b)
        self.assertEqual(b["present_acquire_cpu_ms"], 0.3)
        self.assertEqual(b["frame_p99_ms"], 9.0)

    def test_missing_variant_does_not_invent(self):
        b = FT.buckets({"full": FT.row(res(3.0))})
        self.assertNotIn("fragment_scene_ms", b)
        self.assertNotIn("present_cost_ms", b)

    def test_actual_matching_extents_allow_present_delta(self):
        full = FT.row(res(3.0, p50=9.0, width=1280, height=720))
        offscreen = FT.row(res(3.0, p50=7.0, width=1280, height=720))
        self.assertEqual((full["width"], full["height"]), (1280, 720))
        self.assertEqual(FT.buckets({"full": full, "offscreen": offscreen})["present_cost_ms"], 2.0)

    def test_missing_incompatible_extents_or_median_do_not_allow_delta(self):
        full = FT.row(res(3.0, p50=9.0))
        for width, height, p50 in ((1280, 720, 7.0), (1920, 720, 7.0),
                                   (None, None, 7.0), (0, 1080, 7.0),
                                   (1920.0, 1080, 7.0), (1920, 1080, None)):
            with self.subTest(width=width, height=height, p50=p50):
                other = FT.row(res(1.2, p50=p50, width=width, height=height))
                b = FT.buckets({"full": full, "offscreen": other, "scissor64": other})
                self.assertNotIn("present_cost_ms", b)
                if type(width) is not int or width != 1920 or height != 1080:
                    self.assertNotIn("fragment_scene_ms", b)
        missing = FT.row(res(3.0, width=None, height=None))
        self.assertNotIn("present_cost_ms", FT.buckets({"full": missing, "offscreen": missing}))

    def run_cli(self, outcomes, health=(None, None)):
        # No real bench2 import or process: every Phone operation is a fake.
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "run.json"
            fake_artifact = str(Path(tmp) / "stub")
            Path(fake_artifact).touch()
            ph = Mock(root=tmp, alias="fake")
            ph.admit.return_value = None
            ph.focus_ok.return_value = True, None
            ph.push.return_value = "synthetic-artifact"
            ph.session.return_value = True
            ph.health.side_effect = health
            ph.run.side_effect = outcomes
            dev = {"alias": "fake"}
            backend = SimpleNamespace(Phone=Mock(return_value=ph), MDB=fake_artifact,
                                      L=SimpleNamespace(load_devices=lambda: ({}, {"fake": dev}),
                                                        load_config=dict))
            argv = ["frametime", "fake", "--only", "full,offscreen", "--so",
                    fake_artifact, "--out", str(out)]
            with patch.object(FT, "load_bench2", return_value=backend), patch.object(sys, "argv", argv):
                with contextlib.redirect_stdout(io.StringIO()):
                    result = FT.main()
            ph.lock.release.assert_called_once_with()
            return 0 if result is None else result, json.loads(out.read_text()), ph.run.call_count

    def test_cli_partial_result_is_written_and_fails(self):
        status, receipt, calls = self.run_cli(((res(3.0), ""), (None, "no data")))
        self.assertEqual(status, 1)
        self.assertEqual(calls, 2)
        self.assertEqual(list(receipt["rows"]), ["full"])
        self.assertEqual(receipt["errors"], {"offscreen": "no data"})

    def test_cli_all_failed_results_are_written_and_fail(self):
        status, receipt, calls = self.run_cli(((None, "no data"), (None, "no data")))
        self.assertEqual(status, 1)
        self.assertEqual(calls, 2)
        self.assertEqual(receipt["rows"], {})
        self.assertEqual(set(receipt["errors"]), {"full", "offscreen"})

    def test_cli_gated_result_is_written_and_fails(self):
        status, receipt, calls = self.run_cli(((res(3.0), ""),), health=(None, "test gate"))
        self.assertEqual(status, 1)
        self.assertEqual(calls, 1)
        self.assertEqual(list(receipt["rows"]), ["full"])
        self.assertEqual(receipt["errors"], {"offscreen": "gated: test gate"})

    def test_cli_complete_run_still_succeeds(self):
        status, receipt, calls = self.run_cli(((res(3.0), ""), (res(3.0), "")))
        self.assertEqual(status, 0)
        self.assertEqual(calls, 2)
        self.assertEqual(list(receipt["rows"]), ["full", "offscreen"])
        self.assertEqual(receipt["errors"], {})

    def test_variants_args(self):
        v = FT.variants("1920x1080", 120)
        self.assertIn("--mega-scissor-px 64", v["scissor64"]["scene"])
        self.assertEqual(v["offscreen"]["wsi"], "--wsi headless")
        self.assertIn("--target-hz 120", v["full"]["scene"])


if __name__ == "__main__":
    unittest.main()
