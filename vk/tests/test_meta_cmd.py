# SPDX-License-Identifier: MIT
"""Compile the actual meta Vulkan wrappers and allocation-list functions on host.

Only Mesa command-buffer/error/frame hooks and shader/device work are seams.
No production function body under test is reimplemented. Full API lifecycle and
the real mali_cmd_buffer layout remain the ICD stress/integration tests' job.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
TESTS = ROOT / "vk/tests"


def source(path, ref=None):
    if ref:
        return subprocess.check_output(
            ["git", "show", f"{ref}:{path}"], cwd=ROOT, timeout=120).decode()
    return (ROOT / path).read_text()


def between(text, begin, end):
    return text[text.index(begin):text.index(end, text.index(begin))]


def build(work, ref=None, sanitize=False, benchmark=False):
    work.mkdir(parents=True, exist_ok=True)
    vk = source("vk/src/mali_meta_vk.c", ref)
    core = source("vk/src/mali_meta.c", ref)
    excerpt = between(vk, "/* ---- per command buffer persistent memory", "/* ---- surfaces ---- */")
    mem = between(core, "void\nmali_meta_mem_release(", "static const struct { const uint32_t *spv;")
    prefix = '#include "meta_cmd_host.h"\n'
    if not benchmark:
        prefix += "#define realloc host_registry_realloc\n#define calloc host_registry_calloc\n#define pthread_mutex_lock host_registry_lock\n"
    generated = prefix + excerpt + "\nvoid host_forget(struct mali_cmd_buffer *cmd) { mali_meta_cmd_forget(cmd); }\n"
    (work / "meta_path.c").write_text(generated)
    (work / "meta_mem.inc").write_text(mem)
    flags = ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread"]
    if sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g"]
    if benchmark:
        flags += ["-DMETA_CMD_BENCH"]
    compiler = shlex.split(os.environ.get("CC", "cc"))
    binary = work / "t_meta_cmd"
    command = compiler + flags + [
        "-I" + str(ROOT / "vk/src"), "-I" + str(TESTS), "-I" + str(work),
        str(work / "meta_path.c"), str(TESTS / "t_meta_cmd.c"), "-o", str(binary)]
    subprocess.run(command, check=True, timeout=120)
    sha = lambda data: hashlib.sha256(data).hexdigest()
    provenance = {
        "ref": ref or "working-tree",
        "source_sha256": {"mali_meta_vk.c": sha(vk.encode()), "mali_meta.c": sha(core.encode()),
                          "meta_path.c": sha(generated.encode()), "meta_mem.inc": sha(mem.encode()),
                          "t_meta_cmd.c": sha((TESTS / "t_meta_cmd.c").read_bytes()),
                          "meta_cmd_host.h": sha((TESTS / "meta_cmd_host.h").read_bytes())},
        "binary_sha256": sha(binary.read_bytes()), "compile_command": command,
    }
    return binary, provenance


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-ref", help="read production sources from this local git revision")
    parser.add_argument("--lifecycle-only", action="store_true", help="also permits the stable-entry before baseline")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="meta-cmd-") as temp:
        binary, provenance = build(Path(temp), args.source_ref, args.sanitize)
        subprocess.run([str(binary)], check=True, timeout=120)
        if not args.lifecycle_only:
            subprocess.run([str(binary), "--no-registry"], check=True, timeout=120)
        print(json.dumps({"pass": True, "provenance": provenance}))


if __name__ == "__main__":
    main()
