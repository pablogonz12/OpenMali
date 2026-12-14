#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Short real-host rendering checks: test_headless.py /path/to/mdbench-native [--icd /path/to/host.so]."""
import json
import math
import subprocess
import sys

def isolated_material_witnesses(rgb):
    # At the fixed 64x64 test pose, the two upper cube regions have distinct
    # tints before the post pass. Broad channel margins and several cells per
    # region avoid a driver/version-specific pixel checksum. Minimum brightness
    # prevents the blue clear background from counting as a cube.
    left = (rgb[y * 16 + x] for y in range(2) for x in range(5))
    right = (rgb[y * 16 + x] for y in range(2) for x in range(7, 12))
    green = sum(g >= 48 and g >= r + 10 and g >= b + 16 for r, g, b in left)
    blue = sum(b >= 40 and b >= r + 12 and b >= g + 8 for r, g, b in right)
    return green, blue


def has_isolated_material_colors(rgb):
    return min(isolated_material_witnesses(rgb)) >= 4


binary, *icd_args = sys.argv[1:]
common = [binary, *icd_args, "--scene", "megabonk", "--wsi", "headless", "--size", "64x64",
          "--warmup", "1", "--n", "8", "--groups", "1", "--shadow-size", "64",
          "--tex-size", "16", "--tex-layers", "2", "--max-draws", "16", "--max-groups", "2", "--readback", "1"]
cases = (("", 0, False), ("shadow", 0, False), ("particles", 0, False), ("post", 0, False),
         ("shadow,particles,post", 0, False), ("", 1, False), ("", 0, True))
for skip, uploads, completed in cases:
    frames = 2 if completed else 6
    args = common + ["--frames", str(frames)] + (["--mega-skip", skip] if skip else [])
    if uploads:
        args += ["--stream", str(uploads)]
    if completed:
        args += ["--completed-headless"]
    result = subprocess.run(args, text=True, capture_output=True, timeout=120)
    diagnostics = result.stdout + "\n" + result.stderr
    assert "Validation Error:" not in diagnostics and "VUID-" not in diagnostics, (skip, diagnostics)
    records = [json.loads(line) for line in result.stdout.splitlines() if line.startswith('{"mdbench"')]
    assert result.returncode == 0 and len(records) == 1, (skip, result.returncode, result.stdout, result.stderr)
    record = records[0]
    measured = record["mdbench"]["measured_duration_s"]
    assert measured > 0 and math.isclose(record["mdbench"]["frames_measured"] / measured,
                                       record["mdbench"]["fps"], rel_tol=1e-5, abs_tol=0.001), record
    assert record["pass"] is True and record["mdbench"]["readback"]["nonclear_fraction"] > 0.001, (skip, record)
    assert record["mdbench"]["load"]["stream_uploads"] == uploads, (skip, uploads, record)
    if skip == "shadow,particles,post":
        # Reuse the already available scene-target grid. Other tests may read a
        # tonemapped image, and particles can hide a broken cube material.
        grid = bytes.fromhex(record["mdbench"]["readback"]["grid"])
        assert len(grid) == 16 * 9 * 3, (skip, "incomplete RGB grid", record)
        rgb = list(zip(grid[0::3], grid[1::3], grid[2::3]))
        assert has_isolated_material_colors(rgb), (skip, "missing cube color regions", isolated_material_witnesses(rgb))
        bad_grids = {
            "flat nonclear": rgb[:1] * len(rgb),
            "blue only": [(0, 0, b) for r, g, b in rgb],
            "green/blue swapped": [(r, b, g) for r, g, b in rgb],
        }
        for label, bad in bad_grids.items():
            assert not has_isolated_material_colors(bad), (label, isolated_material_witnesses(bad))
    if completed:
        evidence = record["mdbench"]["completed_headless"]
        assert evidence["frames"] == record["mdbench"]["frames_measured"] == frames, record
        assert evidence["duration_s"] > 0, record
        # Both intervals are stored to 9 decimal places. Completion may
        # coincide with the submit boundary when the queue is already idle.
        assert evidence["duration_s"] + 1e-8 >= measured, record
        assert math.isclose(frames / evidence["duration_s"], evidence["fps"],
                            rel_tol=1e-5, abs_tol=0.001), record
    else:
        assert "completed_headless" not in record["mdbench"], record
    if record["mdbench"]["gpu_time_available"]:
        for field in ("shadow", "scene", "post"):
            assert record["mdbench"]["gpu_pass_ms"][field]["n"] == frames, (skip, field, record)
    print(f"headless {skip or 'full'} (uploads={uploads}, completed={completed}): OK ({record['mdbench']['device']['name']})")
