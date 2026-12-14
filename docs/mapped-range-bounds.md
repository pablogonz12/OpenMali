<!-- SPDX-License-Identifier: MIT -->
# Cache ranges end at the current mapping

## Contract and fix

For `VkMappedMemoryRange`, `VK_WHOLE_SIZE` selects bytes from `offset` to the
end of the current application mapping. The allocation may be larger. The
[Khronos range reference](https://docs.vulkan.org/refpages/latest/refpages/source/VkMappedMemoryRange.html)
specifies this distinction and the valid-use rules: offsets are atom-aligned,
explicit ranges lie within the mapping, and a whole-size mapping end is
atom-aligned or is the allocation end (VUIDs 00685, 00686, 01389 and 01390).
Both [flush](https://docs.vulkan.org/refpages/latest/refpages/source/vkFlushMappedMemoryRanges.html)
and [invalidate](https://docs.vulkan.org/refpages/latest/refpages/source/vkInvalidateMappedMemoryRanges.html)
use this structure.

OpenMali previously retained only a mapped boolean. Its allocation-range helper
resolved whole size to the allocation end. With a 65,536-byte allocation mapped
at offset 4,096 for 4,096 bytes, flushing or invalidating from offset 4,096 with
whole size therefore selected `[4096,65536)` instead of `[4096,8192)`.

The memory object now retains an allocation-relative `mapped_end`, published
after a successful backend host touch and cleared on unmap. Cache bounds resolve
whole size against that end before the existing cache-line rounding and BO-size
clamp. Explicit ranges and native consecutive-span coalescing are unchanged.
The public memory client also maps the full allocation before checking its last
byte, then exercises valid partial maps and a shorter remap.

Only the existing legacy map/unmap entrypoints are changed. This tree does not
advertise `VK_KHR_map_memory2` or implement its entrypoints. No API surface is
added. Invalid or unmapped cache calls remain outside the test's contract.

## Reproducible host evidence

Run with the pinned Mesa checkout's public headers, or point `--vulkan-headers`
at an equivalent Vulkan include directory:

```sh
timeout 120 python3 vk/tests/test_mapped_ranges.py
ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  timeout 120 python3 vk/tests/test_mapped_ranges.py --sanitize
timeout 120 python3 vk/tests/test_mapped_ranges.py \
  --source-ref da550d035f51a935be52f92854d24992da8c26d1 --only bounds
timeout 120 python3 vk/tests/test_mapped_ranges.py \
  --source-ref da550d035f51a935be52f92854d24992da8c26d1 --only coalescing
```

The last two commands use the pre-follow-up head of PR #587. The bounds command
is expected to exit 1; the coalescing command is expected to exit 0. `vk/check.sh`
also runs the current-source harness. Its runner emits production-file,
extracted-source, harness and executable SHA-256 values plus the compile command.

| Source / mode | Cache traces | Checks | Failing checks |
| --- | ---: | ---: | ---: |
| Previous #587 head, bounds | 4,116 | 155,732 | 7,136 |
| Previous #587 head, coalescing | 21 | 1,296 | 0 |
| Follow-up, all cases, optimized | 4,137 | 157,027 | 0 |
| Follow-up, all cases, ASan + UBSan | 4,137 | 157,027 | 0 |

These are assertions and recorded traces, not independent Vulkan conformance
cases or performance samples. Observed on an x86-64 host with official Khronos
Vulkan-Headers v1.4.363, whose standard Vulkan/video headers match the repository's
pinned Mesa include tree. Leak detection was disabled for the sanitizer run.

The harness compiles the selected production map/unmap/cache function bodies,
memory-object declaration and actual backend interface. The Mesa object/device
scaffolding and backend callbacks are seams. In particular, its allocation-range
resolver retains the allocation-based contract, so it cannot hide the bug.
Neither the old-source run nor the fixed run executes cache instructions,
dma-buf ioctls, a GPU command or a phone workload.

Coverage includes partial-map tails, remapping to shorter and shifted intervals,
whole-allocation maps, finite and zero lengths, a nonaligned mapping start with
an aligned cache range, and an allocation-tail cache-line round-up. A logical
6 GiB fixture checks arithmetic beyond 32 bits with a map at offset zero and
numeric callback ranges only; it is not a real large allocation. A failed
backend host-touch case confirms no mapping or data pointer is published.

For coalescing, 32 ascending, descending or repeated native spans become one
callback. Gaps and allocation switches preserve callback boundaries and order.
Exported, imported and dma-buf-backed objects retain separate callbacks. Uncached
objects remain no-ops; an absent optional dirty hook is accepted. A separate
2,048-trial generator chooses valid partial mappings and ranges, then compares
the exact cache-line union against an independent bitmap oracle in both cache
directions. Primary witnesses obey the driver's 64-byte noncoherent atom rules.

## Limits and remaining gates

The host seam proves selected byte ranges, callback ordering and coalescing
counts. It does not prove real Mesa object integration, native cache visibility,
dma-buf synchronization, GPU correctness, CPU timing or FPS. Full `vk/check.sh`
with the real Mesa build, on both supported host architectures, remains the
integration gate. The updated public client was compiled with the real public
Vulkan headers; this workspace lacks the complete Mesa build needed to run it.
The earlier PR timing results are historical and were not rerun for this change.

Reusable lesson: distinguish allocation-relative whole-size helpers from the
current-mapping meaning of `VkMappedMemoryRange`; preserve the mapping end through
map success, unmap and remap, and check range selection with recording callbacks.
