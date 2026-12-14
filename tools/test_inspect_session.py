#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline Steam WebHelper checks. No ADB connection."""
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest

app = runpy.run_path(str(Path(__file__).with_name("inspect-session")))
MENU = dict(id=11, running=True, phase="READY", focus={"focusedApp": 769})


class SteamTest(unittest.TestCase):
    def test_guest_switches(self):
        with tempfile.TemporaryDirectory() as d:
            for i, args in enumerate((["gamescope", "--disable-gpu"],
                                      ["steamwebhelper", "--use-angle=vulkan", "--in-process-gpu", "--private=xyz"],
                                      ["steamwebhelper", "--type=gpu-process", "--disable-gpu-compositing"])):
                proc = Path(d, str(i + 100))
                proc.mkdir()
                (proc / "cmdline").write_bytes(("\0".join(args) + "\0").encode())
                (proc / "stat").write_text("111 (process) S 1")
                (proc / "maps").write_text("0-1 r-xp 0 00:01 1 /lib/libvulkan_mali.so")
            script = app["GUEST_SCRIPT"].replace("/proc", d)
            data = subprocess.check_output([sys.executable, "-I", "-B", "-c", script], text=True)
            self.assertNotIn("private", data)
            result = app["cef_summary"](json.loads(data), "ANGLE Vulkan (mali-own)")
            self.assertEqual(result["helpers"], 2)
            self.assertTrue(result["gpuChild"] and result["inProcessGpu"])
            self.assertNotIn("--disable-gpu", result["switches"])
            self.assertIn("--use-angle=vulkan", result["switches"])
            self.assertEqual(result["webgl"], "mali-own")
            self.assertEqual(result["compositor"], "disable-flag-observed")

    def test_compositing_is_independent(self):
        helpers = [dict(role="webhelper gpu-process", libs=["libvulkan_mali.so"], verdict="OURS")]
        for renderer, outcome in (("ANGLE (mali-own)", "mali-own"), ("ANGLE SwiftShader", "software"),
                                  ("llvmpipe", "software"), ("no webgl", "unavailable"), (None, "unavailable")):
            result = app["cef_summary"](helpers, renderer)
            self.assertEqual(result["compositor"], "unverified")
            self.assertEqual(result["webgl"], outcome)

    def test_no_menu(self):
        for state in (dict(MENU, focus={"focusedApp": 3405340}), dict(MENU, suspended=True), {}):
            pc, err, raf = app["sample_menu"]("demo", state, lambda *_: self.fail("unexpected call"))
            self.assertTrue(err)
            self.assertIsNone(pc)
            self.assertIsNone(raf)

    def test_parallel_sample(self):
        for sid in (11, 12):
            barrier = threading.Barrier(2, timeout=5)

            def stub(args, serial):
                self.assertEqual(serial, "demo")
                if args[0] == "state":
                    return dict(ok=True, session=dict(MENU, id=sid)), ""
                barrier.wait()
                if args[0] == "pacing":
                    return dict(ok=True, frames=173), ""
                self.assertEqual(args[:4], ["cdp", "eval", "--target", "MainMenu"])
                return dict(ok=True, value=json.dumps(dict(count=240, elapsed=2000, longest=9))), ""

            pc, err, raf = app["sample_menu"]("demo", MENU, stub)
            if sid == 11:
                self.assertEqual(pc["frames"], 173)
                self.assertEqual(raf["callbacksPerSecond"], 120.0)
            else:
                self.assertTrue(err)
                self.assertIsNone(pc)
                self.assertIsNone(raf)

    def test_bad_rate(self):
        for value in (None, "{", "null", "[]", '{"count":true,"elapsed":2000,"longest":100}',
                      '{"count":100,"elapsed":2000,"longest":1}', '{"count":1,"elapsed":NaN,"longest":2}'):
            self.assertIsNone(app["menu_rate"](dict(ok=True, value=value)))

    @unittest.skipUnless(shutil.which("node"), "optional JS callback simulation needs node")
    def test_page_sampling(self):
        for scenario in ("visible", "hidden", "stalled"):
            js = """
let tick, timer, document={visibilityState:'visible'};
const requestAnimationFrame=f=>{tick=f; return 1}, cancelAnimationFrame=()=>{};
const setTimeout=f=>{timer=f; return 2}, clearTimeout=()=>{};
const result = """ + app["RAF_JS"] + """
tick(500);
if (process.argv[1] === "stalled") timer();
else {
  if (process.argv[1] === "hidden") document.visibilityState = 'hidden';
  for(let i=1;i<=200;++i) tick(500+i*10);
}
result.then(value=>console.log(value));
"""
            value = subprocess.check_output(["node", "-e", js, scenario], text=True, timeout=5)
            raf = app["menu_rate"](dict(ok=True, value=value))
            if scenario == "visible":
                self.assertEqual(raf["callbacksPerSecond"], 100)
                self.assertEqual(raf["maxGapMs"], 10)
            else:
                self.assertIsNone(raf)


if __name__ == "__main__":
    unittest.main()
