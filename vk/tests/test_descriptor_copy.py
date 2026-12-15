# SPDX-License-Identifier: MIT
"""Run the production descriptor-copy core and t_desc copy cases without Mesa.

Uses real Vulkan headers and verbatim driver fields/function bodies. Only the
unused embedded Mesa object headers are stand-ins. This is a focused host
check, not a substitute for build-t_desc.sh or hardware rendering tests.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def source(path, ref=None):
    if ref:
        return subprocess.check_output(["git", "show", f"{ref}:{path}"],
                                       cwd=ROOT, timeout=120).decode()
    return (ROOT / path).read_text()


def between(text, begin, end):
    start = text.index(begin)
    return text[start:text.index(end, start)]


def inputs(ref):
    header = source("vk/src/mali_descriptor.h", ref)
    driver = source("vk/src/mali_descriptor.c", ref)
    flat = source("vk/src/mali_pipeline_layout_flat.h", ref)
    fields = "\n".join(re.search(r"struct " + name + r" \{.*?\};", header, re.S).group(0)
                       for name in ("mali_hw_desc", "mali_dyn_buf", "mali_dsl", "mali_dset"))
    fields = re.search(r"^#define MALI_DSET_WROTE_MAX .*", header, re.M).group(0) + "\n" + fields
    # Stop at each function's closing brace. Adjacent write helpers can change
    # independently and may depend on resource callbacks absent in this test.
    body = "".join(between(driver, signature, "\n}\n") + "\n}\n" for signature in (
        "static struct mali_hw_desc *\nslot_at(", "void\nmali_dset_mark_write("))
    body += between(driver, "static bool\ncopy_is_read_only(", "void\nmali_update_descriptor_sets(")
    return fields, flat, body, driver


PREAMBLE = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "mali_pipeline_layout_flat.h"
/* No Mesa object header is read by this source excerpt. */
struct vk_descriptor_set_layout { uintptr_t unused; };
struct vk_object_base { uintptr_t unused; };
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#include "descriptor_layout.inc"
"""

RECORDING = r"""
static unsigned long long copy_calls[2], copy_bytes[2], dynamic_elements;
static bool active_dynamic;
static void *record_copy(void *dst, const void *src, size_t size)
{
   copy_calls[active_dynamic]++;
   copy_bytes[active_dynamic] += size;
   return memcpy(dst, src, size);
}
#define memcpy record_copy
#define mali_dset_copy descriptor_copy_body
"""

TEST_MAIN = r"""
#undef memcpy
#undef mali_dset_copy
static void mali_dset_copy(struct mali_dset *dst, const VkCopyDescriptorSet *copy, struct mali_dset *src)
{
   active_dynamic = src->layout->b[copy->srcBinding].stride == 0;
   if (active_dynamic) dynamic_elements += copy->descriptorCount;
   descriptor_copy_body(dst, copy, src);
}
static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); puts(""); } } while (0)
"""

