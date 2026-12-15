<!-- SPDX-License-Identifier: MIT -->

# Inline one static descriptor set

This change builds on the split snapshots and descriptor reuse from #599
at a803c1712c77f991a59c812c5a50a9cb220c729d. Command and emission owners
can reproduce it on a disposable checkout of b501aaa using the following
commands after bringing in the staged patch files from both drafts.

    git apply vk/patches/split-bind.patch
    git apply vk/patches/set-reuse.patch
    git apply vk/patches/set-reuse-goldens.patch
    git apply --check vk/patches/single-set.patch
    git apply vk/patches/single-set.patch
    timeout 120 vk/tests/build-t_cmd.sh

When exactly one nonempty set is active with no dynamic descriptors,
the draw record contains the GPU address alongside the byte count.
The byte count identifies the active union member. Empty sets, multiple
sets, dynamic descriptors and preload records keep the full snapshot.
Placing the existing indirect control flag beside the other booleans
leaves room for that length in the 144-byte record on 64-bit hosts.

The test covers a vertex-only draw that must retain the inline binding
after two skipped indirect draws. It also checks a zero-byte set, a switch
to the inline representation, a second binding and an inherited multi-set
snapshot. Verify the unchanged command streams with the full offline suite.

The validation branch #601 also contains the short push snapshot from
#598. Its initializer and record layout differ, so use that branch to
test the combined changes. Never apply two versions of the same change.
