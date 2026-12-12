# SPDX-License-Identifier: MIT
"""Drive the standalone clients' single-fence helper without waiting for a GPU."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

PROBE = r"""
#include "t_bounded_wait.h"

static unsigned calls;
static VkResult status;
static uint64_t limit;
static VkFence chosen;

static VKAPI_ATTR VkResult VKAPI_CALL
mock_wait(VkDevice dev, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t ns)
{
   if (dev != VK_NULL_HANDLE || ++calls != 1 || count != 1 || !fences ||
       fences[0] != chosen || all != VK_TRUE || ns != limit)
      _Exit(3);
   return status;
}

static void teardown(void) { _Exit(4); }

int main(int argc, char **argv)
{
   if (argc != 3) return 5;
   status = (VkResult)atoi(argv[1]);
   chosen = (VkFence)(uintptr_t)42;
   limit = strtoull(argv[2], NULL, 10);
   if (status == VK_TIMEOUT && atexit(teardown)) return 6;
   VkResult result = t_wait_one(mock_wait, VK_NULL_HANDLE, chosen, limit, __func__);
   if (status == VK_TIMEOUT || calls != 1 || result != status) return 7;
   return 0;
}
"""


def main():
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "wait"
        includes = Path(__file__).resolve().parent
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", includes,
                        "-I", sys.argv[1], "-x", "c", "-", "-o", binary],
                       input=PROBE, text=True, timeout=30, check=True)
        for ns in (2_000_000_000, 20_000_000_000):
            for result in (0, -4, 2):  # VK_SUCCESS, VK_ERROR_DEVICE_LOST, VK_TIMEOUT
                p = subprocess.run([binary, str(result), str(ns)], text=True, capture_output=True, timeout=5)
                if result == 2:
                    expected = {"fail": "fence timeout", "where": "main", "timeout_ns": ns, "ok": False}
                    if p.returncode != 1 or json.loads(p.stdout) != expected:
                        raise SystemExit(f"timeout did not exit cleanly before teardown: {p!r}")
                elif p.returncode != 0 or p.stdout:
                    raise SystemExit(f"unexpected wait result: {p!r}")
    print("ok    finite fence wait, timeout exit and result forwarding")


if __name__ == "__main__":
    main()
