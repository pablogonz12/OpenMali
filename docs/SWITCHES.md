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
   and every later PR shifts up. Record the decision with the PR head and
   integration base in the PR description. A local reservation list is not
   authoritative, and stacking alone does not exempt a cache-changing PR.
5. The version line and the re-blessed guard record go in the same commit.
   `vk/tests/compile-guard.sh` checks that the current hash and version match
   the record in this tree; it does not compare the PR with its base or decide
   whether a semantic cache-compatibility change requires a bump.

## Audited MALI environment switches

Source audit: 4 December 2026 at
[`00e27c6efc334330d62597f54fca74dbbdf66864`][snapshot].
The table covers the switches inspected for this document, not every MALI
variable. Defaults are read from executable conditions, not nearby comments.
Links identify immutable source files; the named functions locate each read.
This audit is source evidence and adds no hardware verification.

| Switch | Unset default | Effect and source |
|---|---|---|
| `MALI_BACKEND` | kbase | Only the exact value `fake` selects the host backend. `mali_backend_select` in [mali_backend_fake.c][fake]. |
| `MALI_FAKE_GPU` | v11 | Selects the fake GPU; the source also handles v10 and v13. `fake_probe` in [mali_backend_fake.c][fake]. |
| `MALI_SHADER_CACHE` | Cache directory selected from `XDG_CACHE_HOME`, then `HOME`; no cache if neither is usable | `cache_dir` in [mali_compile.c][compile]. A caller-supplied cache directory takes precedence. An explicitly empty directory disables disk caching. |
| `MALI_OPT_GCM` | GCM experiment off; normal disk-cache use | Presence of this variable enables GCM for eligible compute shaders and bypasses disk-cache reads and writes. The value is not parsed. `gcm_enabled` and `mali_compile` in [mali_compile.c][compile]. |
| `MALI_NO_MERGE` | Eligible compute workgroup merging allowed | Presence disables `can_merge`; eligibility still depends on stage, architecture and compiler analysis. `do_compile` in [mali_compile.c][compile]. |
| `MALI_EXPERIMENTAL_MSAA` | **Enabled by the executable predicate** | Only a value beginning with `0` disables `mali_experimental_msaa()` in [mali_msaa.h][msaa]. The header comment and older README prose disagree with that predicate at this revision. This table does not claim hardware correctness. |
| `MALI_EXPERIMENTAL_TF` | Enabled | A value beginning with `0` opts out. `mali_experimental_tf` in [mali_tf.h][tf]; feature and UBO-limit consequences are in [mali_physical_device.c][properties]. |
| `MALI_WSI` | Backend and surface-dependent selection | `mali_wsi_use_sw` and swapchain creation in [mali_wsi.c][wsi] distinguish software, dma-buf and strict diagnostic paths. The automatic path can fall back per X11 swapchain. |
| `MALI_IMAGE_TILED` | Disabled | `mali_image_wants_tiled` in [mali_image.c][image] also requires an eligible tiling, image type and sample count. |
| `MALI_TRACE` | No trace path | Supplies the trace destination to instance initialization in [mali_instance.c][instance]. |
| `MALI_RING` | 1 MiB | Ring size passed to `kb_queue_create` by `kbase_device_create` in [mali_backend_kbase.c][kbase]. |
| `MALI_BO_POOL_MB` | **64 MiB** | `POOL_DEFAULT_BYTES` and `kbase_device_create` in [mali_backend_kbase.c][kbase]. The configured value is interpreted in MiB; zero disables retention. |
| `MALI_BO_COHERENT_LOCAL` | Enabled for arch 10, 11 and 13 | The condition in `kbase_device_create` in [mali_backend_kbase.c][kbase] sets the extra BO flag. A present value overrides the condition according to its first character. Older comments describing only v11 are not the current default. |
| `MALI_INT_NOCOH` | Enabled for arch 11, disabled for arch 10 and 13 | Internal-BO allocation policy in `kbase_bo_alloc`, [mali_backend_kbase.c][kbase]; specific allocation classes remain excluded. |
| `MALI_FRAME_TIMEOUT_MS` | **10000 ms** | `mali_hw_init` assigns `h->wait_ms` in [mali_queue.c][queue]. |
| `MALI_FAULT_INJECT` | Disabled | Read by both the [fake backend][fake] and `kbase_device_create` in the [kbase backend][kbase]. The hardware path deliberately submits a faulting instruction. This is a hardware-affecting fault diagnostic, not a host-only test variable. |
| `MALI_PRESENT_FENCE` | Automatic WSI sync-file decision, with waiting for the software-present path | `mali_present_fence_ok` in [mali_queue.c][queue]. An override changes whether a present submission can return before rendering completes. Forcing support without a working fence path can expose an unfinished frame to the compositor. |
| `MALI_QUEUE_CPU_WAIT` | No override | Presence forces the wait decision in `mali_present_fence_ok`, [mali_queue.c][queue], before the present-fence override is considered. |

`MALI_FAULT_INJECT`, `MALI_PRESENT_FENCE`, coherency and queue overrides affect
real hardware. Their inclusion here is not permission to run them or a tuning
recommendation. Device work still uses the approved orchestrator lane, its
ownership checks and its safety gates.

### Fake-backend reads and other test controls

`MALI_FAKE_SLOW_US`, `MALI_FAKE_DUMP` and `MALI_FAKE_BADFLAGS` are read in
[mali_backend_fake.c][fake]. `MALI_FAULT_INJECT` is intentionally excluded
from that classification because kbase also reads it.
A variable appearing in a test does not make its driver-side effect host-only.

Build and farm variables are separate interfaces. See
[CONTRIBUTING.md](../CONTRIBUTING.md), the
[offline guide](../.opencode/skills/mali-open/OFFLINE.md) and
[farm documentation](../tools/farm/README.md). The
[worker rules](../.opencode/skills/mali-open/SKILL.md) state that the farm
remains stopped unless the orchestrator authorizes it.

### The `MALI_OPT_GCM=post` distinction

At this source revision, assigning the value `post` still makes `MALI_OPT_GCM`
present. It therefore enables the ordinary eligible compute GCM pass and
bypasses disk-cache access, just like other present values. The separate
post-pass/register-pressure behavior proposed in [PR #159][gcm-pr] is not
implemented by this revision's `gcm_enabled` predicate. The proposed mode
must not be described as making the assignment inert on main.

To refresh this bounded audit, inspect the reads in the intended revision:

```sh
rg -n 'getenv\("MALI_' vk/src libkbase/src
```

Read each surrounding default and its call sites. Do not copy line numbers
or hardware-verification claims from an older branch.

[snapshot]: https://github.com/pablogonz12/OpenMali/commit/00e27c6efc334330d62597f54fca74dbbdf66864
[fake]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_backend_fake.c
[compile]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_compile.c
[msaa]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_msaa.h
[tf]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_tf.h
[properties]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_physical_device.c
[wsi]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_wsi.c
[image]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_image.c
[instance]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_instance.c
[kbase]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_backend_kbase.c
[queue]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_queue.c
[gcm-pr]: https://github.com/pablogonz12/OpenMali/pull/159
