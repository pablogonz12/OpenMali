# Graphics/compute descriptor bind-point oracle

This standalone Vulkan 1.1 fixture accompanies #414. It does not use a
window, a game, or any device-management tool. The case is independent of
the sparse uniform-buffer write footprint covered by #457.

## Build and reference check

From the repository root, with a C compiler, Vulkan headers, Python 3,
`glslangValidator` and `spirv-val`:

```sh
out=$(mktemp -d)
vk/tests/descriptor-bindpoints/build.sh "$out"
VK_DRIVER_FILES=/absolute/path/to/one-reference-icd.json \
  timeout 45s "$out/bindpoint-gpu" >"$out/result.log" 2>&1
```

Record the exit code and keep the whole log. The program opens the Vulkan
loader (`libvulkan.so.1`) dynamically. Select one manifest that exposes
exactly one graphics+compute device. For ARM64 glibc, use an existing Linux
cross-compiler via `CC` and, if its sysroot does not provide Vulkan headers,
set `VULKAN_HEADERS` to the directory containing `vulkan/vulkan.h`. The output
must remain outside the working tree; only the normal executable is a probe
artifact. No SPIR-V, executable, or fault-injection variant is checked in.

## What counts as a pass?

The fixture binds different UBO contents and aligned dynamic offsets to
graphics and compute. It reads back a 4×4 RGBA8_UINT image and two independent
SSBO regions: compute's result and an untouched graphics guard. It runs both
bind orders, with a fence and pool reset between cases. The controls rebind
before each consumer; the interleave cases must retain both bindings.

A pass is exit 0, the intended device in the `GPU:` line, and exactly one
`PASS` row for each of:

- `control-g-then-c`
- `control-c-then-g`
- `interleave-g-then-c`
- `interleave-c-then-g`

Each row must contain `rgba=0b,1d,35,47 wrong_pixels=0`,
`G=aa10a001,aa10a002,aa10a003,aa10a004` and
`C=00000065,00000083,00000097,000000d3`. Both desktop RADV (RX 9070 XT) and
the lavapipe software reference returned all four matching rows. Those
reference results establish the oracle, not OpenMali hardware acceptance.

Exit 1 is a readback mismatch. If both controls pass, a targeted interleave
mismatch isolates the tested binding sequence; keep the exact row rather than
assuming any specific driver implementation. A wrong device, missing or
duplicate row, failed control, exit 2, or timeout is inconclusive.

For OpenMali hardware admission, hand the build to the device owner through
the project's existing exclusive test route. Pin the exact accepted OpenMali
commit and hash, fixture and SPIR-V hashes, manifest and loader, target
phone/GPU, and route restore/idle receipt alongside the exit code and log.
Do not infer acceptance from the desktop references, fake CI, or a stale
driver. Do not treat this offscreen probe as a Steam/WSI or performance test.
