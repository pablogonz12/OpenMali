# Steam ANGLE initialization probe

On OpenMali, forcing Vulkan in stock Steam stalls before READY and logs
`Disabled/RuntimeDetect`. Default ANGLE OpenGL through Zink works. Run this
standalone EGL probe to locate the first failing call or the last call entered
before a timeout. It uses the two existing Steam ANGLE libraries supplied by
path. It requests the ANGLE Vulkan platform and hardware device explicitly.
The matched control makes the same requests with the ANGLE OpenGL backend.
A result from this probe describes its own EGL path and cannot establish why
Steam stalled.

## Build and test

From the worktree root:

```sh
make -C tools/angle-probe
make -C tools/angle-probe test
make -C tools/angle-probe cross
```

The native build needs a Linux glibc C toolchain and local Khronos EGL, ANGLE
extension, GLES2 and KHR headers. Tests also need Python 3. The probe includes
the ANGLE constants from the installed `EGL/eglext_angle.h`; the fake test
asserts the wire values independently. The linker command only asks for
`-ldl` in addition to the compiler's defaults.

The cross target defaults to `aarch64-linux-gnu-gcc`. Set `CROSS_CC` to an
existing ARM64 glibc compiler or wrapper as needed. A wrapper using
`BRIDGE_SYSROOT` can use an explicitly supplied absolute ARM64 sysroot path. The cross target
symlinks only the three local API header directories under `out/`. Override
`EGL_HEADERS` to use another local parent directory containing `EGL`,
`GLES2` and `KHR`. Both binaries and fake libraries stay under ignored
`out/`.

## Run in a working GL session

Use the installed Steam library paths **inside the guest**. The probe and the
two libraries must share an ELF architecture and process ABI. A native arm64
process cannot directly load x86-64 ANGLE DSOs. Use the existing compatible
guest execution path and a matching probe binary if the installed pair is
x86-64. The probe uses absolute resolved paths and requires EGL and GLES
exports from the respective supplied objects. Normal DSO dependencies still
resolve through the guest loader.

Run init-only first, then repeat with `--context`. Repeat both with
`--backend opengl` in the same display and ICD environment. For a direct
invocation, keep the existing session display environment and point both ICD
variables at the pinned OpenMali manifest. Use an external 120-second limit
with a SIGKILL grace period:

```sh
VK_DRIVER_FILES="$PINNED_OPENMALI_ICD" VK_ICD_FILENAMES="$PINNED_OPENMALI_ICD" \
  timeout --kill-after=5s 115s ./angle-probe \
  --egl "$STEAM_EGL" --gles "$STEAM_GLES" --backend vulkan --init-only
```

For the parent to run through the existing smoke route, keep Steam on its
working default GL path so the session reaches the guest hook. The hook
requires `--dev-so`, checks the driver before launching the diagnostic, and
sets `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` to the pinned manifest for
the staged driver. Use the pinned driver build and its expected commit:

```sh
smoke "$PHONE" --no-launch --dev-so "$PINNED_OPENMALI_SO" \
  --expect-commit "$PINNED_OPENMALI_COMMIT" \
  --guest-bin "$PROBE_BINARY" \
  --guest-args "--egl '$STEAM_EGL' --gles '$STEAM_GLES' --backend vulkan --init-only"
```

The existing hook runs with a 60-second guest timeout. Read `guest-bin.txt`
in the smoke output directory for probe records and `GUEST_BIN_EXIT`. The
smoke verdict describes the Steam session. For follow-up runs change
`--init-only` to `--context` or `vulkan` to `opengl`.

## Read the result

- Standard output uses newline-delimited `key=value` records. Repeated keys
  are intentional. Each text value is limited to 512 source bytes and
  escapes nonprintable bytes, percent signs and equals signs as `%HH`.
  Up to 32 EGL debug messages are recorded when `EGL_KHR_debug` is exposed.
  ANGLE and its dependencies can produce their own output.
- `stage` is flushed as the call begins. `egl_error.<call>` gives the
  immediate hexadecimal `eglGetError` result for each EGL operation.
  `0x3000` means `EGL_SUCCESS`; a separate `failed` field identifies
  unsuccessful calls, including a successful config query with zero matches.
- `result=initialized` means EGL initialized the requested display.
  Init-only has no GL renderer string and records the backend as unverified.
- `result=context_ok` means a GLES2 1×1 pbuffer cleared and read back magenta
  RGBA `255,0,255,255`, and the ANGLE renderer string identified the
  requested backend. The probe rejects recognizable software renderers
  including SwiftShader, llvmpipe and lavapipe. String classification cannot
  prove hardware provenance or the identity of the underlying ICD.
- Exit codes are 0 for the requested stage completing, 1 for failure, 2
  for a passing readback with an unrecognized backend, and 64 for usage.
  A timeout can leave the log without a final `result`.
