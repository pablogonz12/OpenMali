<!-- SPDX-License-Identifier: MIT -->
# Command-owned meta allocation lists

## Production change

Meta copies, clears, query copies and attachment preloads keep their GPU-visible
descriptors and staged data until the recording command buffer is reset or
destroyed. Store the existing `mali_meta_mem` list in `mali_cmd_buffer` itself.
Preload and materialization can then address it directly. The process-global
command-buffer registry, its linear scans, its mutex and its allocations disappear.
The shader/device allocator and its separate mutex are unchanged.

This continues PR #212's stable lifetime fix. The comparison baseline is its
heap-entry implementation after merging main, public commit
`fee60b57106f9b1286cd6e206daff72e9e3b270f`, with parents
`48794ccd9b12e2b49423aa1e6776e267cd49bea6` and
`b501aaa09defddd3889fc3db4ec0fced5ae6e7ab`. It is not a comparison against
main's earlier registry implementation. The tested local merge
`ff1ef8c20ebf4963413b4f454db08ad0268bfe39` has the identical tree
`2406ce4f5354463b302fd6b35861ab79a7a66c4e`.

The field is one pointer plus two unsigned counters, 16 bytes on the tested
x86-64 ABI, in every command buffer including buffers that never record meta
work. For an active command buffer it replaces a separately allocated 24-byte
registry entry plus a slot in the pointer vector, before allocator overhead.
The actual GPU resource allocation list is still lazy.

## Ownership and cleanup audit

`mali_cmd_create` zero-initializes the complete object. `reset_state` already
calls `mali_meta_cmd_forget`, and both the command-buffer reset and destroy
operations call `reset_state`. Beginning an already recorded buffer invokes the
runtime's reset path. Command-pool reset/free/destroy use those same operations.
All three preload call sites and both wrapper paths pass the owning
`mali_cmd_buffer`; no additional temporary owner or pointer cache is introduced.

The forget hook releases a list when its array is allocated. This includes an
empty array left after device allocation failed. An untouched command buffer
skips the release callback. The normal meta resource failures still return
`-ENOMEM` from preload and set the existing sticky Vulkan error from emit.
Only the separate bookkeeping-allocation failure points are removed.

[Vulkan command-pool host synchronization](https://docs.vulkan.org/refpages/latest/refpages/source/VkCommandPool.html)
includes recording, allocation, freeing and reset. Different command pools can
record concurrently. Each test worker owns its own command buffers; no test
records and resets one buffer concurrently.

## Host regression evidence

**PROVEN on host:** `vk/tests/test_meta_cmd.py` compiles the production
preload/emit/forget bodies and the production core allocation-list growth and
release functions. The Mesa command-buffer shell, error/frame hooks and shader
work use narrow host seams. It checks independent command ownership, repeated
reset/forget, reuse, parallel recording by eight owners, list-allocation and
device-allocation failure, cleanup of an allocated empty list, and unchanged
error propagation. Each run balances 10,250 resource allocations and releases.

Both the refreshed stable baseline and the candidate pass those lifecycle
checks. The new zero-registry case makes registry allocation unavailable:
the baseline reports bookkeeping `-ENOMEM`, while the candidate still records
preload and emit work, with zero registry allocations and zero registry lock
acquisitions. Candidate ASan, UBSan and TSan runs pass. The focused TSan run uses
no suppressions. LeakSanitizer was disabled in
the available host environment; explicit allocation/free accounting still runs.

Commands from the repository root, each bounded by `timeout 120`:

```sh
timeout 120 python3 vk/tests/test_meta_cmd.py
timeout 120 python3 vk/tests/test_meta_cmd.py --source-ref fee60b57106f9b1286cd6e206daff72e9e3b270f --lifecycle-only
# Expected failure of the new allocation/lock requirement on the stable baseline:
timeout 120 python3 vk/tests/test_meta_cmd.py --source-ref fee60b57106f9b1286cd6e206daff72e9e3b270f
timeout 120 env ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 vk/tests/test_meta_cmd.py --sanitize
timeout 120 env CC='cc -fsanitize=thread -fno-omit-frame-pointer -g' python3 vk/tests/test_meta_cmd.py
```

The excerpt test does not compile Mesa's command-buffer layout or replace full
ICD integration. `vk/check.sh` also runs the existing loader-free `t_vk_mt` against
both fake GPU architectures. Full native and aarch64 driver gates remain required.
No phone or device-farm run is part of this evidence.

## Existing stress-client fixture repairs

The refreshed #212 stress client now requests Vulkan 1.2 with buffer device
address and host query reset enabled, matching its shader and query operations.
It resets fresh queries before reading results and binds the storage buffer
before descriptor updates. These follow
[query initialization](https://docs.vulkan.org/refpages/latest/refpages/source/vkGetQueryPoolResults.html),
[host reset enablement](https://docs.vulkan.org/refpages/latest/refpages/source/vkResetQueryPool.html)
and [buffer descriptor binding](https://docs.vulkan.org/refpages/latest/refpages/source/VkWriteDescriptorSet.html)
requirements.

A read/write lock keeps default-cache pipeline creation and cache reads
concurrent while making
[destination-cache merge access exclusive](https://docs.vulkan.org/refpages/latest/refpages/source/vkMergePipelineCaches.html).
The second cache-data query accepts `VK_INCOMPLETE` if concurrent creation grew
the cache after sizing. A launch barrier checks `pthread_create`, joins only
created workers and prevents Vulkan work from starting after partial launch
failure. `test_mt_startup.py` covers four injected launch-failure positions and a
successful launch. It also checks native, ASan/UBSan and TSan artifact selection;
`MALI_TSAN=1` now selects `native-tsan` and its runtime. The existing optional
TSan build flags and suppression file remain the baseline behavior.

## Optional CPU microbenchmark

**PROVEN on host, narrowly scoped:** the benchmark executes the actual production
preload wrapper against the same opaque no-op resource seam in both builds. It
measures registry/wrapper CPU work only. It excludes shader compilation, GPU
resource allocation, full Vulkan recording and GPU execution.

```sh
timeout 120 python3 vk/tests/bench_meta_cmd.py --before fee60b57106f9b1286cd6e206daff72e9e3b270f --output bench/meta-cmd-host-2026-12-14.json
```

Seven paired trials, alternating before/after order, used one pinned allowed CPU
and two million calls per trial. Raw nanosecond totals, ranges, compiler command,
host details, and source/binary hashes are in
`bench/meta-cmd-host-2026-12-14.json`.

| Active command buffers | Stable registry, median ns/call | Inline list, median ns/call |
| --- | ---: | ---: |
| 1 | 13.25 | 2.06 |
| 64 | 53.94 | 1.96 |
| 1024 | 515.09 | 1.96 |

**HYPOTHESIS for a phone workload:** removing registry scans and registry lock
contention reduces some host recording work. Its effect on frame time or a game
requires a measured integration build on hardware. No such result is claimed.
