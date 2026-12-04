# Single-file glibc Vulkan diagnostics

For tests such as t_vk_compute that load shader files through fopen, embed the
needed SPIR-V at link time. This is a diagnostic packaging tool, not a driver
change. It avoids creating extra guest files or extracting a temporary archive.

From the source checkout, with a glibc C compiler (native or cross) and the
appropriate Vulkan headers:

```sh
python3 tools/embed-probe-spv.py vk/shader/dynbuf.comp.spv > embed.c
cc -std=gnu11 -O2 -Ithird_party/mesa/include vk/tests/t_vk_compute.c \
  embed.c -Wl,--wrap=fopen -ldl -lm -pthread -o compute-probe
./compute-probe --direct /path/to/icd.so --only dyn --spv-dir @embedded
```

For the opt-in ubo64 diagnostic in PR #458, use its source revision and embed
ubo64.comp.spv instead, with --only ubo64. Build a real AArch64 glibc
executable for device use. Use only an approved single-file diagnostic runner
with the verified ICD and executable SHA256. No additional shader files need
to be deployed. An unknown embedded name fails, ordinary fopen calls retain
their original behavior, and embedded assets are read-only. The generator
checks the SPIR-V container header; use spirv-val separately for semantics.
A fake backend pass explicitly skips GPU readback.

Host regression: python3 tools/test_embed_probe_spv.py
