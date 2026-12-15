# Ignore unbound depth and stencil aspects independently

The full-area path in `vk/src/mali_cmd.c` folds clears into the framebuffer before the first draw. A missing depth or stencil view currently poisons the command buffer and drops later clears. The [Vulkan rule for vkCmdClearAttachments](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdClearAttachments.html) makes just that unbacked aspect a no-op. The partial clear path already masks out absent aspects.

The patch includes `vk/tests/t_cmd.c` coverage for depth-only, stencil-only, both and neither, each cleared with the three nonempty masks. All twelve cases also request a later colour clear. Each verifies the backed values, absence of an extra draw, and successful recording. This is separate from the colour slot selection in #537.

## Owner verification

Apply from the repository root with `git apply vk/patches/clear-absent-aspects.patch`. Run `timeout 120 bash vk/tests/build-t_cmd.sh` after the standard build, repeat `KB_FAKE_ARCH=13 timeout 120 vk/out/native/tcmd/t_cmd13 --extra` and run the complete offline checks. The change should leave existing valid draw streams alone. Investigate any golden changes before accepting them.

Before integration on X8, read back a colour clear following an absent depth or stencil clear and check the backed depth or stencil plane on mixed cases. Repeat a partial clear with sentinel pixels outside the rectangle. Check the game scene separately.
