# SPDX-License-Identifier: MIT
"""Compile production map/unmap/cache entrypoints with a recording backend seam.

The selected source's memory-object fields and function bodies are used verbatim.
Only Mesa device/object infrastructure and backend cache work are host seams.
No cache instructions or dma-buf ioctls execute, including in the before case.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def source(path, ref):
    if ref:
        return subprocess.check_output(["git", "show", f"{ref}:{path}"],
                                       cwd=ROOT, timeout=120).decode()
    return (ROOT / path).read_text()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-ref", help="read production sources from this local git revision")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--only", choices=["bounds", "coalescing"])
    parser.add_argument("--vulkan-headers", type=Path,
                        default=Path(os.environ.get("MESA_SRC", ROOT / "third_party/mesa")) / "include")
    args = parser.parse_args()
    memory = source("vk/src/mali_memory.c", args.source_ref)
    queue = source("vk/src/mali_queue.h", args.source_ref)
    begin = memory.index("VKAPI_ATTR VkResult VKAPI_CALL\nmali_MapMemory(")
    end = memory.index("VKAPI_ATTR void VKAPI_CALL\nmali_GetDeviceMemoryCommitment", begin)
    body = memory[begin:end]
    layout = re.search(r"struct mali_memory \{.*?\n\};", queue, re.S).group(0)
    line = re.search(r"^#define MALI_LINE .*", memory, re.M).group(0)
    compiler = shlex.split(os.environ.get("CC", "cc"))
    flags = ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-pthread"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g"]
    with tempfile.TemporaryDirectory(prefix="mapped-ranges-") as temp:
        work = Path(temp)
        (work / "memory_layout.inc").write_text(layout + "\n")
        (work / "memory_path.inc").write_text(line + "\n" + body)
        command = compiler + flags + ["-I" + str(args.vulkan_headers), "-I" + str(ROOT / "vk/src"),
                                      "-I" + str(work), str(ROOT / "vk/tests/t_mapped_ranges.c"),
                                      "-o", str(work / "t_mapped_ranges")]
        subprocess.run(command, check=True, timeout=120)
        result = subprocess.run([str(work / "t_mapped_ranges")] +
                                (["--only", args.only] if args.only else []), timeout=120)
        digest = lambda data: hashlib.sha256(data).hexdigest()
        print(json.dumps({
            "pass": result.returncode == 0, "source_ref": args.source_ref or "working-tree",
            "sha256": {"mali_memory.c": digest(memory.encode()), "mali_queue.h": digest(queue.encode()),
                       "memory_path.inc": digest((line + "\n" + body).encode()),
                       "memory_layout.inc": digest((layout + "\n").encode()),
                       "t_mapped_ranges.c": digest((ROOT / "vk/tests/t_mapped_ranges.c").read_bytes()),
                       "binary": digest((work / "t_mapped_ranges").read_bytes())},
            "compile_command": command,
        }))
        raise SystemExit(result.returncode)


if __name__ == "__main__":
    main()
