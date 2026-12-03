# Compile version numbers (MALI_COMPILE_VERSION)

`MALI_COMPILE_VERSION` in `vk/src/mali_compile.c` is one global, monotonically
increasing counter for the shader compiler. It is part of the disk-cache key and
of the pipeline-cache UUID, so a wrong number leaves stale GPU code in users'
caches (the v19/v20 dynamic-buffer incident).

Rules:

1. Bump by exactly one (`n` -> `n + 1`) when a change can alter the default
   shader binary, the serialized `struct mali_compiled` layout, or the meaning
   or value of cached metadata consumed by the pipeline. NIR lowering, backend
   options, descriptor/push layouts, and Mesa codegen changes can affect the
   binary. Changing how `allow_merge` is computed also needs a bump even if
   the binary and struct layout are unchanged: a cache hit restores the old
   workgroup-merge flag.
2. Edits that cannot change default output do **not** bump: input validation,
   cache bookkeeping/statistics, logging, comments, or pure refactors. Re-bless
   `vk/tests/compile-guard.txt` with `vk/tests/compile-guard.sh --bless` at the
   existing version instead.
3. If an opt-in switch changes compiled code or cached metadata, include its
   mode in the disk-cache key or bypass both cache reads and writes in the
   nondefault mode (as `MALI_OPT_GCM` does). A global version bump invalidates
   old entries but cannot distinguish two modes running the same version.
4. Never reuse a number and never pick one at branch-creation time. Open PRs are
   numbered in merge order: a PR takes `main + 1` when it is rebased onto main,
   and every later PR shifts up. The authoritative open-PR table is maintained
   by the version lane (`/tmp/oc/vers.md` during the sweep).
5. The version line and the re-blessed guard record go in the same commit; CI's
   `vk/check.sh` fails when the guard hash moved without the recorded version.