TEST_END = r"""
int main(int argc, char **argv)
{
   (void)argv;
   test_copy_dependencies();
   memset(copy_calls, 0, sizeof(copy_calls));
   memset(copy_bytes, 0, sizeof(copy_bytes));
   dynamic_elements = 0;
   test_copy_runs();
   const unsigned long long scalar_dynamic = dynamic_elements - copy_bytes[1] / sizeof(struct mali_dyn_buf);
   printf("{\"slot_memcpy_calls\":%llu,\"slot_bytes\":%llu,\"dynamic_memcpy_calls\":%llu,"
          "\"dynamic_bulk_bytes\":%llu,\"dynamic_scalar_elements\":%llu}\n",
          copy_calls[0], copy_bytes[0], copy_calls[1], copy_bytes[1], scalar_dynamic);
   /* Nine slot types, six lengths plus a same-set copy: 26 binding runs
    * per type. Dynamic runs of one element keep their scalar assignment. */
   if (argc == 1) {
      CHECK(copy_calls[0] == 234 && copy_bytes[0] == 39680, "slot copies stop at binding boundaries in 234 runs");
      CHECK(copy_calls[1] == 36 && copy_bytes[1] == 3712 && scalar_dynamic == 16,
            "dynamic copies use 36 bulk runs and 16 scalar elements");
   }
   printf("%s (%d failures)\n", g_fail ? "FAIL" : "PASS", g_fail);
   return g_fail != 0;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-ref", help="driver sources from this local git revision; tests stay current")
    parser.add_argument("--allow-element-copies", action="store_true", help="measure the old path without enforcing run counts")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--benchmark-against", help="also time this local revision against the selected source")
    parser.add_argument("--vulkan-headers", type=Path,
                        default=Path(os.environ.get("MESA_SRC", ROOT / "third_party/mesa")) / "include")
    args = parser.parse_args()
    if args.sanitize and args.benchmark_against:
        parser.error("timings must use the unsanitized build")
    fields, flat, body, driver = inputs(args.source_ref)
    tests = between(source("vk/tests/t_desc.c"), "static void\ntest_copy_dependencies(", "static void\ntest_pool_limits(")
    compiler = shlex.split(os.environ.get("CC", "cc"))
    flags = ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g"]
    with tempfile.TemporaryDirectory(prefix="descriptor-copy-") as temp:
        work = Path(temp)
        (work / "descriptor_layout.inc").write_text(fields)
        (work / "mali_pipeline_layout_flat.h").write_text(flat)
        check = work / "copy_check.c"
        check.write_text(PREAMBLE + RECORDING + body + TEST_MAIN + tests + TEST_END)
        includes = ["-I" + str(args.vulkan_headers), "-I" + str(work)]
        command = compiler + flags + includes + [str(check), "-o", str(work / "copy_check")]
        subprocess.run(command, check=True, timeout=120)
        result = subprocess.run([str(work / "copy_check")] + (["--measure"] if args.allow_element_copies else []), timeout=120)
        digest = lambda text: hashlib.sha256(text.encode()).hexdigest()
        print(json.dumps({"pass": result.returncode == 0, "source_ref": args.source_ref or "working-tree",
                          "sha256": {"mali_descriptor.c": digest(driver), "copy_path": digest(body),
                                     "descriptor_fields": digest(fields), "test_bodies": digest(tests),
                                     "binary": hashlib.sha256((work / "copy_check").read_bytes()).hexdigest()},
                          "compile_command": command}), flush=True)
        if result.returncode:
            raise SystemExit(result.returncode)
        if args.benchmark_against:
            old_fields, old_flat, old_body, old_driver = inputs(args.benchmark_against)
            if old_fields != fields or old_flat != flat:
                parser.error("benchmark requires matching descriptor layouts in both revisions")
            objects = []
            for label, code in (("baseline", old_body), ("candidate", body)):
                unit = work / (label + ".c")
                unit.write_text(PREAMBLE + "\n#define mali_dset_copy " + label + "_copy\n" +
                                "#define mali_dset_mark_write " + label + "_mark_write\n" + code)
                obj = work / (label + ".o")
                subprocess.run(compiler + flags + includes + ["-c", str(unit), "-o", str(obj)], check=True, timeout=120)
                objects.append(str(obj))
            bench = work / "copy_bench.c"
            bench.write_text(PREAMBLE + source("vk/tests/t_descriptor_copy_bench.c"))
            subprocess.run(compiler + flags + includes + [str(bench)] + objects + ["-o", str(work / "copy_bench")],
                           check=True, timeout=120)
            affinity = sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else []
            if affinity:
                os.sched_setaffinity(0, {affinity[0]})
            print(json.dumps({"baseline_ref": args.benchmark_against, "baseline_sha256": digest(old_driver),
                              "cpu_affinity": affinity[:1], "timing": "process CPU time, separate translation units, no copy instrumentation"}), flush=True)
            print(json.dumps({"benchmark_sha256": hashlib.sha256((work / "copy_bench").read_bytes()).hexdigest(),
                              "architecture": platform.machine(), "flags": flags,
                              "compiler": subprocess.check_output(compiler + ["--version"], timeout=120).decode().splitlines()[0]}), flush=True)
            subprocess.run([str(work / "copy_bench")], check=True, timeout=120)


if __name__ == "__main__":
    main()
