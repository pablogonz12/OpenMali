#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Short real-host rendering checks: test_headless.py /path/to/mdbench-native [--icd /path/to/host.so]."""
import json
import math
import subprocess
import sys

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
