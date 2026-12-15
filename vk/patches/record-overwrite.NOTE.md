<!-- SPDX-License-Identifier: MIT -->

# Avoid clearing fully replaced recording blocks

This is an optional follow-up for the command and emission owners.
Apply the patches to b501aaa in this order in a disposable checkout
with the pinned Mesa checkout. Bring the staged patch files from #599,
#602 and this draft into vk/patches first.

    git apply vk/patches/split-bind.patch
    git apply vk/patches/set-reuse.patch
    git apply vk/patches/set-reuse-goldens.patch
    git apply vk/patches/single-set.patch
    git apply --check vk/patches/record-overwrite.patch
    git apply vk/patches/record-overwrite.patch
    timeout 120 vk/tests/build-t_cmd.sh

The draw-list recycling change in #603 is independent. For the combined
version with the short push blocks of #598, see the applied validation
in #601. The short form also writes both stage prefixes in full.

The existing frame allocator still clears the entire rounded allocation.
A second entry point to the same pool skips the clear only for snapshots
where the writer initializes every member. Dynamic descriptors initialize
the count and exactly that many entries. No reader may consume the trailing
alignment padding. The pipeline and fixed state still use cleared storage.

The tests recycle a block filled with 0xab and check both allocation
contracts, including zeroed alignment padding for a 17-byte neighbor.
The recording test checks unused vertex and set slots for contamination.
Run the full offline suite and compare all decoded command streams.
