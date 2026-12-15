# SPDX-License-Identifier: MIT
"""Temporary paired CPU measurements for the validation branch only."""
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import sys

client = Path("vk/out/arm64-ci/t_vk_draw")
drivers = dict(zip(("previous", "earlier", "inline", "inline_overwrite", "inline_recycle", "candidate"), map(Path, sys.argv[1:]), strict=True))
cpu = min(os.sched_getaffinity(0))
os.sched_setaffinity(0, {cpu})
env = {k: v for k, v in os.environ.items() if not k.startswith("MALI_")}
env.update(MALI_BACKEND="fake", MALI_FAKE_GPU="v13", MALI_DXVK_NO_STATS="1")
digest = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
print(json.dumps({"client": digest(client), "drivers": {k: digest(v) for k, v in drivers.items()},
                  "cpu": cpu, "env": {k: v for k, v in env.items() if k.startswith("MALI_")}}), flush=True)
for draws, frames in [(3000, 100), (300, 500), (30, 1000)]:
    env.update(MALI_DXVK_DRAWS=str(draws), MALI_DXVK_REPS=str(frames))
    samples = {key: [] for key in drivers}
    # Each build appears in every position equally often. Each fresh client
    # discards five warmup frames and times recording and submit separately.
    # Balanced Latin square. Every ordered pair of distinct builds occurs
    # once as immediate neighbours per six rounds.
    names = list(drivers)
    orders = [[names[(base + i) % 6] for i in (0, 1, 5, 2, 4, 3)] for base in range(6)]
    for pair, order in enumerate(orders * 3):
        for key in order:
            proc = subprocess.run([client, "--direct", drivers[key], "--spv-dir", "vk/shader",
                                   "--only", "dxvk_frame"], env=env, text=True, stdout=subprocess.PIPE,
                                  timeout=120)
            rows = [json.loads(line) for line in proc.stdout.splitlines() if line.startswith("{")]
            result = [r for r in rows if r.get("test") == "dxvk_frame"]
            if proc.returncode or len(result) != 1 or not result[0].get("ok"):
                raise SystemExit(f"frame test failed {key} {proc.returncode} {proc.stdout[-1000:]}")
            if [r["device"] for r in rows if "device" in r] != ["Mali-G925 MC11 (mali-own, fake backend)"]:
                raise SystemExit("unexpected fake GPU")
            row = result[0]
            if row["alloc_B_per_draw"] != -1:
                raise SystemExit("allocation stats still enabled")
            if (row["draws"], row["frames"], row["passes"]) != (draws, frames, 3):
                raise SystemExit("workload mismatch")
            samples[key].append(row)
            print(json.dumps(dict(row, pair=pair, variant=key)), flush=True)
    med = statistics.median
    for field in ("ns_per_draw", "record_ns_per_draw", "submit_ns_per_draw"):
        values = {k: [r[field] for r in v] for k, v in samples.items()}
        if not all(math.isfinite(x) and x > 0 for vals in values.values() for x in vals):
            raise SystemExit("invalid timing")
        for key in ("previous", "earlier", "inline", "inline_overwrite", "inline_recycle"):
            ratios = [a / b for a, b in zip(values["candidate"], values[key])]
            print(json.dumps(dict(draws=draws, metric=field, reference=key, before=med(values[key]),
                                  after=med(values["candidate"]), wins=sum(x < 1 for x in ratios),
                                  paired_percent=round(100 * (med(ratios) - 1), 2))), flush=True)
