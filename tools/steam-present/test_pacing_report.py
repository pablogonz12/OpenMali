# SPDX-License-Identifier: MIT
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name("pacing-report.py")
SPEC = importlib.util.spec_from_file_location("pacing_report", SCRIPT)
REPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(REPORT)


class PacingReportTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        self.pacing = {
            "ok": True, "seconds": 30.1, "frames": 900, "fpsOnScreen": 29.9,
            "layers": ["Example layer"], "refreshRates": [120],
            "presentToPresentMs": {"33": 600, "34": 300},
        }

    def write_fixture(self, directory=None, hold_changes=None, prefix=""):
        directory = directory or self.directory
        snapshot = {key: self.pacing[key] for key in REPORT.FIELDS if key in self.pacing}
        run = {
            "phone": "fixture-phone", "stack": "driver", "app": "example",
            "build_sha12": "abcdef1234", "driver_commit": "",
            "pacing": snapshot, "scroll": {"legs_ok": 22, "legs_planned": 22},
            "verdict": "SHELF_OK", "restored": True,
        }
        hold = {"phone": run["phone"], "pacing": {**snapshot, **(hold_changes or {})}}
        (directory / "pacing.json").write_text(prefix + json.dumps(self.pacing), encoding="utf-8")
        (directory / "run.json").write_text(json.dumps(run), encoding="utf-8")
        (directory / "hold.json").write_text(json.dumps(hold), encoding="utf-8")

    def rejected(self, reason, **kwargs):
        result = REPORT.report(self.directory, bucket_model="aosp-ceil-ms", **kwargs)
        self.assertFalse(result["valid"])
        self.assertIn(reason, result["rejection_reasons"])
        self.assertIsNone(result["candidate_layer_updates_per_second"])
        return result

    def test_complete_quantized_sample_with_preamble(self):
        self.pacing["deviceSerial"] = "placeholder-serial"
        self.write_fixture(prefix="Resolved ADB serial: placeholder-serial\n")
        result = REPORT.report(self.directory, bucket_model="aosp-ceil-ms")
        self.assertTrue(result["valid"], result["rejection_reasons"])
        self.assertEqual(result["fpsOnScreen"], 29.9)
        self.assertAlmostEqual(result["candidate_layer_updates_per_second"], 900 / 30.1)
        self.assertEqual(result["histogram_weighted_seconds"], 30)
        self.assertEqual(result["histogram_duration_bounds_seconds"], [30.0, 30.9])
        self.assertEqual(result["phone"], "fixture-phone")
        self.assertEqual(result["build_sha12"], "abcdef1234")
        self.assertEqual(result["scenario"]["app"], "example")
        self.assertIsNone(result["caller_panel_hz"])
        self.assertNotIn("placeholder-serial", json.dumps(result))

    def test_intervals_can_be_one_fewer_than_frames(self):
        self.pacing["presentToPresentMs"]["33"] -= 1
        self.write_fixture()
        self.assertTrue(REPORT.report(self.directory, bucket_model="aosp-ceil-ms")["valid"])

    def test_partial_window_with_matching_frame_count(self):
        self.pacing.update(frames=500, fpsOnScreen=16.6, presentToPresentMs={"25": 500})
        self.write_fixture()
        result = self.rejected("insufficient_time_coverage")
        self.assertEqual(result["histogram_weighted_seconds"], 12.5)
        self.assertEqual(result["fpsOnScreen"], 16.6)

    def test_paired_mixed_buckets_reject_short_capture_keep_long_reference(self):
        # Fictional samples from the same observation setup, not device receipts.
        short_dir = self.directory / "short"
        long_dir = self.directory / "long"
        short_dir.mkdir()
        long_dir.mkdir()
        self.pacing.update(seconds=30.0, frames=760, fpsOnScreen=25.3,
                           presentToPresentMs={"13": 200, "20": 400, "27": 120, "34": 40})
        self.write_fixture(short_dir)
        self.pacing.update(frames=215, fpsOnScreen=7.2,
                           presentToPresentMs={"130": 150, "200": 65})
        self.write_fixture(long_dir)

        short = REPORT.report(short_dir, bucket_model="aosp-ceil-ms")
        long = REPORT.report(long_dir, bucket_model="aosp-ceil-ms")
        self.assertEqual(short["histogram_duration_bounds_seconds"], [15.2, 15.96])
        self.assertEqual(short["rejection_reasons"], ["insufficient_time_coverage"])
        self.assertEqual(short["fpsOnScreen"], 25.3)
        self.assertIsNone(short["candidate_layer_updates_per_second"])

        # A naive weighted total would reject 32.5 seconds, but the transition
        # from 150 to 200ms has a wide bucket; the true span can cover 30 seconds.
        self.assertEqual(long["histogram_weighted_seconds"], 32.5)
        self.assertEqual(long["histogram_duration_bounds_seconds"], [28.865, 32.715])
        self.assertTrue(long["valid"], long["rejection_reasons"])
        self.assertAlmostEqual(long["candidate_layer_updates_per_second"], 215 / 30)
        self.assertTrue(long["requires_visual_review"])

    def test_120hz_floor_quantized_bins_are_coverage_compatible(self):
        self.pacing.update(seconds=30, frames=3600, fpsOnScreen=120, presentToPresentMs={"8": 3600})
        self.write_fixture()
        result = REPORT.report(self.directory, bucket_model="aosp-ceil-ms", hz=120)
        self.assertTrue(result["valid"], result["rejection_reasons"])
        self.assertIn("not proof", result["coverage_interpretation"])
        self.assertEqual(result["histogram_weighted_seconds"], 28.8)
        self.assertGreater(result["coverage_bounds"][1], 1)

    def test_variable_width_buckets_use_their_actual_bounds(self):
        self.pacing.update(seconds=30, frames=200, fpsOnScreen=6.7,
                           presentToPresentMs={"150": 200})
        self.write_fixture()
        result = REPORT.report(self.directory, bucket_model="aosp-ceil-ms")
        self.assertTrue(result["valid"], result["rejection_reasons"])
        self.assertEqual(result["histogram_duration_bounds_seconds"], [29.4, 30.2])

    def test_bucket_model_must_be_explicit(self):
        self.write_fixture()
        result = REPORT.report(self.directory)
        self.assertIn("explicit_bucket_model_required", result["rejection_reasons"])
        self.assertIsNone(result["candidate_layer_updates_per_second"])

    def test_supported_120_layer_updates_per_second(self):
        self.pacing.update(seconds=30, frames=3600, fpsOnScreen=120,
                           presentToPresentMs={"8": 2400, "9": 1200})
        self.write_fixture()
        result = REPORT.report(self.directory, bucket_model="aosp-ceil-ms", hz=120)
        self.assertEqual(result["candidate_layer_updates_per_second"], 120)

    def test_eight_millisecond_window_is_not_120fps_evidence(self):
        self.pacing.update(seconds=0.00833, frames=2, fpsOnScreen=120,
                           presentToPresentMs={"8": 1})
        self.write_fixture()
        self.rejected("invalid_sampling_interval")

    def test_failed_render_and_restore_reject_scoring(self):
        self.write_fixture()
        path = self.directory / "run.json"
        run = json.loads(path.read_text())
        run.update(verdict="BLACK", restored=False)
        path.write_text(json.dumps(run))
        self.rejected("run_not_rendering_successfully")
        self.rejected("run_not_restored")

    def test_overlong_histogram(self):
        self.pacing["presentToPresentMs"] = {"40": 900}
        self.write_fixture()
        self.rejected("histogram_exceeds_interval")

    def test_short_interval(self):
        self.pacing["seconds"] = 29.99
        self.write_fixture()
        self.rejected("invalid_sampling_interval")

    def test_frame_count_mismatch(self):
        self.pacing["presentToPresentMs"] = {"62": 500}
        self.write_fixture()
        self.rejected("histogram_frame_count_mismatch")

    def test_reported_rate_must_agree_with_count_and_window(self):
        self.pacing["fpsOnScreen"] = 120
        self.write_fixture()
        self.rejected("reported_fps_frame_count_mismatch")

    def test_independent_panel_limit(self):
        self.write_fixture()
        self.rejected("frame_rate_exceeds_caller_panel_hz", hz=24)
        self.assertTrue(REPORT.report(self.directory, bucket_model="aosp-ceil-ms", hz=30)["valid"])

    def test_invalid_caller_hz(self):
        self.write_fixture()
        for value in (True, 0, -120, float("inf")):
            with self.subTest(value=value):
                self.rejected("invalid_caller_panel_hz", hz=value)

    def test_exactly_one_explicit_layer(self):
        for layers in (None, [], [""], ["a", "b"], [False]):
            with self.subTest(layers=layers):
                self.pacing["layers"] = layers
                self.write_fixture()
                self.rejected("expected_one_explicit_layer")

    def test_layer_must_match_hold_snapshot(self):
        self.write_fixture(hold_changes={"layers": ["Different layer"]})
        self.rejected("pacing_snapshot_mismatch:hold:layers")

    def test_missing_field(self):
        del self.pacing["fpsOnScreen"]
        self.write_fixture()
        self.rejected("missing_pacing_field:run:fpsOnScreen")

    def test_malformed_numeric_fields(self):
        for key, reason in (("seconds", "invalid_sampling_interval"),
                            ("frames", "invalid_frame_count"),
                            ("fpsOnScreen", "invalid_reported_fps")):
            original = self.pacing[key]
            for value in (True, -1, float("nan"), float("inf")):
                with self.subTest(key=key, value=value):
                    self.pacing[key] = value
                    self.write_fixture()
                    json.dumps(self.rejected(reason), allow_nan=False)
            self.pacing[key] = original

    def test_empty_zero_and_invalid_histograms(self):
        for histogram in ({}, {"33": 0}, {"1000": 900}, {"35": 900}, {"33": True}, {"33": -1},
                          {"33": float("inf")}, {"33.5": 900}, {"9999999": 900}):
            with self.subTest(histogram=histogram):
                self.pacing["presentToPresentMs"] = histogram
                self.write_fixture()
                reason = "invalid_histogram_bin" if histogram else "invalid_histogram"
                json.dumps(self.rejected(reason), allow_nan=False)

    def test_duplicate_keys_are_rejected(self):
        self.write_fixture()
        (self.directory / "pacing.json").write_text('{"ok": false, "ok": true}', encoding="utf-8")
        self.rejected("unreadable_or_invalid:pacing.json")

    def test_missing_hold_file(self):
        self.write_fixture()
        (self.directory / "hold.json").unlink()
        self.rejected("unreadable_or_invalid:hold.json")

    def test_cli_batch_status_and_read_only(self):
        self.write_fixture()
        good = subprocess.run([sys.executable, "-B", str(SCRIPT), "--bucket-model", "aosp-ceil-ms", str(self.directory)],
                              capture_output=True, text=True, check=True)
        self.assertTrue(json.loads(good.stdout)[0]["valid"])
        bad = self.directory / "bad"
        bad.mkdir()
        before = {path: path.read_bytes() for path in self.directory.glob("*.json")}
        batch = subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--bucket-model", "aosp-ceil-ms", "--hz", "120", str(self.directory), str(bad)],
            capture_output=True, text=True,
        )
        self.assertEqual(batch.returncode, 1)
        records = json.loads(batch.stdout)
        self.assertEqual([item["input_index"] for item in records], [1, 2])
        self.assertEqual([item["valid"] for item in records], [True, False])
        self.assertEqual({path: path.read_bytes() for path in self.directory.glob("*.json")}, before)
        self.assertEqual(list(bad.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
