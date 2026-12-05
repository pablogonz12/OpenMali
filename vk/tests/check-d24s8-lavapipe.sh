#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# For the existing ubuntu-24.04 amd64 job after its package install.
# Software oracle self-check only; no OpenMali ICD, no phone, no Mali result.
set -euo pipefail
export LC_ALL=C
repo=$(git rev-parse --show-toplevel)
verifier="$repo/vk/tests/read-d24s8-pixel-lavapipe.py"
test "$(dpkg --print-architecture)" = amd64
lvp=/usr/lib/x86_64-linux-gnu/libvulkan_lvp.so
test -s "$lvp"
dpkg-query -L mesa-vulkan-drivers | grep -Fx "$lvp"
dpkg-query -W -f='${Package} ${Version}\n' mesa-vulkan-drivers libvulkan-dev
# This legacy direct harness needs BOTH symbols as ELF exports, not just
# interface v7 access through vk_icdGetInstanceProcAddr. Fail if that changes.
readelf -W --dyn-syms "$lvp" | awk '
  $7 != "UND" && $8 ~ /^vk_icdGetInstanceProcAddr(@.*)?$/ { gipa=1 }
  $7 != "UND" && $8 ~ /^vk_icdNegotiateLoaderICDInterfaceVersion(@.*)?$/ { neg=1 }
  END {
    if (!gipa || !neg)
      print "packaged lavapipe lacks a required direct-ICD export" > "/dev/stderr"
    exit !(gipa && neg)
  }'
work=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/openmali-d24s8-lvp.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
cc -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -Wno-unused-parameter \
   "$repo/vk/tests/t_vk_draw.c" -ldl -lm -pthread -o "$work/t_vk_draw"
sha256sum "$lvp" "$work/t_vk_draw" "$repo/vk/shader/preload.vert.spv" "$repo/vk/shader/solid.frag.spv"
# Check the actual producer status as well as the JSONL. VK_DRIVER_FILES is
# not a selector for the direct harness; the absolute .so path above is.
timeout --kill-after=5s 45s env -u MALI_BACKEND -u MALI_SKIP_CASES -u LD_PRELOAD \
   -u DISPLAY -u WAYLAND_DISPLAY "$work/t_vk_draw" --direct "$lvp" \
   --spv-dir "$repo/vk/shader" --only msaa_load_d24s8_pixels | tee "$work/oracle.jsonl"
python3 -B "$verifier" "$work/oracle.jsonl"
