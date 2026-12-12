<!-- SPDX-License-Identifier: MIT -->
# Clear the colour slot selected by BeginRendering

This patch awaits the command-recording owner. It changes vk/src/mali_cmd.c and adds a regression in vk/tests/t_cmd.c. The branch itself keeps both files untouched.

BeginRendering selects the first non-null view. A full-area clear before the first draw instead hard-codes slot zero. With only slot one bound, clearing the first slot can redirect the clear to the second, and a clear of the second can be dropped. Both the quad and folded paths now require a live colour target and the selected index. This remains a single-target implementation. Reconcile this change with PR #358 before integrating multiple targets. Layer handling is separate.

## Apply and verify

From a clean checkout at b501aaa09defddd3889fc3db4ec0fced5ae6e7ab or a compatible revision, run

```sh
git apply --check vk/patches/clear-attachment-slot.patch
git apply vk/patches/clear-attachment-slot.patch
timeout 120 bash vk/tests/build-t_cmd.sh
bash vk/check.sh
```

The existing slot-zero control is followed by a two-slot rendering with only slot one populated. The test inspects the captured frame before EndRendering, verifies that clearing the null slot changes nothing, then checks the folded value on slot one. In a separate worktree, apply only the test hunk to confirm failure on the old recorder. No golden changes are expected.

A standalone host probe of the extracted guards and fold code found 9 wrong decisions in 60 probes before the patch and zero after. This is separate from the full Mesa-linked command test. CI on the patch-only branch cannot run the modified recorder.

Before integration run v13 smoke and daily plus v10 smoke on the own driver. Verify RGBA readback with slot zero, a null first slot and a later bound slot. Compare before-draw, post-draw and partial clears, and preserve untouched pixels. Confirm hardware results independently of the recording test.
