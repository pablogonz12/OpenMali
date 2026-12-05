#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Short real-host rendering checks: test_headless.py /path/to/mdbench-native [--icd /path/to/host.so]."""
import json
import math
import subprocess
import sys

binary, *icd_args = sys.argv[1:]
common = [binary, *icd_args, "--scene", "megabonk", "--wsi", "headless", "--size", "64x64",
          "--frames", "6", "--warmup", "1", "--n", "8", "--groups", "1", "--shadow-size", "64",
          "--tex-size", "16", "--tex-layers", "2", "--max-draws", "16", "--max-groups", "2", "--readback", "1"]
for skip, uploads in (("", 0), ("shadow", 0), ("particles", 0), ("post", 0), ("shadow,particles,post", 0), ("", 1)):
    args = common + (["--mega-skip", skip] if skip else [])
    if uploads:
        args += ["--stream", str(uploads)]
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
    if record["mdbench"]["gpu_time_available"]:
        for field in ("shadow", "scene", "post"):
            assert record["mdbench"]["gpu_pass_ms"][field]["n"] == 6, (skip, field, record)
    print(f"headless {skip or 'full'} (uploads={uploads}): OK ({record['mdbench']['device']['name']})")
