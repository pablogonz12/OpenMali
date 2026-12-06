#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Synthetic Steam menu receipt aggregation; no launcher, device or real benchmark."""
import unittest

import menulib as M


def rep(fps=118, hz=120, **kwargs):
    return dict({"version_code": 1, "alias": "fixture", "profile": "default", "ok": True,
                 "selfcheck": [], "render": {"avg_fps": fps}, "panel_hz": hz}, **kwargs)


def aggregate(*reps):
    return M.aggregate(reps, "fixture", "fixture", "fixture")[0]


class MenuEvidence(unittest.TestCase):
    def assert_rejected(self, row, reason):
        self.assertFalse(row["valid"])
        self.assertFalse(row["selfcheck_ok"])
        self.assertIn(reason, row["invalid_reason"])
        for name in ("avg_fps", "median_fps", "low1_fps", "p99_ms", "panel_hz"):
            self.assertIsNone(row[name], name)

    def test_mixed_panel_modes_never_pool_or_replace_good_evidence(self):
        valid = aggregate(rep(120, 120))
        for reps in ((rep(58, 60), rep(118, 120)), (rep(118, 120), rep(58, 60)),
                     (rep(88, 90), rep(118, 120))):
            with self.subTest(reps=reps):
                row = aggregate(*reps)
                self.assert_rejected(row, "mixed panel refresh rates")
                self.assertEqual((row["reps_ok"], row["reps_failed"]), (2, 0))
                self.assertEqual(M.merge_rows([valid], [row]), [valid])

    def test_matching_nominal_mode_retains_legacy_optional_stats(self):
        row = aggregate(rep(116, 119.880), rep(118, 120.00000762939453),
                        rep(120, 120, render={"avg_fps": 120, "p99_ms": 8.5, "median_fps": None}))
        self.assertTrue(row["valid"])
        self.assertTrue(row["selfcheck_ok"])
        self.assertEqual((row["avg_fps"], row["median_fps"], row["p99_ms"], row["panel_hz"]), (118.0, None, 8.5, 120))

    def test_missing_or_untyped_render_evidence_cannot_borrow_valid_average(self):
        for render in (None, {}, [], {"avg_fps": None}, {"avg_fps": True}, {"avg_fps": "120"},
                       {"avg_fps": float("nan")}, {"avg_fps": float("inf")}, {"avg_fps": 0}):
            with self.subTest(render=render):
                self.assert_rejected(aggregate(rep(), rep(render=render)), "render avg_fps")

    def test_missing_or_invalid_panel_cannot_borrow_valid_refresh(self):
        for hz in (None, "120", True, 0, -120, float("nan"), float("inf")):
            with self.subTest(hz=hz):
                self.assert_rejected(aggregate(rep(), rep(hz=hz)), "panel_hz")
        no_metadata = rep()
        del no_metadata["panel_hz"], no_metadata["render"]
        row = aggregate(no_metadata)
        self.assert_rejected(row, "panel_hz")
        self.assertIn("render avg_fps", row["invalid_reason"])

    def test_explicit_selfcheck_failures_keep_diagnostics_and_are_not_pooled(self):
        failed = rep(6, 60, ok=False, selfcheck=["no gpu"])
        row = aggregate(rep(), failed)
        self.assertTrue(row["valid"])
        self.assertFalse(row["selfcheck_ok"])
        self.assertEqual((row["reps_ok"], row["reps_failed"], row["avg_fps"], row["panel_hz"]), (1, 1, 118, 120))
        self.assertEqual(row["failed_reps"], "no gpu")
        all_failed = aggregate(failed)
        self.assertFalse(all_failed["valid"])
        self.assertEqual(all_failed["panel_hz"], 60)
        self.assertIsNone(all_failed["avg_fps"])
        self.assertEqual(all_failed["invalid_reason"], "no gpu")


if __name__ == "__main__":
    unittest.main()
