#!/bin/bash
# SPDX-License-Identifier: MIT
# Host smoke test of Mesa's zink on our ICD (fake backend, no hardware): EGL device platform (the one without a DRM render fd, so
# zink's EXT_physical_device_drm check does not apply), GLES2 context, one triangle, glReadPixels. Pixels are only real on hardware; here
# the gate is "context created on our device, shaders compile, draw and readback return GL_NO_ERROR".
# Skips (exit 0, prints "skipped") when EGL/GLES headers or Mesa's zink are not on the host. Usage: zink-host.sh <icd.so dir> <gpu v10|v11|v13>
# ZINK_BC=1 requires all 16 BC variants and records a full upload, a partial update and a textured draw for each.
set -u
OUT=$1; GPU=${2:-v10}
T=$(dirname "$0"); W=$(mktemp -d) || exit 1; trap 'rm -rf "$W"' EXIT
# The optional BC run must actually exercise every format when requested.
case ${ZINK_BC:-0} in
   0)
      [ -f /usr/include/EGL/egl.h ] && [ -f /usr/include/GLES2/gl2.h ] || { echo "skipped: no EGL/GLES2 headers"; exit 0; }
      ls /usr/lib/libgallium-*.so >/dev/null 2>&1 || { echo "skipped: no Mesa gallium"; exit 0; }
      ;;
   1) ;;
   *) echo "FAIL: ZINK_BC must be 0 or 1"; exit 1 ;;
esac
gcc "$T/zink_tri.c" -o "$W/tri" -lEGL -lGLESv2 || { echo "FAIL: cannot build zink_tri"; exit 1; }
# Let EGL enumerate its software device. Preserve the client status even if
# a crash or timeout follows otherwise successful-looking GL output.
rc=0
[ -s "$OUT/mali_icd.json" ] || { echo "FAIL: missing OpenMali ICD"; exit 1; }
MESA_LOADER_DRIVER_OVERRIDE=zink MALI_BACKEND=fake MALI_FAKE_GPU="$GPU" \
   VK_DRIVER_FILES="$OUT/mali_icd.json" VK_ICD_FILENAMES="$OUT/mali_icd.json" VK_LOADER_LAYERS_DISABLE='~all~' \
   timeout -k 5 120 stdbuf -o0 "$W/tri" >"$W/log" 2>&1 || rc=$?
grep -v alvr "$W/log"
[ "$rc" -eq 0 ] || { echo "FAIL: zink_tri exited $rc"; exit 1; }
grep -q "^GL_RENDERER zink Vulkan.*mali-own.*fake backend" "$W/log" || { echo "FAIL: expected the OpenMali fake backend"; exit 1; }
if [ "${ZINK_BC:-0}" = 1 ]; then
   grep -qx "BC uploads and draws passed: 16" "$W/log" || { echo "FAIL: incomplete BC run"; exit 1; }
else
   grep -q "^glGetError 0x0 " "$W/log" || { echo "FAIL: missing successful draw"; exit 1; }
fi
