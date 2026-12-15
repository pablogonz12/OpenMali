# Descriptor copies across sparse bindings

This follows up PR #580 at `dd4e9c5fd6a2bd396e2ab080123fc3ff45944961`.
That revision batches copies contained in a binding, but copies crossing a
binding boundary still perform one copy per descriptor. The new path copies
the largest run that fits the remaining source binding, destination binding,
and requested count. Each boundary ends the run, including when binding
numbers are sparse or the source and destination roll over at different points.

The existing fitting-array path also handles a single descriptor; a dynamic
singleton retains its direct structure assignment. The immutable-sampler and
conversion fallback, inline block handling, and storage-write marking remain
separate. No feature advertisement or rendering-quality setting changes.

The [Vulkan copy rules](https://docs.vulkan.org/refpages/latest/refpages/source/VkCopyDescriptorSet.html)
permit binding rollover and require disjoint source/destination descriptor
ranges when copying inside one set. The tests use matching descriptor types,
populated starting bindings, in-range counts, and disjoint same-set ranges.
They exercise the driver helper with fake resource metadata, rather than a
Vulkan application or shader execution.

## Correctness and operation counts

`t_desc.c::test_copy_runs` adds 77 copy cases across 11 descriptor types:
six lengths (1, 2, 7, 15, 32, 47) and one same-set copy per type. Independent
flat ordinal maps identify the expected destination slots. Complete slot and
dynamic arrays are compared, including guard elements; source data must stay
unchanged, destination storage marks must survive, and only storage copies
may import the source's full-sweep flag. Existing copy-dependency cases run too.

`test_descriptor_copy.py` compiles the selected production function bodies
and actual driver fields with real Vulkan headers. The unused embedded Mesa
object headers are stand-ins. Its recording build counts only copies inside
the driver function, then runs the same test bodies used by `t_desc`.

| Work in the 77-case matrix | PR #580 baseline | Candidate |
| --- | ---: | ---: |
| Slot `memcpy` calls | 1,116 | 234 |
| Slot bytes copied | 39,680 | 39,680 |
| Dynamic scalar assignments | 248 | 16 |
| Dynamic bulk copies | 0 | 36 |
| Dynamic bytes in bulk copies | 0 | 3,712 |

Byte, guard, source and mark checks pass before and after the change. The two
operation-count assertions fail on the baseline and pass on the candidate.
The candidate also passes ASan+UBSan. LeakSanitizer cannot run under this
host's ptrace supervision; the passing run used `detect_leaks=0`, so it does
not establish leak freedom. Full pinned-Mesa `t_desc` and ICD CI remain
separate gates. No device, game, power or thermal measurements were performed.

## Scoped host CPU timing

Measured on an AMD EPYC 7763, x86-64, GCC 14.2.0 with `-O2`. Each helper was
compiled in a separate translation unit without instrumentation, sanitizers
or LTO. Both variants use identical hot data, one permitted CPU, process CPU
time, 20,000 warm-up calls and seven alternating-order pairs of 500,000 calls.
Complete destination data is compared after each pair. The table gives the
median nanoseconds per helper call from the recorded final run.

| Case | Baseline ns | Candidate ns | Change |
| --- | ---: | ---: | ---: |
| Sampled image, sparse 32 | 202.247 | 73.500 | -63.7% |
| Combined image/sampler, sparse 32 | 200.398 | 82.431 | -58.9% |
| Dynamic UBO, sparse 32 | 131.953 | 57.144 | -56.7% |
| Storage buffer, sparse 32 | 198.610 | 78.026 | -60.7% |
| Sampled image, one binding, 16 | 13.343 | 14.151 | +6.1% |
| Combined image/sampler, one binding, 16 | 18.199 | 18.450 | +1.4% |
| Dynamic UBO, one binding, 16 | 9.245 | 9.322 | +0.8% |
| Sampled image, single descriptor | 10.141 | 7.458 | -26.5% |
| Combined image/sampler, single descriptor | 10.419 | 7.717 | -25.9% |
| Dynamic UBO, single descriptor | 7.316 | 6.241 | -14.7% |

The unchanged 16-element fitting-array controls were 0.077 to 0.808 ns slower
in this run. These small host differences are reported without claiming a
universal speedup. Sparse-copy savings concern this isolated CPU helper.
They do not measure Vulkan entrypoint overhead, X8 performance, FPS, frame
consistency, GPU work or comparison with a Steam Deck.

[Raw paired samples and provenance](../bench/descriptor-copy-runs-2026-12-15.jsonl)
include production, extracted-body and binary SHA256 values. Candidate
`mali_descriptor.c` SHA256:
`4c403dc83194a286c086fb79ab161d28f0da16146758473ebff919c348c596af`.

## Reproduce

Use the pinned Mesa include directory or matching Vulkan-Headers v1.4.363.
From the repository root:

```sh
timeout -k 5 120 python3 vk/tests/test_descriptor_copy.py --vulkan-headers "$MESA_SRC/include"
timeout -k 5 120 env ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  python3 vk/tests/test_descriptor_copy.py --sanitize --vulkan-headers "$MESA_SRC/include"
timeout -k 5 120 python3 vk/tests/test_descriptor_copy.py --vulkan-headers "$MESA_SRC/include" \
  --benchmark-against dd4e9c5fd6a2bd396e2ab080123fc3ff45944961
```

For the before case, pass `--source-ref dd4e9c5fd6a2bd396e2ab080123fc3ff45944961`.
Its operation-count assertions should fail. Add `--allow-element-copies` to
measure that baseline while retaining the correctness assertions.

Lesson: measure copy work at both binding boundaries. A long logical copy
does not imply contiguous physical slots, and equal results alone cannot
show that per-descriptor CPU work has been removed.
