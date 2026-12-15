#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Exercise the reference readback on software Vulkan only. The standalone
# executable can also be built separately for a target ICD.
set -euo pipefail
cd "$(dirname "$0")"
lvp=(/usr/share/vulkan/icd.d/lvp_icd*.json)
test "${#lvp[@]}" = 1
test -s "${lvp[0]}"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
glslangValidator -V --vn raw_spv -o "$work/t_bc_raw_spv.h" t_bc_raw.comp
cc -std=c11 -O2 -Wall -Wextra -Werror -I"$work" t_bc_raw.c -lvulkan -o "$work/t_bc_raw"
env -i PATH=/usr/bin:/bin HOME="$work" XDG_RUNTIME_DIR="$work" \
   VK_DRIVER_FILES="${lvp[0]}" VK_ICD_FILENAMES="${lvp[0]}" VK_LOADER_LAYERS_DISABLE='~all~' \
   timeout --kill-after=5s 45s "$work/t_bc_raw" llvmpipe
