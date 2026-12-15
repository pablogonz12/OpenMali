<!-- SPDX-License-Identifier: MIT -->

# Recycle medium draw lists

The command emission owner can apply this to b501aaa in a disposable
checkout with the pinned Mesa headers.

    git apply --check vk/patches/draw-recycle.patch
    git apply vk/patches/draw-recycle.patch
    timeout 120 bash vk/tests/test-draw-recycle.sh

A frame takes a recycled list only on the first growth beyond 128 records.
The cache keeps at most four finished arrays and at most 4,096 records
in total (576 KiB for 144-byte records), separate from the existing frame
pool. It retains capacities from 256 through 2,048. A different pass order
can cause an array to grow again or give a short pass a larger capacity
than it needs. Larger lists and excess entries are freed.

Ownership transfers only on frame finish. Submission copies never put
the original list back. Indirect expansion still owns a separate array
compatible with free. Transfers use the existing pool mutex. Copying
and heap operations occur outside that lock. An unsuccessful growth
leaves the live prefix intact. New slots remain uninitialized until a
record is committed, as they do with realloc.

The first test links against the public frame API and counts allocations
for three simultaneously live passes. The second runs eight concurrent
recorders and checks the bounds under the mutex, along with failure and
retry after taking a recycled array. Follow with the full offline suite.
The allocation and memory tradeoff still requires device validation.
