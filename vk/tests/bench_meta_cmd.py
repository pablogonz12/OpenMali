# SPDX-License-Identifier: MIT
"""Optional CPU-only benchmark of production preload bookkeeping, with raw data.

The before revision must be the stable heap-entry implementation from PR #212.
Shader/materialization and GPU work are replaced by the identical opaque seam.
This does not measure Vulkan command recording as a whole or GPU performance.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import platform
import shlex
import statistics
import subprocess
import tempfile

MODULE = Path(__file__).with_name("test_meta_cmd.py")
spec = importlib.util.spec_from_file_location("meta_cmd_test", MODULE)
host = importlib.util.module_from_spec(spec)
spec.loader.exec_module(host)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True, help="stable-entry production revision")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--iterations", type=int, default=2000000)
    parser.add_argument("--trials", type=int, default=7)
    args = parser.parse_args()
    if args.iterations < 1 or args.trials < 1:
        parser.error("iterations and trials must be positive")
    before = host.source("vk/src/mali_meta_vk.c", args.before)
    if "static struct tab_ent **g_tab;" not in before:
        parser.error("before must have PR #212's stable, individually allocated registry entries")
    # Pin before starting subprocesses; they inherit affinity. No host-wide state changes.
    allowed = sorted(os.sched_getaffinity(0))
    os.sched_setaffinity(0, {allowed[0]})
    with tempfile.TemporaryDirectory(prefix="bench-meta-cmd-") as temp:
        binaries, provenance = {}, {}
        for name, ref in (("before", args.before), ("after", None)):
            binaries[name], provenance[name] = host.build(Path(temp) / name, ref, benchmark=True)
        raw = []
        for active in (1, 64, 1024):
            for trial in range(args.trials):
                # Alternate pair order to reduce systematic drift.
                order = ("before", "after") if trial % 2 == 0 else ("after", "before")
                for name in order:
                    result = subprocess.check_output(
                        [str(binaries[name]), str(active), str(args.iterations)], timeout=120)
                    raw.append(dict(variant=name, trial=trial, **json.loads(result)))
        summary = []
        for active in (1, 64, 1024):
            row = {"active": active}
            for name in binaries:
                values = [r["elapsed_ns"] / r["iterations"] for r in raw
                          if r["active"] == active and r["variant"] == name]
                row[name + "_ns_per_call_median"] = statistics.median(values)
                row[name + "_ns_per_call_range"] = [min(values), max(values)]
            summary.append(row)
        compiler = shlex.split(os.environ.get("CC", "cc"))
        cpu = next((line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines()
                    if line.startswith("model name")), "unknown")
        report = {
            "scope": "single-thread production preload wrapper/registry only; identical no-op resource seam; no GPU or full ICD",
            "host": {"machine": platform.machine(), "kernel": platform.release(), "cpu": cpu,
                     "pinned_cpu": allowed[0], "initial_allowed_cpu_count": len(allowed),
                     "compiler": subprocess.check_output(compiler + ["--version"], timeout=120).decode().splitlines()[0]},
            "candidate_head": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=host.ROOT, timeout=120).decode().strip(),
            "candidate_working_tree_source_hashes_authoritative": True,
            "runner_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
            "builder_sha256": hashlib.sha256(MODULE.read_bytes()).hexdigest(),
            "provenance": provenance, "raw": raw, "summary": summary,
        }
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(report, indent=2) + "\n")
        print(json.dumps({"summary": summary, "output": str(args.output)}))


if __name__ == "__main__":
    main()
