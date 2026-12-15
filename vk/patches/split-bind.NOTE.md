<!-- SPDX-License-Identifier: MIT -->

# Independent draw binding snapshots

The command and emission owners can apply these patches against main at
b501aaa09defddd3889fc3db4ec0fced5ae6e7ab. The focused draft contains
the patches only. If applying with the prefix snapshots from #598, use
the combined version of split-bind.patch from validation PR #591 at
d5e80a2ed305797f7c67489238d0757aabc38e22. Its initializer and context
account for the tagged push pointer. Apply one version of split-bind.patch, then
set-reuse.patch and the paired draw reference changes.

## State ownership

A descriptor set switch used to snapshot all vertex addresses, lengths and
strides, then copy them again while expanding the draw. Vertex and set
snapshots now have independent flags. Either invalidates the shader resource
table (SRT). Growing the dynamic descriptor count
also forces a dynamic snapshot, even for an all-zero new slot. Zero dynamic
descriptors need no allocation. Each record still references the current
blocks even if its own dirty mask is empty. The mask now shares space with
the flag bytes so a 64-bit draw record still occupies 144 bytes.

A CPU-read indirect draw whose count buffer resolves to zero takes no loop
iterations. Carry its dirty bits to the next surviving record just as for
zero vertices or instances. The new test changes vertex and descriptor state
across six such records and expands the seventh.

## Descriptor reuse

After applying the split, set-reuse.patch lets a set-only rebind keep the
previous shader programs, blend and depth/stencil descriptors, and vertex
driver table. Both shader stages still get the new SRT. The independent
dirty-state check compares counts, set addresses and lengths and dynamic
descriptors before allowing SRT reuse. The FAU blocks still depend on the
viewport, push constants, first vertex and draw ID.

The static group is rebuilt on pipeline, fixed-function or vertex-buffer
changes and on a change of first instance. A GPU-indirect draw can patch
vertex offsets and FAU contents. Neither that draw nor the next draw can
share its static group. Unlike the approach in #163, there is no comparison
of vertex layouts across pipeline changes.

When all per-draw parameters also match, the register path only refreshes
the vertex and fragment SRT pointers. Changed index addresses, scissor,
viewport or other register inputs still block this shortcut. The test
compares both emitted commands against the full register path, checks the
target stage and pointer, and exercises both sides of an indirect draw.

## Verification

Use a disposable checkout under the command and emission owners with
the pinned Mesa headers available.

    git apply --check vk/patches/split-bind.patch
    git apply vk/patches/split-bind.patch
    git apply --check vk/patches/set-reuse.patch
    git apply vk/patches/set-reuse.patch
    git apply --check vk/patches/set-reuse-goldens.patch
    git apply vk/patches/set-reuse-goldens.patch
    timeout 120 vk/tests/build-t_cmd.sh
    mkdir -p vk/out
    timeout 120 cc -Werror -O2 -ffunction-sections -Wl,--gc-sections \
      -Ivk/src -Ithird_party/mesa/include -Ilibkbase/include \
      vk/tests/t_set_reuse.c vk/src/mali_blend.c libkbase/src/draw.c \
      libkbase/src/draw_v13.c -lm -pthread -o vk/out/t_set_reuse
    MALI_DIRTY_CHECK=1 timeout 120 vk/out/t_set_reuse

The fixture checks the selected pointers, resource entries and descriptor
contents against independent rebuilds on v10, v11 and v13. To isolate
the regression, run the same fixture after the first patch alone. The
set-only case should fail its static reuse check.

The accompanying reference patch is for set-reuse.patch only. The first
203 submissions must stay byte-identical on both architectures. In #204,
two draws still execute and both SRT pointers switch to the new table.
The second draw reuses the first draw's shader, blend, depth and vertex
blocks. The v11 stream drops five redundant writes (73 to 68 instructions),
and v13 drops four (76 to 72). Descriptor allocations move by 832 and
768 bytes, respectively. In #205 only the resulting addresses change.
Compare newly decoded output byte for byte with these references. Reject
any other change, including a different resource binding or draw count.

Run the full offline gate and compare all six command-stream goldens. For
timing, compare the same dxvk_frame client on both builds with the same
Mesa pin and compiler flags. Keep the CPU timing separate from phone GPU
validation. Check real rendering, including indirect draws and dynamic
offsets, in the hardware lane before shipping.
