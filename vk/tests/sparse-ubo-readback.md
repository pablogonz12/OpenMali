# Sparse UBO descriptor update readback

This standalone, headless Vulkan 1.1 probe complements the descriptor-byte
checks in `t_desc`. It executes a compute shader through the selected Vulkan
ICD. No desktop session, Steam, APK, device setting, validation-layer install
or fake OpenMali backend is needed. The test requires a device exposing coherent
host-visible memory for the small buffer.

## Build and run on Linux

Requires a C compiler, Vulkan headers, the Khronos Vulkan loader, `glslangValidator`,
`spirv-val` and Python 3. From the repository root:

```sh
out=$(mktemp -d)
vk/tests/build-t_vk_sparse_ubo.sh "$out"
# Select one manifest that exposes exactly one GPU. Change this path for lavapipe.
manifest=/usr/share/vulkan/icd.d/radeon_icd.json
timeout -k 5s 20s env VK_DRIVER_FILES="$manifest" VK_ICD_FILENAMES="$manifest" \
    "$out/t_vk_sparse_ubo"
```

For lavapipe, select the distribution's matching `lvp_icd*.json` manifest
instead. The first output line identifies the selected device. For ARM64 glibc
cross builds, set `CC` to an ARM64 compiler executable and `VULKAN_HEADERS` to
the include directory containing `vulkan/vulkan.h`; the build does not link a
host Vulkan loader into the binary. A device run needs its own ARM64 Vulkan
loader and a manifest for the OpenMali ICD under test. Pin the exact executable,
shader, ICD and driver revision when saving results.

## Existing CTS shim compatibility

A CTS guest may ship OpenMali's small `vk/deqp/vkshim.c` as `libvulkan.so.1`,
not the full Khronos Vulkan loader. It exposes `vkGetInstanceProcAddr` but
does not directly export `vkCreateInstance`; its exported
`vkGetDeviceProcAddr` is a stub. This probe obtains global and instance
commands through `vkGetInstanceProcAddr`, then resolves the device dispatch
entry point through the created instance before looking up device commands.

To verify the same loader shape on a Linux host with a reference ICD:

```sh
shim=$(mktemp -d)
cc -O2 -Wall -Wextra -Werror -fPIC -shared vk/deqp/vkshim.c -ldl \
  -o "$shim/libvulkan.so.1"
icd=/absolute/path/to/one/reference-icd.so
env -u VK_DRIVER_FILES -u VK_ICD_FILENAMES -u LD_PRELOAD \
  LD_LIBRARY_PATH="$shim" MALI_ICD="$icd" timeout -k 5s 20s "$out/t_vk_sparse_ubo"
```

Record hashes of the shim, ICD, probe and SPIR-V, and keep the exit status
and all six rows. This shim selects the ICD with `MALI_ICD`, unlike the
manifest-based full loader. A missing ICD must fail initialization, not
silently choose a second driver. The full loader and CTS shim each returned
the same six readbacks on desktop RADV and lavapipe. This is reference
evidence, not a phone pass. For an admitted phone run, use only the exact
reviewed scratch ICD path with the existing shim; do not install or replace
any runtime library.

## What counts as a pass

All six readbacks must pass. Initial guard values, the separate-write control,
and deliberately incomplete first-only and two-only controls prove that the
probe distinguishes preserved data from a complete update. The two test paths
then perform one write across bindings 0, 3 and 5, first with
`vkUpdateDescriptorSets`, then with one `vkUpdateDescriptorSetWithTemplate`
entry with nonzero offset and padded stride. The shader reads all three UBOs
and writes the values plus a completion sentinel to binding 7.

| Case | Expected words (hex) |
| --- | --- |
| Initial guards | `11111111 22222222 33333333 dead45a7` |
| Separate writes | `99663311 a51c72ef 1b83d059 dead45a7` |
| Ordinary update across holes | `99663311 a51c72ef 1b83d059 dead45a7` |
| Template update across holes | `99663311 a51c72ef 1b83d059 dead45a7` |
| First-only control | `99663311 22222222 33333333 dead45a7` |
| Two-only control | `99663311 a51c72ef 33333333 dead45a7` |

Exit 0 means six matches; exit 1 indicates an output mismatch; exit 2 is a
setup or Vulkan execution error. An external timeout is not a test result. A
failure that matches the first-only control on both spanning paths, with the
four controls passing, identifies the specific missing-binding traversal
behavior; other failures need separate diagnosis.

RADV and lavapipe are reference implementations for validating the test itself.
Neither a reference pass nor a successful ARM64 compile is evidence for an
OpenMali candidate on a phone. This case does not measure FPS or validate Steam
rendering.
