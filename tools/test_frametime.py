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

    def run_cli(self, outcomes, health=(None, None), directory=None, explicit=True):
        # No real bench2 import or process: every Phone operation is a fake.
        with tempfile.TemporaryDirectory() if directory is None else contextlib.nullcontext(directory) as tmp:
            out = Path(tmp) / "run.json"
            previous = set(Path(tmp).glob("frametime-*.json"))
            fake_artifact = str(Path(tmp) / "stub")
            Path(fake_artifact).touch()
            ph = Mock(root=tmp, alias="fake")
            ph.admit.return_value = None
            ph.focus_ok.return_value = True, None
            ph.push.side_effect = ["a" * 64, "b" * 64, "c" * 64]
            ph.session.return_value = True
            ph.health.side_effect = health
            ph.run.side_effect = outcomes
            dev = {"alias": "fake"}
            backend = SimpleNamespace(Phone=Mock(return_value=ph), MDB=fake_artifact,
                                      L=SimpleNamespace(load_devices=lambda: ({}, {"fake": dev}),
                                                        load_config=dict))
            argv = ["frametime", "fake", "--only", "full,offscreen", "--so",
                    fake_artifact, "--label", "repeat"]
            if explicit:
                argv.extend(["--out", str(out)])
            default_output = FT.default_output
            with patch.object(FT, "load_bench2", return_value=backend), patch.object(sys, "argv", argv), \
                    patch.object(FT, "source_checkout", return_value={"commit": "d" * 40, "dirty": False}), \
                    patch.object(FT, "default_output", side_effect=lambda run: default_output(run, tmp)):
                with contextlib.redirect_stdout(io.StringIO()):
                    result = FT.main()
            if not explicit:
                created = set(Path(tmp).glob("frametime-*.json")) - previous
                self.assertEqual(len(created), 1)
                out = created.pop()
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
        self.assertTrue(receipt["complete"])
        self.assertEqual(receipt["so_sha"], "c" * 64)
        self.assertEqual(receipt["mdbench_sha256"], "a" * 64)
        self.assertEqual(receipt["reaper_sha256"], "b" * 64)
        self.assertEqual(receipt["source_checkout"], {"commit": "d" * 40, "dirty": False})
        self.assertEqual(set(receipt["runner_sha256"]), {"frametime", "bench2"})
        self.assertTrue(all(len(digest) == 64 for digest in receipt["runner_sha256"].values()))
        self.assertEqual(receipt["raw_results"], {"full": res(3.0), "offscreen": res(3.0)})
        self.assertEqual(receipt["variants"]["offscreen"], dict(FT.variants("1920x1080", 120)["offscreen"], env=[]))
        self.assertTrue(receipt["date"].endswith("+00:00"))

    def test_same_label_same_time_keeps_complete_and_partial_receipts(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(FT.datetime, "datetime") as clock:
            clock.now.return_value.isoformat.return_value = "2026-01-01T00:00:00+00:00"
            status, first, _ = self.run_cli(((res(3.0), ""), (res(3.0), "")), directory=tmp, explicit=False)
            original = {p: p.read_bytes() for p in Path(tmp).glob("frametime-*.json")}
            status2, second, _ = self.run_cli(((res(4.0), ""), (None, "no data")), directory=tmp, explicit=False)
            self.assertEqual((status, status2), (0, 1))
            self.assertEqual(len(list(Path(tmp).glob("frametime-*.json"))), 2)
            self.assertNotEqual(first["run_id"], second["run_id"])
            self.assertEqual(first["date"], second["date"])
            self.assertFalse(second["complete"])
            for path, data in original.items():
                self.assertEqual(path.read_bytes(), data)

    def test_explicit_existing_output_is_rejected_before_backend_loading(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "existing.json"
            out.write_text("prior evidence")
            with patch.object(FT, "load_bench2") as loader, \
                    patch.object(sys, "argv", ["frametime", "fake", "--out", str(out)]), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as exc:
                FT.main()
            self.assertEqual(exc.exception.code, 2)
            loader.assert_not_called()
            self.assertEqual(out.read_text(), "prior evidence")

    def test_atomic_publication_never_replaces_existing_file_or_symlink(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "existing.json"
            FT.write_receipt(str(out), {"evidence": "first"})
            alias = Path(tmp) / "alias.json"
            alias.symlink_to(out)
            for path in (out, alias):
                with self.assertRaises(FileExistsError):
                    FT.write_receipt(str(path), {"evidence": "second"})
            self.assertEqual(json.loads(out.read_text()), {"evidence": "first"})
            self.assertEqual(set(Path(tmp).iterdir()), {out, alias})

    def test_serialization_failure_does_not_publish_partial_receipt(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "new.json"
            with self.assertRaises(TypeError):
                FT.write_receipt(str(out), {"invalid": object()})
            self.assertEqual(list(Path(tmp).iterdir()), [])

    def test_default_filename_keeps_label_as_text_without_paths(self):
        run = {"device": "fake", "label": "../../repeat/label", "run_id": "a" * 32, "so_sha": "b" * 64}
        out = Path(FT.default_output(run, "/tmp"))
        self.assertEqual(out.parent, Path("/tmp"))
        self.assertTrue(out.name.endswith("-" + "a" * 32 + ".json"))

    def test_summary_warns_on_workload_mismatch_and_legacy_receipts(self):
        first = {"rows": {}, "device": "fake", "mdbench_sha256": "a" * 64,
                 "variants": {"full": {}}, "size": "1920x1080", "hz": 120, "secs": 8}
        with contextlib.redirect_stdout(io.StringIO()) as output:
            FT.table([first, dict(first, mdbench_sha256="b" * 64, secs=16)])
        self.assertIn("mdbench_sha256, secs", output.getvalue())
        with contextlib.redirect_stdout(io.StringIO()) as output:
            FT.table([first, {"rows": {}}])
        self.assertIn("legacy receipt lacks", output.getvalue())

    def test_actual_present_mode_survives_summary_row(self):
        for actual, requested in (("fifo", "mailbox"), ("mailbox", "mailbox"), ("none(headless)", "mailbox")):
            with self.subTest(actual=actual, requested=requested):
                raw = res(3.0)
                raw["mdbench"].update(present_mode=actual, present_mode_requested=requested)
                row = FT.row(raw)
                self.assertEqual(row["present_mode"], actual)
                self.assertEqual(row["present_mode_requested"], requested)
                with contextlib.redirect_stdout(io.StringIO()) as output:
                    FT.table([{"rows": {"mailbox": row}}])
                self.assertIn(f"actual={actual} requested={requested}", output.getvalue())
                self.assertEqual("(fallback)" in output.getvalue(), actual == "fifo")

    def test_legacy_summary_uses_raw_measurement_and_never_uses_variant_name(self):
        row = FT.row(res(3.0))
        row.pop("present_mode", None)
        row.pop("present_mode_requested", None)
        run = {"rows": {"mailbox": row}, "variants": {"mailbox": {"mode": "mailbox"}}}
        with contextlib.redirect_stdout(io.StringIO()) as output:
            FT.table([run])
        self.assertIn("actual=unknown requested=unknown", output.getvalue())
        old = res(3.0)
        old["mdbench"].update(present_mode="fifo", present_mode_requested="mailbox")
        with contextlib.redirect_stdout(io.StringIO()) as output:
            FT.table([dict(run, raw_results={"mailbox": old})])
        self.assertIn("actual=fifo requested=mailbox (fallback)", output.getvalue())

    def test_summary_warns_on_actual_mode_mismatch_even_when_requests_match(self):
        template = {"device": "synthetic", "mdbench_sha256": "a" * 64, "size": "1280x720",
                    "hz": 120, "secs": 8, "variants": {"mailbox": {"mode": "mailbox"}}}
        raw = res(3.0)
        raw["mdbench"].update(present_mode="fifo", present_mode_requested="mailbox")
        rows = {"mailbox": {"present_mode_requested": "mailbox"}}
        legacy_fifo = dict(template, rows=rows, raw_results={"mailbox": raw})
        mailbox = dict(template, rows={"mailbox": dict(rows["mailbox"], present_mode="mailbox")})
        with contextlib.redirect_stdout(io.StringIO()) as output:
            FT.table([legacy_fifo, mailbox])
        self.assertIn("Comparison warning: differing actual presentation modes: mailbox (fifo vs mailbox)",
                      output.getvalue())
        self.assertNotIn("differing workload/provenance fields", output.getvalue())

    def test_summary_ignores_unknown_and_nonshared_modes(self):
        template = {"device": "synthetic", "mdbench_sha256": "a" * 64,
                    "variants": {"mailbox": {"mode": "mailbox"}, "offscreen": {"mode": "mailbox"}}}
        a = dict(template, rows={"mailbox": {"present_mode": "fifo", "present_mode_requested": "mailbox"}})
        b = dict(template, rows={"mailbox": {"present_mode_requested": "mailbox"},
                                "offscreen": {"present_mode": "none(headless)"}})
        with contextlib.redirect_stdout(io.StringIO()) as output:
            FT.table([a, b, a])
        self.assertNotIn("Comparison warning", output.getvalue())

    def test_variants_args(self):
        v = FT.variants("1920x1080", 120)
        self.assertIn("--mega-scissor-px 64", v["scissor64"]["scene"])
        self.assertEqual(v["offscreen"]["wsi"], "--wsi headless")
        self.assertIn("--target-hz 120", v["full"]["scene"])


if __name__ == "__main__":
    unittest.main()
