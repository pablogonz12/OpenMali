#!/usr/bin/env python3
"""Fixture test: bench2 metrics()/agg() carry 1% low, >25 ms and >50 ms, and report() prints them for offscreen runs too."""
import importlib.machinery, importlib.util, json, os, sys, tempfile, unittest
from pathlib import Path
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
ld = importlib.machinery.SourceFileLoader("bench2mod", os.path.join(HERE, "bench2"))
B = importlib.util.module_from_spec(importlib.util.spec_from_loader("bench2mod", ld))
ld.exec_module(B)


def run(fps, low, o25, o50):
    return {"pass": True, "mdbench": {"fps": fps, "fps_1pct_low": low, "over_25ms": o25, "over_50ms": o50, "frames_measured": 100,
            "cpu_ms": {"record": {"mean": 0.5}, "submit": {"mean": 0.25}}, "gpu_ms": {"mean": 1.5},
            "frame_time_ms": {"all": {"p50": 2.0, "p99": 9.0}}, "present_mode": "mailbox", "swapchain_images": 0, "width": 1280, "height": 720,
            "config": {"frames_in_flight": 2}, "device": {"driver_info": "x"}, "load": {"draws": 3000}}}


class T(unittest.TestCase):
    def test_metrics_and_agg(self):
        ms = [B.metrics(run(500, 80, 7, 3), "ours"), B.metrics(run(520, 90, 5, 1), "ours"), B.metrics(run(510, 85, 6, 2), "ours")]
        self.assertEqual((ms[0]["over25"], ms[0]["over50"], ms[0]["low1"]), (7, 3, 80))
        a = B.agg(ms)
        self.assertEqual((a["low1"], a["over25"], a["over50"]), (85, 6, 2))

    def test_agg_cached_record_without_over25(self):
        old = B.metrics(run(500, 80, 7, 3), "ours")
        del old["over25"]   # record cached before over25 existed
        a = B.agg([old, B.metrics(run(520, 90, 5, 1), "ours")])
        self.assertIsNone(a["over25"])                      # partial sample: not reported as the run median
        self.assertEqual(a["low1"], 85)
        self.assertIsNone(B.agg([old])["over25"])

    def test_report_has_offscreen_columns(self):
        pres = dict(fps=300.0, low1=70.0, over25=1, over50=0, cpu_ms=1.0, gpu_ms=2.0)
        off = dict(fps=600.0, low1=123.4, over25=11, over50=22, cpu_ms=0.5, gpu_ms=1.0)
        row = {"date": "2026-11-19", "phone": "px", "class": "v13", "driver": "ours", "version": "abc", "commit": "abc", "variant": "triangle-3k",
               "bench": "triangle", "presented": pres, "offscreen": off, "best_settings": "s"}
        cube = dict(row, phone="cube-complete", variant="cube-720p", bench="cube",
                    presented=dict(pres, fps=420.0), offscreen=dict(off, fps=840.0))
        with tempfile.TemporaryDirectory() as d:
            jl, md = os.path.join(d, "r.jsonl"), os.path.join(d, "R.md")
            with open(jl, "w") as out:
                out.writelines(json.dumps(receipt) + "\n" for receipt in (row, cube))
            pending = os.path.join(d, "pending.json")
            with open(pending, "w") as out:
                json.dump({"pending-fixture": "needs a focus recheck", "px": "a later receipt is pending"}, out)
            old = (B.JSONL, B.MD, B.MENU, B.PENDING)
            B.JSONL, B.MD, B.MENU, B.PENDING = jl, md, os.path.join(d, "none.jsonl"), pending
            try:
                B.report()
            finally:
                B.JSONL, B.MD, B.MENU, B.PENDING = old
            t = open(md).read()
        self.assertIn("off 1% low | off >25 ms | off >50 ms", t)
        self.assertIn("FPS is benchmark throughput, not displayed frame cadence.", t)
        self.assertEqual(t.count("## Pending by phone"), 1)
        self.assertIn("Workload, variant, and driver scope are not recorded.", t)
        self.assertEqual(t.count("- pending-fixture: needs a focus recheck"), 1)
        self.assertEqual(t.count("- px: a later receipt is pending"), 1)
        self.assertNotIn("| pending-fixture |", t)
        for alias, variant, presented_fps, offscreen_fps in (
            ("px", "triangle-3k", "300.0", "600.0"),
            ("cube-complete", "cube-720p", "420.0", "840.0"),
        ):
            with self.subTest(alias=alias):
                metric_row, = [line for line in t.splitlines() if line.startswith(f"| {alias} |")]
                self.assertIn(f"| {variant} | {presented_fps} |", metric_row)
                self.assertIn(f"| {offscreen_fps} | 123.4 | 11 | 22 | 0.50 | 1.00 |", metric_row)
                self.assertEqual(metric_row.count("|"), 19)


    def test_report_only_binds_all_paths_before_device_discovery(self):
        names = ("results.jsonl", "menu.jsonl", "pending.json", "RESULTS.md")
        for explicit_output in (False, True):
            with self.subTest(explicit_output=explicit_output), tempfile.TemporaryDirectory() as d:
                default, out = Path(d, "bench"), Path(d, "out")
                selected, other = (out, default) if explicit_output else (default, out)
                contents = ("", "", "{}", "original report\n")
                for folder in (default, out):
                    folder.mkdir()
                    for name, value in zip(names, contents):
                        (folder / name).write_text(value, encoding="utf-8")
                cli = ["bench2", "--report"] + (["--out", str(out)] if explicit_output else [])
                original_report = B.report
                defaults = dict(zip(("JSONL", "MENU", "PENDING", "MD"),
                                    (str(default / name) for name in names)))

                def check_report():
                    self.assertEqual((B.JSONL, B.MENU, B.PENDING, B.MD),
                                     tuple(str(selected / name) for name in names))
                    return original_report()

                denied = AssertionError("report-only must not touch devices")
                with mock.patch.object(sys, "argv", cli), \
                     mock.patch.multiple(B, **defaults, RAW=str(default / "raw"),
                                         WAIT=[0], COMMIT=[None], REF=[None]), \
                     mock.patch.object(B, "report", side_effect=check_report) as report, \
                     mock.patch.object(B.L, "load_devices", side_effect=denied), \
                     mock.patch.object(B.L, "load_config", side_effect=denied), \
                     mock.patch.object(B, "Phone", side_effect=denied):
                    B.main()
                    report.assert_called_once_with()
                self.assertNotEqual((selected / "RESULTS.md").read_text(encoding="utf-8"), contents[-1])
                self.assertEqual((other / "RESULTS.md").read_text(encoding="utf-8"), contents[-1])

    def test_report_distinguishes_complete_partial_and_unknown_repeats(self):
        inputs = (
            ("full", 5, 5, 5, "complete repeats: presented 5/5, offscreen 5/5"),
            ("presented-partial", 5, 1, 5, "partial repeats: presented 1/5, offscreen 5/5"),
            ("offscreen-partial", 5, 5, 2, "partial repeats: presented 5/5, offscreen 2/5"),
            ("known-short", 5, 0, None, "partial repeats: presented 0/5, offscreen ?/5"),
            ("missing-arm", 5, 5, None, "unknown repeats: presented 5/5, offscreen ?/5"),
            ("old-no-total", None, 1, 2, "unknown repeats: presented 1/?, offscreen 2/?"),
            ("old-neither", None, None, None, "unknown repeats: presented ?/?, offscreen ?/?"),
            ("invalid-count", 5, True, 6, "unknown repeats: presented ?/5, offscreen ?/5"),
        )
        def row(label, reps, presented, offscreen):
            metrics = {"fps": 300.0, "low1": 70.0, "over25": 1, "over50": 0, "cpu_ms": 1.0, "gpu_ms": 2.0}
            pres, off = dict(metrics), dict(metrics)
            if presented is not None:
                pres["n"] = presented
            if offscreen is not None:
                off["n"] = offscreen
            data = {"date": "2026-11-19", "phone": "px", "class": "v13", "driver": "ours", "version": "abc",
                    "commit": "abc", "variant": label, "bench": "triangle", "presented": pres,
                    "offscreen": off, "best_settings": "s"}
            if reps is not None:
                data["reps"] = reps
            return data

        with tempfile.TemporaryDirectory() as d:
            jl, md = os.path.join(d, "repeat-fixtures.jsonl"), os.path.join(d, "R.md")
            with open(jl, "w") as out:
                out.writelines(json.dumps(row(label, reps, presented, offscreen)) + "\n"
                               for label, reps, presented, offscreen, _ in inputs)
            old = (B.JSONL, B.MD, B.MENU, B.PENDING)
            B.JSONL, B.MD, B.MENU, B.PENDING = jl, md, os.path.join(d, "none.jsonl"), os.path.join(d, "none.json")
            try:
                B.report()
            finally:
                B.JSONL, B.MD, B.MENU, B.PENDING = old
            with open(md) as report:
                text = report.read()
        for label, _, _, _, expected in inputs:
            with self.subTest(label=label):
                line, = [v for v in text.splitlines() if v.startswith("| px") and f"| {label} |" in v]
                self.assertIn(f"| s ({expected}) |", line)
                self.assertEqual(line.count("|"), 19)


if __name__ == "__main__":
    unittest.main()
