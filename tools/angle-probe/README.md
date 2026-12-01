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

## Exercise both backends in one process

With the same library paths, display environment and pinned ICD, use
`--dual-backend` in place of `--backend vulkan --init-only`. The mode fixes
the backend order and uses the same timeout as the corresponding invocation
above. Run the single-context OpenGL control in the same environment to
check whether that EGL configuration supports it.

Dual mode renders once on OpenGL, leaves that context current, then
initializes a distinct Vulkan display and creates its context. It switches
between the original OpenGL and Vulkan contexts on one thread for six
total clear/readbacks (OpenGL, Vulkan, OpenGL, Vulkan, OpenGL, Vulkan).
Each pass checks a different RGBA value and the current ANGLE renderer.
Both contexts and pbuffers stay alive until cleanup.

Both `--context` and `--dual-backend` accept `--es 2|3|3.1` and default to
GLES 2. A config or context creation error is reported if the implementation
cannot provide the requested attributes.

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
- `result=context_ok` means a GLES 1×1 pbuffer cleared and read back magenta
  RGBA `255,0,255,255`, and the ANGLE renderer string identified the
  requested backend. The probe rejects recognizable software renderers
  including SwiftShader, llvmpipe and lavapipe. String classification cannot
  prove hardware provenance or the identity of the underlying ICD.
- `result=dual_backend_ok` means all six passes succeeded with the expected
  colors and renderer backend. The probe checks distinct EGL displays and
  contexts. Identifying the underlying VkDevice handles requires separate
  instrumentation. The probe exercises pbuffer rendering, which provides
  no evidence about Steam window presentation.
- In dual mode, `active_backend` and the zero-based `iteration` precede each
  pass. On failure, read `failed`, `failed_backend` and `failed_iteration`
  for the first failure. If OpenGL is unsupported, the failed EGL operation
  and its error are reported for pass 0. Cleanup errors have separate
  `cleanup_failed` records. For a timeout, use the last pass and `stage`;
  a final `result` may be absent.
- Exit codes are 0 for the requested stage completing, 1 for failure, 2
  for a passing single-context readback with an unrecognized backend, and
  64 for usage. Dual mode treats an unrecognized backend as a failure.

## X11 window-surface diagnostic

`angle-window-probe` is intentionally separate from the original pbuffer probe.
It creates a 64x64 X11 window, requests the exact RGBA8, GLES3,
`EGL_WINDOW_BIT | EGL_PBUFFER_BIT` config Chromium 126 asks for, and prints
the EGL config's native visual, surface mask, and the X server root visual.
It records the X11 compositor owner and enumerates every matching EGL
config to count how many advertise the native visual Chromium chooses.
A zero match reproduces Chromium's config-selection failure even if direct
`eglCreateWindowSurface` can render with a different config.
By default it creates a root-visual window, with `--argb-window` it creates
a depth-32 ARGB window to separately exercise that native-window variant.
`--chromium-display-attrs` also passes Chromium 126's
`EGL_X11_VISUAL_ID_ANGLE` and X11-native-platform attributes to
`eglGetPlatformDisplayEXT`; use both flags to reproduce the actual
Chromium selection policy rather than the platform-default variant.
It then attempts `eglCreateWindowSurface`, draws solid green, verifies the
pixel readback and calls `eglSwapBuffers`. EGL KHR_debug messages are bounded
to the first 12 events. The window and contexts are destroyed on all paths.
A failure is returned with the first failing stage, not silently downgraded.

On the host: `make all test`. A cross build uses the AArch64 glibc sysroot:

```sh
BRIDGE_SYSROOT="$HOME/Projects/mali-gaming/panvk-build/sysroot" \
  make cross CROSS_CC="$HOME/Projects/mali-gaming/droidtest/tools/cc-aarch64-glibc"
file out/angle-window-probe-aarch64
```

In a **guarded** DroidDeck `smoke` session using the unchanged Steam ANGLE
libraries, invoke the guest tool with:

```text
--egl /root/.local/share/Steam/steamrtarm64/libEGL.so
--gles /root/.local/share/Steam/steamrtarm64/libGLESv2.so
--backend vulkan --es 3
```

Repeat with `--backend opengl` as a control. This tool does not diagnose
Steam's complete compositor or verify physical FPS; it only identifies EGL
window creation, native-visual compatibility, and minimal rendering failures.
The guest must already have an X11 `DISPLAY` and working Xauthority, so
`failed=XOpenDisplay` is an environment failure, not a Vulkan result.

## Hardware evidence (2026-12-01)

Guarded DroidDeck 0.7.11 tests used the stock Steam ANGLE 126 EGL/GLES
libraries and the test-only combined OpenMali glibc-WSI driver
`lane/angle-vulkan-combo-1201@8df52432` (ARM64 SHA256
`73100adffd88f89e18ae131d49dd3ba00abed661d4b647af5eaa746d2eef31fb`).

On **CMF (Mali-G615)** and **X4 (Mali-G610)**, the active X11
compositing manager owned `_NET_WM_CM_S0` and Chromium's
`ChooseVisualForWindow(true)` selected the depth-32 ARGB visual `0x64`
(decimal 100). The X server's root visual was `0x34` (decimal 52).
All **10 GLES3 RGBA8 window/pbuffer EGL configs** in ANGLE Vulkan reported
`EGL_NATIVE_VISUAL_ID=0x34`, so the count matching Chromium's `0x64`
was **zero**. On CMF the same mismatch remained when the probe provided
Chromium 126's exact `EGL_X11_VISUAL_ID_ANGLE` and
`EGL_PLATFORM_ANGLE_NATIVE_PLATFORM_TYPE_ANGLE=X11` attributes.

A separate call to `eglCreateWindowSurface` on a real depth-32 ARGB
window, using a valid root-visual EGLConfig, **succeeded** on both GPUs.
A GLES3 context read back green `(0,255,0,255)` and
`eglSwapBuffers` returned EGL_SUCCESS. Thus the test does not
demonstrate a driver XCB WSI rendering fault. The evidence instead
isolates the EGLConfig selection failure to the ANGLE/Chromium visual
compatibility path, which precedes successful on-screen rendering.

Exact source points in Chromium/ANGLE branch 126 / 6478:

- Chromium `ui/gl/gl_surface_egl_x11.cc::GetNativeVisualID()` requests
  `ChooseVisualForWindow(true)`.
- Chromium `ui/base/x/x11_gl_egl_utility.cc::GetPlatformExtraDisplayAttribs()`
  passes that visual as `EGL_X11_VISUAL_ID_ANGLE`.
- ANGLE `src/libANGLE/renderer/vulkan/linux/xcb/DisplayVkXcb.cpp`
  `checkConfigSupport()` currently assigns `screen->root_visual` to
  the EGL config, regardless of the active ARGB visual.

The needed upstream fix must validate and select compatible EGLConfig
native visuals for actual X11 windows, including transparent ARGB
windows under a compositor, without regressing opaque/root windows.
Chromium's selected native visual should have a matching Vulkan EGL
config and a working window-surface/readback/swap test.

The **X8** reproduction was not run on this round: the guard refused
because the owner was using Reddit with the screen awake. Its temporary
offline preference was restored, and no Steam session was started.

These are correctness diagnostics. Steam's full Chromium compositor
still runs in software fallback; they do not establish 120 FPS.
