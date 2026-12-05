#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate the narrow ANGLE Vulkan/XCB visual-hint patch.

No external code is downloaded. With --angle-root, also verify the diff
applies to an exact ANGLE source tree without modifying that tree.
"""
import argparse
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PATCH = ROOT / "angle-chromium-6478-xcb-visual.patch"
ALLOWED_FILES = {
    "src/libANGLE/renderer/vulkan/linux/xcb/DisplayVkXcb.h",
    "src/libANGLE/renderer/vulkan/linux/xcb/DisplayVkXcb.cpp",
    "src/libANGLE/renderer/vulkan/linux/xcb/WindowSurfaceVkXcb.cpp",
    "src/libANGLE/renderer/vulkan/linux/xcb/WindowSurfaceVkXcb.h",
    "src/tests/egl_tests/EGLX11VisualTest.cpp",
}


def verify_structure(content: str):
    paths = set()
    lines = content.splitlines()
    for line in lines:
        if line.startswith("diff --git "):
            old, new = line.split()[2:]
            assert old.startswith("a/") and new == f"b/{old[2:]}", line
            paths.add(old[2:])
    assert paths == ALLOWED_FILES, paths
    assert content.count("diff --git ") == len(ALLOWED_FILES)
    assert "mHasRequestedVisual(false)" in content
    assert "mRequestedVisualID(-1)" in content
    assert "display->getAttributeMap()" in content
    assert "mHasRequestedVisual = attribMap.contains(EGL_X11_VISUAL_ID_ANGLE);" in content
    assert "mRequestedVisualID = static_cast<EGLint>(attribMap.get(EGL_X11_VISUAL_ID_ANGLE, -1));" in content
    assert "GetXcbVisualType(screen, visual)" in content
    assert "while (mHasRequestedVisual && visualType == EGL_NONE)" in content
    assert "GetXcbVisualType(screenIterator.data, visual)" in content
    assert "mHasRequestedVisual && mRequestedVisualID <= 0" in content
    assert "const xcb_visualid_t visual = mHasRequestedVisual" in content
    assert "+        config->surfaceType &= ~EGL_WINDOW_BIT;" in content
    assert "+    config->nativeVisualID   = visual;" in content
    # Preserve old root visual policy when no hint is specified.
    assert "+                                      : screen->root_visual;" in content
    assert "xcb_get_window_attributes_reply(mXcbConnection, cookie, nullptr)" in content
    assert "return egl::EglBadMatch()" in content and "return egl::EglBadNativeWindow()" in content
    assert "TEST_P(EGLX11VisualVkWindowTest, MatchAndMismatch)" in content
    # Never use global shader state, GPU features or unbounded scan here.
    assert "vkQueue" not in content and "vkCmd" not in content
    return sorted(paths)


def verify_git_apply(angle_root: Path):
    if not angle_root.is_dir():
        raise SystemExit(f"No ANGLE checkout at {angle_root}")
    for rel in ALLOWED_FILES:
        if not (angle_root / rel).is_file():
            raise SystemExit(f"Missing upstream file: {angle_root / rel}")
    # Ignore inherited Git repository overrides. A nested source snapshot
    # inside an unrelated worktree can otherwise silently skip every hunk.
    env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
    root = subprocess.run(
        ["git", "rev-parse", "--show-toplevel"], cwd=angle_root, env=env,
        capture_output=True, text=True, timeout=20
    )
    if root.returncode == 0 and Path(root.stdout.strip()).resolve() != angle_root.resolve():
        raise SystemExit(f"Refusing enclosing Git repository: {root.stdout.strip()}")
    r = subprocess.run(
        ["git", "apply", "--check", str(PATCH)],
        cwd=angle_root, env=env, capture_output=True, text=True, timeout=20
    )
    if r.returncode:
        raise SystemExit(f"Patch does not apply to {angle_root}:\n{r.stderr}")
    print("PINNED_SOURCE_APPLY_OK")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--angle-root", type=Path, default=None,
                        help="Optional ANGLE 6478 source checkout; checked only, not modified")
    args = parser.parse_args()
    content = PATCH.read_text()
    print("PATCH_FILES", ", ".join(verify_structure(content)))
    if args.angle_root:
        verify_git_apply(args.angle_root.resolve())
    print("PATCH_VALIDATION_OK")


if __name__ == "__main__":
    main()
