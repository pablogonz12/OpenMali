# SPDX-License-Identifier: MIT
"""Compare the active register or descriptor emitter with two libkbase draw packer revisions.

Example from the repository root, with the Mesa checkout available:
  timeout 120 python3 vk/tests/bench_draw_regs.py --benchmark-against "$(git rev-parse HEAD^)"
The baseline commit must be present locally. Only the four draw packer files
vary. Use --descriptors for draw descriptor packing. Byte equality is required. Timing differences are diagnostic.
"""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import re
import shlex
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FILES = ("include/kbase_draw.h", "include/kbase_draw_v13.h", "src/draw.c", "src/draw_v13.c")


def build(dest, flags, fixture, ref=None):
    for name in FILES:
        path = dest / Path(name).name
        if ref:
            path.write_bytes(subprocess.check_output(
                ["git", "show", f"{ref}:libkbase/{name}"], cwd=ROOT, timeout=30))
        else:
            path.write_bytes((ROOT / "libkbase" / name).read_bytes())
    # Both versions use the project's other headers. Put the varying copies first.
    binary = dest / "draw_regs"
    subprocess.run([*flags, "-I", dest, "-Ilibkbase/include", *fixture,
                    dest / "draw.c", dest / "draw_v13.c", "-lm", "-o", binary],
                   cwd=ROOT, check=True, timeout=60)
    print(ref or "working-tree", "binary_sha256", hashlib.sha256(binary.read_bytes()).hexdigest())
    return binary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--benchmark-against", required=True)
    parser.add_argument("--vulkan-headers", type=Path, default=ROOT / "third_party/mesa/include")
    parser.add_argument("--descriptors", action="store_true", help="compare draw descriptor packing")
    args = parser.parse_args()
    fixture = ["vk/tests/t_draw_descs.c", "vk/src/mali_blend.c"] if args.descriptors else ["vk/tests/t_draw_regs.c"]
    if not re.fullmatch("[0-9a-f]{40}", args.benchmark_against):
        parser.error("use the full baseline commit SHA")
    flags = [*shlex.split(os.environ.get("CC", "cc")), "-O2", "-Werror", "-ffunction-sections",
             "-Wl,--gc-sections", "-Ivk/src", "-I", str(args.vulkan_headers.resolve())]
    print(platform.machine(), *flags)
    with tempfile.TemporaryDirectory() as tmp:
        before = Path(tmp) / "before"
        after = Path(tmp) / "after"
        before.mkdir()
        after.mkdir()
        binaries = [build(before, flags, fixture, args.benchmark_against), build(after, flags, fixture)]
        if hasattr(os, "sched_getaffinity"):
            cpu = min(os.sched_getaffinity(0))
            os.sched_setaffinity(0, {cpu})
            print("cpu", cpu)
        samples = {}
        reference = None
        for pair in range(7):
            for side in ([1, 0] if pair % 2 else [0, 1]):
                run = subprocess.run([binaries[side]], capture_output=True, check=True, timeout=30)
                rows = [line.split() for line in run.stderr.decode().splitlines()]
                streams = [(case, int(words)) for case, words, _ in rows]
                if len(streams) != 6 or sum(n for _, n in streams) * 8 != len(run.stdout):
                    raise SystemExit("incomplete packer output")
                if reference is None:
                    reference = (streams, run.stdout)
                    print("words per batch", streams, "stream_sha256", hashlib.sha256(run.stdout).hexdigest())
                elif reference != (streams, run.stdout):
                    raise SystemExit(f"packer mismatch in pair {pair}, side {side}")
                for case, _, ns in rows:
                    samples.setdefault(case, [[], []])[side].append(float(ns))
        work = "1024 x 256 descriptor builds" if args.descriptors else "2048 x 512 register emissions"
        print(f"7 alternating pairs, {work} per sample")
        for case, (old, new) in samples.items():
            change = statistics.median((b / a - 1) * 100 for a, b in zip(old, new))
            print(case, "ns/draw", old, new, "medians", statistics.median(old),
                  statistics.median(new), f"paired_change={change:+.1f}%")


if __name__ == "__main__":
    main()
