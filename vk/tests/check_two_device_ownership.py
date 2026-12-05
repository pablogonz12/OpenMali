#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check backend context ownership while two VkDevices record and submit meta work."""

import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile


def combined_draws(path, gpu, survivor, stream_phases):
    # Reuse the decoder and sparse memory, but use actual live regions rather
    # than golden.py's single-device VA interval (dev1 is outside it).
    from golden import Dev, MASK48, ds

    v13 = gpu == "v13"
    op, srt_reg, fau_reg, fau_base = (12, 2, 10, 24) if v13 else (6, 4, 12, 0)
    devs = {}
    seen = []
    draws = []
    with path.open() as dump:
        for line in dump:
            e = json.loads(line)
            owner = e["dev"]
            if owner not in devs:
                devs[owner] = Dev(owner)
            d = devs[owner]
            if e["ev"] == "region":
                d.reg[e["id"]] = dict(va=int(e["va"], 16), size=e["len"], live=e["live"])
            elif e["ev"] == "mem":
                d.mem.add(int(e["va"], 16), bytes.fromhex(e["hex"]))
            elif e["ev"] == "ring":
                i = len(seen)
                seen.append(owner)
                if i >= len(stream_phases) or stream_phases[i] != ("submit survivor", owner) or owner != survivor:
                    continue

                def live(va, size):
                    return va != 0 and any(
                        r["live"] and r["va"] <= va and va + size <= r["va"] + r["size"]
                        for r in d.reg.values()
                    )

                evs = ds.interp(ds.words(e["hex"]), d.mem, [])
                for ev in evs:
                    if ev["op"] != op:
                        continue
                    srt = ds.pair(ev["regs"], srt_reg) & MASK48 & ~15
                    if not live(srt, 32):
                        raise ValueError("fragment resource table not live on survivor")
                    set_va, set_size = struct.unpack_from("<QI", d.mem.read(srt + 16, 16))
                    set_va &= MASK48
                    if set_size != 64:
                        continue  # single-aspect or non-preload draw
                    if not live(set_va, 64):
                        raise ValueError("combined descriptor set not live on survivor")
                    desc = struct.unpack("<16I", d.mem.read(set_va, 64))
                    depth = (desc[2] | desc[3] << 32, desc[1])
                    stencil = (desc[10] | desc[11] << 32, desc[9])
                    if desc[0] != 25 or desc[8] != 25 or depth[0] == stencil[0] or not all(live(*v) for v in (depth, stencil)):
                        raise ValueError("combined depth/stencil source BOs missing or aliased")
                    fau = ds.pair(ev["regs"], fau_reg)
                    addr = (fau & MASK48) + fau_base
                    if 8 * (fau >> 56) < fau_base + 20 or not live(addr, 20):
                        raise ValueError("combined fragment constants not live on survivor")
                    pc = struct.unpack("<5I", d.mem.read(addr, 20))
                    draws.append((pc, depth[1], stencil[1]))
    if seen != [owner for _, owner in stream_phases]:
        raise ValueError("kick dump disagrees with phase ownership log")
    return draws


def combined_layout_ok(draw):
    pc, depth_bytes, stencil_bytes = draw
    # vk/src/mali_image.c: untiled align64(width * bytes/texel) * height.
    zrow, srow, height = 256, 64, 48
    return (pc == (zrow, srow, 2, zrow * height, srow * height)
            and (depth_bytes, stencil_bytes) == (4 * zrow * height, 4 * srow * height))


def check(meta, icd, gpu, first, preload, dump=None, stencil_off=False):
    env = dict(os.environ, MALI_BACKEND="fake", MALI_FAKE_GPU=gpu,
               MALI_FAKE_DISJOINT_VA="1")
    if preload:
        env["LD_PRELOAD"] = preload
    case = "interleave_d24s8" if dump else "interleave"
    cmd = [meta, "--direct", icd, "--only", case]
    if dump:
        env.update(MALI_FAKE_DUMP=str(dump), MALI_EXPERIMENTAL_MSAA="1")
    if stencil_off:
        cmd.append("--stencil-load-off")
    if first == "A":
        cmd.append("--destroy-a-first")
    try:
        run = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=45)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return [f"cannot run interleave: {exc}"]
    if run.returncode or f'"test":"{case}"' not in run.stdout:
        return [f"interleave failed (exit {run.returncode})\n{run.stdout}{run.stderr}"]

    phases = {}
    phase = None
    allocs, frees = Counter(), Counter()
    failures = []
    peer_phase = f"destroy peer {first}"
    peer = "0" if first == "A" else "1"
    survivor = "1" if first == "A" else "0"
    live_before_peer_destroy = Counter()
    stream_phases = []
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
            kick = re.fullmatch(r"command stream dev(\d+)", event)
            if kick:
                stream_phases.append((phase, int(kick[1])))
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
    if dump:
        try:
            draws = combined_draws(dump, gpu, int(survivor), stream_phases)
        except (OSError, ValueError, KeyError, struct.error) as exc:
            failures.append(f"retained combined D24S8 decode: {exc}")
        else:
            if stencil_off:
                if draws:
                    failures.append("stencil DONT_CARE negative control still finds combined LOAD")
            elif len(draws) != 1 or not combined_layout_ok(draws[0]):
                failures.append(f"expected one retained combined D24S8 draw with separate strides, got {draws}")
            else:
                pc, depth_bytes, stencil_bytes = draws[0]
                for wrong in ((pc[3], pc[3]), (pc[4], pc[3]), (pc[3], 0)):
                    if combined_layout_ok((pc[:3] + wrong, depth_bytes, stencil_bytes)):
                        failures.append(f"bad-stride negative control accepted {wrong}")
    return failures


def main():
    if sys.version_info < (3, 9):
        sys.exit("check_two_device_ownership.py requires Python 3.9 or newer")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("meta", type=Path, help="path to t_vk_meta")
    parser.add_argument("icd", type=Path, help="path to libvulkan_mali.so")
    parser.add_argument("gpus", nargs="*", metavar="GPU", help="fake GPUs (default: v10 v11 v13)")
    parser.add_argument("--ld-preload", help="preload a sanitizer runtime in t_vk_meta only")
    parser.add_argument("--include-d24s8", action="store_true", help="also check a retained 4x combined LOAD")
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
    if args.include_d24s8:
        with tempfile.TemporaryDirectory(prefix="mali-ownership-") as work:
            for gpu in gpus:
                for first, off in (("B", False), ("A", False), ("A", True)):
                    label = f"{gpu} D24S8 destroy {first} first" + (" stencil DONT_CARE control" if off else "")
                    dump = Path(work) / f"{gpu}-{first}-{off}.jsonl"
                    errors = check(args.meta.resolve(), args.icd.resolve(), gpu, first, args.ld_preload, dump, off)
                    failed |= bool(errors)
                    if errors:
                        print(f"{label}: ownership checks failed\n  " + "\n  ".join(errors))
                    else:
                        print(f"{label}: ownership checks passed")
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
