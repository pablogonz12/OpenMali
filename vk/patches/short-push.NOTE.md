<!-- SPDX-License-Identifier: MIT -->

# Short graphics push snapshots

The command and emission owners can apply this patch together against
b501aaa09defddd3889fc3db4ec0fced5ae6e7ab. The focused branch stages the
patch only. The temporary validation branch applies it to both translation
units and rebuilds all consumers of the internal record layout.

A dirty graphics push used a 512-byte pool block even for the 16-byte vertex
update in t_vk_draw's dxvk_frame. Keep 32 bytes per graphics stage until a
write to either stage crosses that boundary. The prefix occupies 64 bytes.
The flag shares an existing padding gap in the 64-bit draw record. Recreate
the zero tails at expansion even if a preload or transform feedback (XFB)
draw left a nonzero tail. Reset the sticky wide flag with the command buffer.
Compute writes are independent. Preload and XFB snapshots stay full size.

XFB previously added bits to the local dirty mask after storing the record's
mask. Publish both flags before taking the snapshot and restore application
push bytes on the first pipeline change away from XFB.

## Reproduction

From a clean disposable checkout under the command and emission owners:

    git apply --check vk/patches/short-push.patch
    git apply vk/patches/short-push.patch
    timeout 120 vk/tests/build-t_cmd.sh

Run the full offline gate in CI. The extra command tests check both stages,
offsets 28, 32 and 252, partial updates, expansion onto dirty storage, reuse,
rerecording and synthetic XFB pipeline transitions. Verify the unchanged
command stream goldens. For timing use the same t_vk_draw client and Mesa
pin for both drivers, alternate process order on one CPU and record binary
hashes. The fake backend cannot establish Steam or Megabonk frame rates.
