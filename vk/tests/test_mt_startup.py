# SPDX-License-Identifier: MIT
"""Exercise the stress client's startup barrier and sanitizer artifact selection."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

HARNESS = r'''
#define _DEFAULT_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
static unsigned calls, fail_at;
static int create_thread(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg)
{
   if (calls++ == fail_at) return EAGAIN;
   return pthread_create(t, a, fn, arg);
}
#define pthread_create create_thread
#define main stress_main
#undef _DEFAULT_SOURCE
#include "t_vk_mt.c"
#undef main
#undef pthread_create
static atomic_uint entered;
static void *run(void *arg)
{
   assert(arg == &entered);
   atomic_fetch_add(&entered, 1);
   return NULL;
}
int main(void)
{
   const unsigned failures[] = {0, 1, 5, 11, 12};
   for (unsigned test = 0; test < sizeof failures / sizeof failures[0]; test++) {
      calls = 0;
      fail_at = failures[test];
      start_ready = false;
      atomic_store(&g_stop, 0);
      atomic_store(&g_fail, 0);
      atomic_store(&entered, 0);
      struct worker w[12];
      unsigned created = 0;
      while (created < 12 && start_worker(&w[created], run, &entered)) created++;
      assert(created == fail_at && !atomic_load(&entered));
      pthread_mutex_lock(&start_lock);
      start_ready = true;
      pthread_cond_broadcast(&start_cond);
      pthread_mutex_unlock(&start_lock);
      for (unsigned i = 0; i < created; i++) assert(!pthread_join(w[i].thread, NULL));
      assert(atomic_load(&g_fail) == (fail_at < 12));
      assert(atomic_load(&entered) == (fail_at < 12 ? 0u : 12u));
   }
   puts("stress startup: pass (four partial-creation failures and successful launch)");
   return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan-headers", type=Path,
                        default=Path(os.environ.get("MESA_SRC", ROOT / "third_party/mesa")) / "include")
    args = parser.parse_args()
    env = {k: v for k, v in os.environ.items()
           if k not in {"LD_PRELOAD", "ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS", "TSAN_OPTIONS",
                        "MALI_TARGET", "MALI_SAN", "MALI_TSAN", "MALI_COV"}}
    with tempfile.TemporaryDirectory(prefix="mt-startup-") as temp:
        work = Path(temp)
        (work / "startup.c").write_text(HARNESS)
        compiler = shlex.split(os.environ.get("CC", "cc"))
        subprocess.run(compiler + ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
                                   "-I" + str(args.vulkan_headers), "-I" + str(ROOT / "vk/tests"),
                                   str(work / "startup.c"), "-ldl", "-o", str(work / "startup")],
                       check=True, timeout=120, env=env)
        subprocess.run([str(work / "startup")], check=True, timeout=120, env=env)
        prelude = (ROOT / "vk/check.sh").read_text().split("# The compile cache", 1)[0]
        (work / "selection.sh").write_text(prelude + '\nprintf "%s|%s|%s\\n" "${MALI_TARGET:-native}" "$OUT" "${LD_PRELOAD:-}"\n')
        for selected, variant, runtime in (({}, "native", ""), ({"MALI_SAN": "1"}, "native-san", "libasan"),
                                            ({"MALI_TSAN": "1"}, "native-tsan", "libtsan")):
            result = subprocess.check_output(["bash", str(work / "selection.sh"), "--no-build"],
                                             env=dict(env, **selected), timeout=120).decode().strip().split("|")
            assert result[0] == variant and result[1].endswith("/out/" + variant), result
            assert runtime in result[2] if runtime else not result[2], result
        conflict = subprocess.run(["bash", str(work / "selection.sh"), "--no-build"],
                                  env=dict(env, MALI_SAN="1", MALI_TSAN="1"), timeout=120, capture_output=True)
        assert conflict.returncode == 2, conflict
        print("sanitizer selection: pass (native, ASan/UBSan, TSan and incompatible request)")


if __name__ == "__main__":
    main()
