# ANGLE Vulkan XCB: respect Chromium's X11 visual hint

**Status:** source-level compatibility fix prepared against ANGLE's `chromium/6478` branch, **not built or hardware-validated in ANGLE**. This is an external dependency patch, not a change to Mali GPU command streams or a replacement for a correctly built ANGLE library.

## Reproduction and cause

On CMF/G615 and X4/G610, Steam's Chromium 126 selects ARGB visual `0x64` (100), while ANGLE Vulkan XCB reports `EGL_NATIVE_VISUAL_ID=0x34` (52) for all ten GLES3 RGBA8 window configs. Thus Chromium finds zero native-visual matches. On both phones, direct EGL window creation, pixel readback and swap with a valid root-visual config **already succeed** even when the X11 window uses ARGB32. Exact evidence and reproducer: [OpenMali PR #452](https://github.com/pablogonz12/OpenMali/pull/452) and [issue #450](https://github.com/pablogonz12/OpenMali/issues/450).

Chromium passes `EGL_X11_VISUAL_ID_ANGLE` on the ANGLE display, but ANGLE `DisplayVkXcb::checkConfigSupport()` ignores it and always sets the EGL config's native visual to the screen's root visual. Its OpenGL/GLX backend does honor the requested visual. Relevant pinned sources:

- <https://chromium.googlesource.com/angle/angle/+/refs/heads/chromium/6478/src/libANGLE/renderer/vulkan/linux/xcb/DisplayVkXcb.cpp>
- <https://chromium.googlesource.com/angle/angle/+/refs/heads/chromium/6478/src/libANGLE/renderer/gl/glx/DisplayGLX.cpp>
- <https://chromium.googlesource.com/chromium/src/+/refs/tags/126.0.6478.183/ui/base/x/x11_gl_egl_utility.cc>

## Proposed fix

The patch `angle-chromium-6478-xcb-visual.patch` captures the requested X11 visual during display initialization, looks it up across the XCB server's setup screens, and uses it as the EGL config's native visual and type. Without a hint it preserves first-screen root-visual behavior; if the requested ID is not present, it removes EGL window-surface support rather than claiming an invalid window config. It does not advertise new Vulkan features or alter rendering/synchronization. On a Vulkan XCB display with an explicit hint, window creation checks the actual native window visual before Vulkan surface allocation: a valid window with a different visual returns `EGL_BAD_MATCH`, and an unavailable window returns `EGL_BAD_NATIVE_WINDOW`. No visual query is added for displays without a hint. This does not change the GLX backend's child-window fallback.

The external patch also adds the ANGLE test `EGLX11VisualVkWindowTest.MatchAndMismatch` (Vulkan/X11 only). It checks the advertised config, rejects a real different-visual window, and creates a surface for the matching window. This test needs a separately built patched ANGLE and X11 with at least two usable visuals; the OpenMali structure and XCB lookup tests do not execute it. The separate question of rejecting an unknown visual at display initialization instead of suppressing window configs remains open.

The patch is **not a proof of the complete fix**: a patched ANGLE library must be compiled from its pinned source and tested against Chromium's exact display attributes on a hardware device, then the complete Steam UI must be verified GPU-composited with sustained cadence. Native visual compatibility is a prerequisite, not proof that those other conditions hold.

## Validation and usage

From the OpenMali worktree:

```sh
python3 tools/angle-compat/verify_patch.py
python3 tools/angle-compat/verify_patch.py --angle-root /path/to/angle-at-chromium-6478
```

The first command checks patch scope and invariants. The second also runs `git apply --check` against the ANGLE sources without changing them. The verifier rejects source snapshots nested in an unrelated Git worktree, where Git can otherwise skip the patch hunks. Run `make -C tools/angle-compat test` for offline applicability and two-screen XCB contract regressions. When a suitable ANGLE source tree is available, apply the patch there with:

```sh
cd /path/to/angle-at-chromium-6478
git apply --check /path/to/OpenMali/tools/angle-compat/angle-chromium-6478-xcb-visual.patch
git apply /path/to/OpenMali/tools/angle-compat/angle-chromium-6478-xcb-visual.patch
```

**Do not** overwrite Steam's `libEGL.so` or `libGLESv2.so`, edit Steam's configuration files, or replace the stock DroidDeck application. A separately staged, hash-verified experimental ANGLE build needs its own approved, reversible test path.

## Acceptance criteria

- ANGLE Vulkan provides at least one GLES3 window config with `EGL_NATIVE_VISUAL_ID=0x64` when Chromium supplies that visual hint on the affected X server.
- The root visual remains the default without the hint. Invalid visual IDs cannot be advertised for window surfaces.
- GL ES3 window readback/swap and multi-VkDevice tests pass on CMF, X4, and X8 with OpenMali.
- Chromium's `chrome://gpu` confirms `ANGLE_VULKAN` plus **hardware GPU compositing**, not `disabled_software`.
- Correctly rendered, sustained **120 fps** is independently measured for three runs per device over representative Steam navigation. None of these final criteria is established yet by this patch.
