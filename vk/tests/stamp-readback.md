<!-- SPDX-License-Identifier: MIT -->
# Repeated partial LOAD pixel checks for #375

Each of sixteen passes stamps a different opaque colour onto a green background. Fixed-size 16 by 16 scissors and a full-screen quad keep coverage predictable. The checker verifies the complete readback, including previous stamps and untouched pixels. The background must be exact and painted components must be within one 8-bit step.

Use a device build of t_vk_feat with matching quad.vert.spv and stamp.frag.spv. Record the loaded driver revision, binary hash, GPU and settings alongside the process exit code. Keep one log per run. In a new output directory, for example, run

```sh
timeout 120 ./t_vk_feat --direct ./libvulkan_mali.so --spv-dir ./shader --only stamp_each > stamp_each.jsonl &&
python3 check_stamp_receipt.py stamp_each stamp_each.jsonl
```

| Case | Difference from the compact test |
|---|---|
| stamp_each | 64 by 64 pixels, row order, whole-image copy after every pass |
| stamp_last | Read back only after pass 16 |
| stamp_full | Full render area, unchanged scissor |
| stamp_quadrant | Finish each group of two by two stamps before moving on |
| stamp_spaced | 256 by 256 pixels with 64-pixel spacing and green gaps |

Use the same test and driver build for each control. Require exit zero and a matching full sequence. The helper validates the JSON stream only. Use `python3 check_stamp_receipt.py --selftest` for fabricated pass and failure streams.

This uses one submission per stamp and a quad in place of the old point workload. The independent fake trace cases remain available for descriptor checks. The new cases reject the fake backend. To regenerate the fragment module from vk/shader, run `glslangValidator -V --target-env vulkan1.1 stamp.frag -o stamp.frag.spv` and `spirv-val --target-env vulkan1.1 stamp.frag.spv`.
