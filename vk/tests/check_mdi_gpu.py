# SPDX-License-Identifier: MIT
"""Check the transfer, two strided indexed loads and draws in the fake backend's stream."""

import json
import os
from pathlib import Path
import struct
import subprocess
import sys


def check_stream(dump, arch):
    run_idvs = {"v11": 6, "v13": 12}[arch]
    events = []
    addresses = []
    pending_load = False
    with dump.open() as trace:
        for line in trace:
            record = json.loads(line)
            if record["ev"] != "ring":
                continue
            pairs = {}
            for (word,) in struct.iter_unpack("<Q", bytes.fromhex(record["hex"])):
                opcode, dst = word >> 56, (word >> 48) & 0xff
                if opcode == 1:  # MOVE48
                    pairs[dst] = word & ((1 << 48) - 1)
                elif opcode == 4:  # RUN_COMPUTE, the CmdUpdateBuffer transfer
                    events.append("update")
                elif opcode == 20 and dst == 33 and (word >> 16) & 0xffff == 0x1f:
                    addr_reg = (word >> 40) & 0xff
                    offset = word & 0xffff
                    if offset >= 0x8000:
                        offset -= 0x10000
                    if addr_reg not in pairs:
                        raise SystemExit("indexed load has no address")
                    addresses.append(pairs[addr_reg] + offset)
                    events.append("load")
                    pending_load = True
                elif opcode == 3 and pending_load and word & (1 << 16):  # WAIT on the load/store slot
                    events.append("wait")
                    pending_load = False
                elif opcode == run_idvs:
                    events.append("draw")
    expected = ["update", "load", "wait", "draw", "load", "wait", "draw"]
    if events != expected:
        raise SystemExit(f"expected {expected}, got {events}")
    # VkDrawIndexedIndirectCommand is 20 bytes. mdi_gpu adds one 4-byte padding word.
    if not addresses[0] or addresses[1] - addresses[0] != 24:
        raise SystemExit(f"expected two indexed commands 24 bytes apart, got {[hex(a) for a in addresses]}")
    print("transfer, two strided indexed loads, and a load/store wait before each draw")


if __name__ == "__main__":
    out, shaders, arch = sys.argv[1:]
    out = Path(out)
    dump = out / "golden" / f"mdi_gpu-{arch}.jsonl"
    dump.parent.mkdir(exist_ok=True)
    dump.unlink(missing_ok=True)
    env = dict(os.environ, MALI_BACKEND="fake", MALI_FAKE_GPU=arch, MALI_FAKE_DUMP=str(dump), MALI_IND_CPU="0")
    subprocess.run([out / "t_vk_draw", "--direct", out / "libvulkan_mali.so", "--spv-dir", shaders, "--only", "mdi_gpu"],
                   env=env, check=True)
    check_stream(dump, arch)
