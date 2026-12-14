#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Observe an already running Megabonk session. No launch, Steam edits or capability overrides."""
import argparse
import json
import math
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
APP = 3405340
ROUTES = ("linux-default", "linux-vulkan", "wined3d", "dxvk")


class Refused(Exception):
    pass


def require(condition, reason):
    if not condition:
        raise Refused(reason)


def verify(game, route):
    require(game["logOpen"], "live Unity Player.log unavailable")
    require(not game["forced"], "experimental capability override")
    require(game["ours"] and game["icd"] and not game["fallback"] and not game["conflicting"],
            "missing or conflicting OpenMali evidence")
    if route.startswith("linux-"):
        require(game["linux"] and game["fex"] and not game["wine"] and not game["dxvk"],
                "Linux x86_64 under FEX unverified")
        require(not game["otherForce"] and game["forceVulkan"] == (route == "linux-vulkan"),
                "Unity launch flags differ from requested route")
        require(game["api"] in ("opengl", "vulkan"), "unknown Linux graphics API")
        if route == "linux-vulkan":
            require(game["api"] == "vulkan", "Unity did not select Vulkan")
        require(game["api"] != "vulkan" or not game["zink"], "contradictory Vulkan renderer")
    else:
        require(not game["linux"] and game["api"] == "d3d11", "Windows D3D11 unverified")
        if route == "wined3d":
            require(game["wine"] and game["zink"] and not game["dxvk"], "WineD3D over Zink unverified")
        else:
            require(game["dxvk"] and not game["wine"] and not game["zink"], "DXVK unverified")


def snapshot(call, route):
    session = call("state")["session"]
    focus = session.get("focus") or {}
    require(session.get("running") is True and session.get("phase") == "READY" and
            not session.get("suspended") and session.get("id") and focus.get("focusedApp") == APP and
            APP in (focus.get("focusableApps") or []), "no focused Megabonk session")
    temp = call("thermal")["batteryC"]
    require(type(temp) in (float, int) and 0 < temp < 38, "battery temperature unavailable or out of range")
    probe = (HERE / "route_guest.py").read_text()
    response = call("guest", "--timeout", "30", "--", "python3", "-c", probe)
    require(response["exitCode"] == 0, "guest inspection failed")
    games = json.loads(response["stdout"]["text"])
    require(isinstance(games, list) and len(games) == 1, "need exactly one matching Unity process")
    game = games[0]
    verify(game, route)
    return session["id"], game, temp


def pacing(data, seconds):
    layers, rates = data["layers"], data["refreshRates"]
    require(isinstance(layers, list) and len(layers) == 1 and "droiddeck_wayland_game" in layers[0],
            "ambiguous or fallback layer")
    require(isinstance(rates, list) and len(rates) == 1 and type(rates[0]) is int and rates[0] > 0,
            "ambiguous refresh rate")
    frames, elapsed = data["frames"], data["seconds"]
    require(type(frames) is int and frames > 1 and type(elapsed) in (int, float) and
            math.isfinite(elapsed) and seconds - 0.1 <= elapsed <= seconds + 5, "invalid observation window")
    hist = data["presentToPresentMs"]
    require(isinstance(hist, dict) and hist and all(re.fullmatch(r"[0-9]{1,6}", k)
            and type(v) is int and v > 0 for k, v in hist.items()), "invalid interval histogram")
    require(0 < sum(hist.values()) <= frames and frames <= (elapsed + .1) * rates[0] + 1,
            "inconsistent frame or interval count")
    return dict(layerUpdates=frames, elapsedSeconds=elapsed, refreshHz=rates[0],
                layerUpdatesPerSecond=round(frames / elapsed, 2), presentToPresentMs=hist)


def capture(call, route, seconds):
    sid, before, start = snapshot(call, route)
    window = call("pacing", "--seconds", str(seconds))
    sid2, after, end = snapshot(call, route)
    count = after.pop("unsupportedShaderLines")
    require(before.pop("unsupportedShaderLines") <= count and sid == sid2 and before == after,
            "process, session, log or renderer changed")
    return dict(route=route, unityApi=after["api"], unsupportedShaderLines=count,
                batteryC=[start, end], **pacing(window, seconds))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("route", choices=ROUTES)
    parser.add_argument("--alias", default="x8")
    parser.add_argument("--serial", help="must match the farm alias for capture")
    parser.add_argument("--seconds", type=int, default=30)
    parser.add_argument("--capture", action="store_true", help="sample the focused game and reset SurfaceFlinger timestats")
    args = parser.parse_args()
    if not 5 <= args.seconds <= 120 or not re.fullmatch(r"[A-Za-z0-9_-]+", args.alias):
        parser.error("use 5 to 120 seconds and a simple device alias")
    if not args.capture:
        print(json.dumps(dict(dryRun=True, route=args.route, seconds=args.seconds, steamApp=APP)))
        return 0
    if not args.serial:
        parser.error("capture needs an explicit --serial")
    farm = Path(os.environ.get("MALI_FARM_STATE", Path.home() / ".local/state/mali-farm"))
    ctl = Path(os.environ.get("DROIDDECKCTL", Path.home() / "Projects/mali-gaming/tools/droiddeckctl"))
    try:
        require(not (farm / "disabled" / args.alias).exists(), "device disabled")
        env = dict(os.environ)
        for key in ("ADB_SERIAL", "ANDROID_SERIAL"):
            env.pop(key, None)
        serial = subprocess.run(["bash", str(HERE.parent / "dev-serial"), args.alias], env=env,
                                text=True, capture_output=True, check=True, timeout=10).stdout.strip()
        require(serial == args.serial, "serial differs from farm device")

        def call(*cmd):
            result = subprocess.run([sys.executable, "-I", str(ctl), "--serial", serial, *cmd],
                                    env=env, text=True, capture_output=True, check=True,
                                    timeout=args.seconds + 150)
            data = json.loads("\n".join(line for line in result.stdout.splitlines()
                                        if not line.startswith("Resolved ADB")))
            require(data.get("ok") is True and data.get("deviceSerial") == serial, "unverified device response")
            return data

        print(json.dumps(capture(call, args.route, args.seconds), sort_keys=True, allow_nan=False))
        return 0
    except Refused as exc:
        print("REFUSED", exc, file=sys.stderr)
    except (OSError, ValueError, TypeError, KeyError, AttributeError, subprocess.SubprocessError):
        print("REFUSED missing or malformed device evidence", file=sys.stderr)
    return 3


if __name__ == "__main__":
    sys.exit(main())
