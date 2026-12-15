<!-- SPDX-License-Identifier: MIT -->

# Avoid clearing a vertex table twice

The emission owner can apply this patch to b501aaa09defddd3889fc3db4ec0fced5ae6e7ab.
The draft leaves the protected emitter unchanged.

Every attribute slot is initialized by kb_draw_attr_1d or kb_draw_attr_unused.
Every active buffer slot is initialized by kb_draw_buffer, including holes
below the highest binding. All three packers write all eight words on main
and in #558. The dummy sampler still needs its explicit zero slot. When no
binding is used, the reserved buffer slot also needs a zero fill.

## Host regression

Build from the repository root with the pinned Mesa checkout. The fixture
includes the emitter to test the actual packing path. It checks full table
bytes with two arena fill patterns and counts whole-table clears in that
path. The allocator also verifies the expected table size and location.

    mkdir -p vk/out
    timeout 120 cc -O2 -Werror -ffunction-sections -Wl,--gc-sections \
      -Ithird_party/mesa/include -Ivk/src -Ilibkbase/include \
      vk/tests/t_vertex_table.c vk/src/mali_blend.c \
      libkbase/src/draw.c libkbase/src/draw_v13.c -lm -pthread -o vk/out/vertex-table-test
    timeout 120 vk/out/vertex-table-test --allow-preclear
    timeout 120 vk/out/vertex-table-test

Before applying, only the first invocation allows the redundant clears.
In a fresh disposable checkout under the emission owner, apply the patch,
rebuild the test and require the second invocation to pass.

    git apply --check vk/patches/vertex-table.patch
    git apply vk/patches/vertex-table.patch

The 6,192 comparisons cover v10, v11 and v13 with 0 to 16 attributes, all
highest binding slots, instance and vertex attributes, static and dynamic
strides, indirect and direct inputs. They measure requested clear bytes.
Neither memory bus traffic nor phone frame time is inferred from that count.
