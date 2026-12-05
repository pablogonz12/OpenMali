#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check backend context ownership while two VkDevices record and submit meta work."""

import argparse
from collections import Counter
import os
from pathlib import Path
import re
import subprocess
import sys


def check(meta, icd, gpu, first, preload):
    env = dict(os.environ, MALI_BACKEND="fake", MALI_FAKE_GPU=gpu,
               MALI_FAKE_DISJOINT_VA="1")
    if preload:
        env["LD_PRELOAD"] = preload
    cmd = [meta, "--direct", icd, "--only", "interleave"]
    if first == "A":
        cmd.append("--destroy-a-first")
    try:
        run = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=45)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return [f"cannot run interleave: {exc}"]
    if run.returncode or '"test":"interleave"' not in run.stdout:
        return [f"interleave failed (exit {run.returncode})\n{run.stdout}{run.stderr}"]

    phases = {}
    phase = None
    allocs, frees = Counter(), Counter()
    failures = []
    peer_phase = f"destroy peer {first}"
    peer = "0" if first == "A" else "1"
    survivor = "1" if first == "A" else "0"
    live_before_peer_destroy = Counter()
    for line in run.stderr.splitlines():
        if line.startswith("interleave: "):
            phase = line.removeprefix("interleave: ")
            if phase in phases:
                failures.append(f"duplicate phase: {phase}")
            phases.setdefault(phase, [])
            if phase == peer_phase:
                live_before_peer_destroy = allocs - frees
        elif line.startswith("mali-fake: "):
            event = line.removeprefix("mali-fake: ")
            if phase:
                phases[phase].append(event)
            if event.startswith(("EXEC BO ", "COH BO ")):
                allocs[event.split(" BO ", 1)[1]] += 1
            elif event.startswith("free "):
                frees[event.removeprefix("free ")] += 1
            elif event.startswith("invalid free "):
                failures.append(event)
    if allocs != frees:
        failures.append(f"BO lifetime mismatch: missing {dict(allocs - frees)}, extra {dict(frees - allocs)}")

    ordered = (
        "record survivor preload", "record survivor fill", peer_phase,
        "peer destroyed", "submit survivor", "done",
    )
    timeline = list(phases)
    if not all(p in phases for p in ordered) or sorted(ordered, key=timeline.index) != list(ordered):
        failures.append(f"survivor record/destroy/submit out of order: {timeline}")

    # The backend reports EXEC and COH BOs only. At the peer boundary,
    # these logged allocations must all close on the peer, and none on
    # the survivor. Final alloc/free equality alone cannot prove this.
    peer_live = Counter({
        bo: count for bo, count in live_before_peer_destroy.items()
        if bo.startswith(f"dev{peer} ")
    })
    during_destroy = phases.get(peer_phase, [])
    peer_frees = Counter(event.removeprefix("free ") for event in during_destroy
                         if event.startswith("free "))
    if not peer_live or peer_frees != peer_live:
        failures.append(f"{peer_phase}: expected peer-only frees {dict(peer_live)}, got {dict(peer_frees)}")

    recorded_bos = [
        event.removeprefix("COH BO ")
        for phase in ("record survivor preload", "record survivor fill")
        for event in phases.get(phase, [])
        if event.startswith(f"COH BO dev{survivor} ")
    ]
    if not recorded_bos or any(live_before_peer_destroy[bo] != 1 for bo in recorded_bos):
        failures.append("survivor's recorded COH BOs are not live at peer teardown")

    for device, owner in (("A", "0"), ("B", "1"), ("survivor", survivor)):
        for op in ("preload", "fill"):
            phase = f"record {device} {op}"
            record = phases.get(phase, [])
            for kind in ("EXEC", "COH"):
                bos = [line for line in record if line.startswith(f"{kind} BO ")]
                expected = device != "survivor" or kind == "COH"
                if bool(bos) != expected or any(
                    not line.startswith(f"{kind} BO dev{owner} ") for line in bos
                ):
                    want = f"{kind} BOs on dev{owner}" if expected else "no new EXEC BOs"
                    failures.append(f"{phase}: expected {want}, got {bos}")
        submit = phases.get(f"submit {device}", [])
        kicks = [line for line in submit if re.fullmatch(r"command stream dev\d+", line)]
        fences = [line for line in submit if re.fullmatch(r"fence dev\d+", line)]
        if not kicks or any(line != f"command stream dev{owner}" for line in kicks):
            failures.append(f"submit {device}: expected command streams on dev{owner}, got {submit}")
        if fences != [f"fence dev{owner}"]:
            failures.append(f"submit {device}: expected one fence on dev{owner}, got {submit}")
    return failures


def main():
    if sys.version_info < (3, 9):
        sys.exit("check_two_device_ownership.py requires Python 3.9 or newer")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("meta", type=Path, help="path to t_vk_meta")
    parser.add_argument("icd", type=Path, help="path to libvulkan_mali.so")
    parser.add_argument("gpus", nargs="*", metavar="GPU", help="fake GPUs (default: v10 v11 v13)")
    parser.add_argument("--ld-preload", help="preload a sanitizer runtime in t_vk_meta only")
    args = parser.parse_intermixed_args()
    if not args.meta.is_file() or not os.access(args.meta, os.X_OK):
        parser.error(f"not an executable test binary: {args.meta}")
    if not args.icd.is_file():
        parser.error(f"ICD file does not exist: {args.icd}")
    gpus = args.gpus or ("v10", "v11", "v13")
    for gpu in gpus:
        if gpu not in ("v10", "v11", "v13"):
            parser.error(f"unsupported fake GPU {gpu!r}; expected v10, v11 or v13")

    failed = False
    for gpu in gpus:
        for first in ("B", "A"):
            errors = check(args.meta.resolve(), args.icd.resolve(), gpu, first, args.ld_preload)
            failed |= bool(errors)
            label = f"{gpu} destroy {first} first"
            if errors:
                print(f"{label}: ownership checks failed\n  " + "\n  ".join(errors))
            else:
                print(f"{label}: ownership checks passed")
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
