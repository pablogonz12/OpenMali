#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check backend context ownership while two VkDevices record and submit meta work."""

import os
import re
import subprocess
import sys


def check(meta, icd, gpu):
    env = dict(os.environ, MALI_BACKEND="fake", MALI_FAKE_GPU=gpu,
               MALI_FAKE_DISJOINT_VA="1")
    run = subprocess.run([meta, "--direct", icd, "--only", "interleave"],
                         env=env, capture_output=True, text=True, timeout=120)
    if run.returncode or '"test":"interleave"' not in run.stdout:
        return [f"interleave failed (exit {run.returncode})\n{run.stdout}{run.stderr}"]

    phases = {}
    phase = None
    for line in run.stderr.splitlines():
        if line.startswith("interleave: "):
            phase = line.removeprefix("interleave: ")
            phases[phase] = []
        elif phase and line.startswith("mali-fake: "):
            phases[phase].append(line.removeprefix("mali-fake: "))

    failures = []
    for device, owner in (("A", "0"), ("B", "1")):
        for op in ("preload", "fill"):
            phase = f"record {device} {op}"
            record = phases.get(phase, [])
            for kind in ("EXEC", "COH"):
                bos = [line for line in record if line.startswith(f"{kind} BO ")]
                if not bos or any(not line.startswith(f"{kind} BO dev{owner} ") for line in bos):
                    failures.append(f"{phase}: expected {kind} BOs on dev{owner}, got {bos}")
        submit = phases.get(f"submit {device}", [])
        kicks = [line for line in submit if re.fullmatch(r"command stream dev\d+", line)]
        fences = [line for line in submit if re.fullmatch(r"fence dev\d+", line)]
        if not kicks or any(line != f"command stream dev{owner}" for line in kicks):
            failures.append(f"submit {device}: expected command streams on dev{owner}, got {submit}")
        if fences != [f"fence dev{owner}"]:
            failures.append(f"submit {device}: expected one fence on dev{owner}, got {submit}")
    return failures


if __name__ == "__main__":
    meta, icd = sys.argv[1:3]
    failed = False
    for gpu in sys.argv[3:] or ("v11", "v13"):
        errors = check(meta, icd, gpu)
        failed |= bool(errors)
        if errors:
            print(f"{gpu}: ownership checks failed\n  " + "\n  ".join(errors))
        else:
            print(f"{gpu}: ownership checks passed")
    sys.exit(int(failed))
