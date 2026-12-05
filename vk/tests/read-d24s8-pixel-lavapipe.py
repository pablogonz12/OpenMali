#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Require the complete named software-rendered D24S8 receipt, not a generic pass."""
import json
from pathlib import Path
import sys

CASE = "msaa_load_d24s8_pixels"
MASKS = {1: 768, 2: 768, 4: 576, 8: 576, 15: 1920}
CONTROLS = {"clear_depth", "clear_stencil"}


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def validate(output):
    rows = [json.loads(line) for line in output.splitlines() if line.strip()]
    require(bool(rows) and all(type(row) is dict for row in rows), "malformed JSONL receipt")
    require(not any("fail" in r or "skipped" in r or r.get("ok") is False for r in rows),
            "failure or skip is not acceptance")
    require([r for r in rows if "pass" in r] == [{"pass": True}] and rows[-1].get("pass") is True,
            "missing or duplicated terminal pass")
    devices = [r["device"] for r in rows if "device" in r]
    require(len(devices) == 1 and isinstance(devices[0], str) and devices[0].lower().startswith("llvmpipe"),
            "not a unique lavapipe software device")
    named = [r for r in rows if r.get("test") == CASE]
    require(len(named) == 1 and named[0].get("ok") is True and named[0].get("pixels") == 20480
            and named[0].get("controls") == 2, "missing or incomplete named pixel result")
    masks = [r for r in rows if "pixel_mask" in r]
    require(len(masks) == len(MASKS) and {r["pixel_mask"] for r in masks} == MASKS.keys(),
            "missing or duplicate sample lanes")
    for r in masks:
        want = MASKS[r["pixel_mask"]]
        require(r.get("ok") is True and r.get("nonzero_reference") == want and r.get("nonzero_load") == want
                and r.get("expected_nonzero") == want, "unexpected lane coverage")
    controls = [r for r in rows if "pixel_control" in r]
    require(len(controls) == len(CONTROLS) and {r["pixel_control"] for r in controls} == CONTROLS,
            "missing or duplicate depth/stencil controls")
    require(all(r.get("ok") is True and r.get("nonzero") == 0 and r.get("rejected") == 1920 for r in controls),
            "bad depth/stencil clear control")


if __name__ == "__main__":
    try:
        validate(Path(sys.argv[1]).read_text())
    except (OSError, ValueError, TypeError, IndexError) as e:
        sys.exit(f"lavapipe D24S8 receipt rejected: {e}")
    print("ok offscreen D24S8 4x LOAD oracle on lavapipe: 20480 reference/LOAD pairs, 2 controls (software only)")
