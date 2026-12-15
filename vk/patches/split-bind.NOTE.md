<!-- SPDX-License-Identifier: MIT -->

# Independent draw binding snapshots

The command and emission owners can apply this patch against main at
b501aaa09defddd3889fc3db4ec0fced5ae6e7ab. The focused draft contains
the patch only. If applying with the prefix snapshots from #598, use
the combined version of split-bind.patch from validation PR #591 at
d5e80a2ed305797f7c67489238d0757aabc38e22. Its initializer and context
account for the tagged push pointer. Apply one version only.

## State ownership

A descriptor set switch used to snapshot all vertex addresses, lengths and
strides, then copy them again while expanding the draw. Vertex and set
snapshots now have independent flags. Either invalidates the same static
descriptor reuse decisions as before. Growing the dynamic descriptor count
also forces a dynamic snapshot, even for an all-zero new slot. Zero dynamic
descriptors need no allocation. Each record still references the current
blocks even if its own dirty mask is empty. The mask now shares space with
the flag bytes so a 64-bit draw record still occupies 144 bytes.

A CPU-read indirect draw whose count buffer resolves to zero takes no loop
iterations. Carry its dirty bits to the next surviving record just as for
zero vertices or instances. The new test changes vertex and descriptor state
across six such records and expands the seventh.

## Verification

From a clean disposable checkout under the command and emission owners:

    git apply --check vk/patches/split-bind.patch
    git apply vk/patches/split-bind.patch
    timeout 120 vk/tests/build-t_cmd.sh

Run the full offline gate and compare all six command-stream goldens. For
timing, compare the same dxvk_frame client on both builds with the same
Mesa pin and compiler flags. Keep the CPU timing separate from phone GPU
validation. Check real rendering, including indirect draws and dynamic
offsets, in the hardware lane before shipping.
