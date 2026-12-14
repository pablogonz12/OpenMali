<!-- SPDX-License-Identifier: MIT -->
# BO registry removal microbenchmark

This optional host benchmark measures the CPU work of removing records from the
kbase backend's cache-sync registry. It is outside the normal CI test path.
It does not measure `bo_free` end to end, GPU work, phone performance or game FPS.

## Reproduce

Run from a checkout containing baseline commit
`1ab474efc5d1fd8d519c868e02bae1a754532419` and the indexed-removal change:

```sh
bench/bo-registry/run.sh
```

Requirements are a C compiler, Python 3, git and Vulkan headers. If the headers
are outside the compiler's normal search path, set
`CFLAGS=-I/path/to/Vulkan-Headers/include`. `BASELINE`, `CC`, `OUT` and
`LDFLAGS` can also be overridden. Results and binary/source checksums are written
under `bench/bo-registry/out/` by default. Keep the default optimization flags
when comparing with the recorded measurements.

The script extracts the exact old `track_bo` function from the baseline commit
and includes the current backend source. Both functions run in one executable
with identical noinline call boundaries, uncontended mutexes and record arrays.
Unused backend functions are discarded at link time, so no kernel or GPU
operations are needed. Both versions use the candidate record layout to isolate
the removal algorithm; allocation cost and the different metadata footprint in
an application are outside the timed region.

The process pins itself to its first allowed logical CPU. Each case warms both
versions, then measures eleven pairs while alternating which version runs first.
Each sample contains `200000 / live_records` complete removal batches. Array
reset and index initialization happen outside timing. `CLOCK_MONOTONIC_RAW`
measures elapsed nanoseconds per removal, including mutex and wrapper overhead.
The permutations are deterministic. `front` always removes current slot zero;
`forward` removes records in their original allocation order.

## Recorded host result

The committed [raw pairs](results.jsonl) were produced by GCC 14.2.0 on x86-64
with `-O2`, assertions enabled and no LTO. Default build flags, the baseline and
local measured source commits, and SHA-256 hashes are in
[metadata.json](metadata.json). Flag overrides are not captured in this record;
record `CFLAGS` and `LDFLAGS` separately when supplying them. Machine provenance
is limited to the architecture, logical CPU and compiler; CPU model and kernel
were not recorded. One binary contains
both before and after paths, so the binary checksum identifies both measured
implementations. The candidate driver source is unchanged by the later
benchmark-documentation commit.

| Live records | Removal order | Before, median ns | After, median ns | Old comparisons per batch |
|---:|:---|---:|---:|---:|
| 8 | forward | 11.951 | 12.379 | 20 |
| 64 | permuted | 17.100 | 11.619 | 1,122 |
| 512 | permuted | 60.638 | 10.805 | 66,848 |
| 4,096 | front | 10.325 | 10.769 | 4,096 |
| 4,096 | permuted | 349.995 | 10.616 | 4,211,869 |

Every raw pair is retained, including the small-set and best-case regressions.
These are elapsed host microbenchmark results and will vary with the machine
and system load. The production record grows from 80 to 88 bytes on this host.
The new path loads a saved index and the current tail instead of searching;
debug bounds and identity assertions remain enabled. The old search performs
up to `N * (N + 1) / 2` pointer comparisons when removing `N` records in reverse
allocation order. The new path performs a bounded amount of work per release.

Correctness is tested separately by `vk/tests/build-t_bo_registry.sh` and the
existing registration-failure, BO-pool and cache-sync suites. Timing thresholds
are deliberately not correctness gates.
