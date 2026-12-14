#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import route_guest as guest
import route_probe as probe

DEVICE = "Mali-G925 MC11 (mali-own)"


def process(root, route):
    proc = root / "123"
    proc.mkdir(exist_ok=True)
    linux = route.startswith("linux-")
    cmd = ["FEX", "/game/Megabonk.x86_64"] if linux else ["C:\\Games\\Megabonk.exe"]
    if route == "linux-vulkan":
        cmd.append("-force-vulkan")
    (proc / "cmdline").write_bytes(("\0".join(cmd) + "\0").encode())
    (proc / "stat").write_text("123 (game) S " + "0 " * 18 + "4221 0")
    (proc / "environ").write_bytes(b"SteamAppId=3405340\0PRIVATE=private_data\0")
    maps = "/game/UnityPlayer.so\n/usr/bin/FEX\n" if linux else "/game/UnityPlayer.dll\n"
    if route == "wined3d":
        maps += "/wine/wined3d.dll\n"
    (proc / "maps").write_text(maps + "/usr/lib/libvulkan_mali.so\n")
    (proc / "exe").symlink_to("/usr/bin/FEX" if linux else "/usr/bin/wine64")
    (proc / "fd").mkdir()
    api = {"linux-default": "4.6 (Core Profile) Mesa", "linux-vulkan": "Vulkan 1.3"}.get(route, "Direct3D 11.0 [level 10.1]")
    renderer = "zink Vulkan 1.3 (" + DEVICE + ")" if route in ("linux-default", "wined3d") else DEVICE
    (root / "Player.log").write_text(f"Version: {api}\nRenderer: {renderer}\nShader x is not supported\n")
    (proc / "fd/4").symlink_to(root / "Player.log")
    if route == "dxvk":
        (root / "Megabonk_d3d11.log").write_text("info:  DXVK: v2.6.1")
        (proc / "fd/5").symlink_to(root / "Megabonk_d3d11.log")
    return proc


def controller(root, change=None):
    calls = []

    def call(op, *args):
        calls.append(op)
        if op == "state":
            return {"session": dict(id="one", phase="READY", running=True,
                                    focus=dict(focusedApp=probe.APP, focusableApps=[probe.APP]))}
        if op == "thermal":
            return {"batteryC": 34.0}
        if op == "guest":
            return dict(exitCode=0, stdout={"text": json.dumps(guest.collect(root))})
        if op == "pacing":
            if change:
                change()
            return dict(layers=["droiddeck_wayland_game"], seconds=30.2, frames=3020,
                        presentToPresentMs={"8": 2000, "14": 1019}, refreshRates=[120])
        raise AssertionError(op)
    return call, calls


class TestProbe(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def test_routes(self):
        for route in probe.ROUTES:
            with self.subTest(route=route), tempfile.TemporaryDirectory() as d:
                root = Path(d)
                process(root, route)
                call, calls = controller(root)
                result = probe.capture(call, route, 30)
                self.assertEqual(result["layerUpdatesPerSecond"], 100)
                self.assertEqual(result["unsupportedShaderLines"], 1)
                self.assertEqual(calls, ["state", "thermal", "guest", "pacing", "state", "thermal", "guest"])
                self.assertNotIn("private_data", json.dumps(guest.collect(root)))
                self.assertNotIn("fps", json.dumps(result).lower())

    def test_wrong_game_and_stale_log(self):
        proc = process(self.root, "linux-vulkan")
        (proc / "fd/4").unlink()
        prev = self.root / "Player-prev.log"
        prev.write_text((self.root / "Player.log").read_text())
        (proc / "fd/4").symlink_to(prev)
        call, calls = controller(self.root)
        with self.assertRaises(probe.Refused):
            probe.capture(call, "linux-vulkan", 30)
        self.assertNotIn("pacing", calls)
        (proc / "environ").write_bytes(b"SteamAppId=769\0")
        self.assertEqual(guest.collect(self.root), [])

    def test_reject_ambiguous_evidence(self):
        process(self.root, "linux-vulkan")
        g = guest.collect(self.root)[0]
        for change in (dict(api="opengl"), dict(ours=False), dict(fex=False), dict(icd=False), dict(forced=True),
                       dict(conflicting=True), dict(otherForce=True), dict(forceVulkan=False), dict(fallback=True)):
            with self.subTest(change=change), self.assertRaises(probe.Refused):
                probe.verify(dict(g, **change), "linux-vulkan")
        for route in ("wined3d", "dxvk", "linux-default"):
            with self.assertRaises(probe.Refused):
                probe.verify(g, route)

    def test_probe_is_not_an_api(self):
        fields = guest.graphics("Probing Vulkan\nRenderer: zink Vulkan 1.3 (" + DEVICE + ")")
        self.assertEqual(fields["api"], "unknown")
        self.assertFalse(guest.graphics("Renderer: Mali-G925 MC11 (mali-own, fake backend)")["ours"])
        self.assertFalse(guest.graphics("Renderer: " + DEVICE + "\nRenderer: llvmpipe")["ours"])

    def test_wrong_process_after_capture(self):
        proc = process(self.root, "linux-default")
        stat = proc / "stat"
        call, calls = controller(self.root, lambda: stat.write_text(stat.read_text().replace("4221", "4222")))
        with self.assertRaises(probe.Refused):
            probe.capture(call, "linux-default", 30)
        self.assertIn("pacing", calls)

    def test_focus_loss_and_thermal(self):
        process(self.root, "linux-vulkan")
        for case in ("thermal", "focus"):
            call, calls = controller(self.root)

            def bad(op, *args):
                value = call(op, *args)
                if case == "thermal" and op == "thermal":
                    value["batteryC"] = 38
                if case == "focus" and op == "state" and "pacing" in calls:
                    value["session"]["focus"]["focusedApp"] = 769
                return value
            with self.assertRaises(probe.Refused):
                probe.capture(bad, "linux-vulkan", 30)
            self.assertEqual("pacing" in calls, case == "focus")

    def test_no_rate_with_bad_window(self):
        window = controller(self.root)[0]("pacing")
        for change in (dict(seconds=2), dict(seconds=float("nan")), dict(frames=9000), dict(layers=["SurfaceView"]),
                       dict(refreshRates=[60, 120]), dict(layers=["droiddeck_wayland_game", "other"]),
                       dict(presentToPresentMs={}), dict(presentToPresentMs={"8": -1})):
            with self.subTest(change=change), self.assertRaises(probe.Refused):
                probe.pacing(dict(window, **change), 30)

    def test_no_device_default(self):
        out = subprocess.check_output([sys.executable, "-I", str(HERE / "route_probe.py"), "linux-default"], env={})
        self.assertTrue(json.loads(out)["dryRun"])


if __name__ == "__main__":
    unittest.main()
