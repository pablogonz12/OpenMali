# Reuse fragment constants across vertex changes

Only the command emission owner should apply this change to `vk/src/mali_cs_emit.c`.
The patch applies to b501aaa and to the final validation tree of #601.
Apply with `git apply vk/patches/fragment-fau.patch` from the repository root.

The existing static-state check guards the fragment program, promoted immediates, blend state, v13 blend descriptor words, and both sides of indirect draws. Changes to base vertex, draw index or viewport affect only the vertex table. A dirty push block is safe for the fragment stage only if the compiler recorded zero push bytes. A dynamic push offset produces UINT32_MAX and forces a rebuild. No comparison reads the GPU arena. The vertex path still updates independently. Rebinding sets every draw needs #599 for the same static reuse opportunity as #605.

## Checks

From the repository root with Mesa headers available, run this test before and after applying the patch. The previous code fails the viewport-only check. The test compares each FAU block to a full rebuild on v10, v11 and v13. It includes push changes, blend constants, indirect transitions and allocation failure.

```sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
timeout 120 cc -O1 -Wall -Werror -ffunction-sections -Wl,--gc-sections \
  -Ithird_party/mesa/include -Ivk/src -Ilibkbase/include \
  vk/tests/t_fragment_fau.c vk/src/mali_blend.c \
  libkbase/src/draw.c libkbase/src/draw_v13.c -lm -pthread -o "$tmp/fau"
MALI_DIRTY_CHECK=1 timeout 120 "$tmp/fau"
```

Run the offline gate, then inspect any changed addresses and instruction counts in the golden traces. Verify shader inputs before updating any reference. On X8 check readback with changing vertex transforms, fragment push colours, indirect draws and blending. Compare menu and game frame time distributions, arena bytes and command stream size with the same build options.
