#!/bin/bash
# SPDX-License-Identifier: MIT
# Pipeline specialization map adapter. Only Vulkan headers and a C compiler are needed.
set -euo pipefail
V=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-$V/out/native}
mkdir -p "$OUT"
headers=()
if [[ -n ${VULKAN_HEADERS:-} ]]; then
   headers=(-I"$VULKAN_HEADERS")
fi
flags=(-std=c11 -O2 -Wall -Wextra -Werror)
if [[ ${MALI_SAN:-0} == 1 ]]; then
   flags+=(-g -fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CC:-cc}" "${flags[@]}" "${headers[@]}" -I"$V/src" "$V/tests/t_pipeline_spec.c" -o "$OUT/t_pipeline_spec"
timeout 120 "$OUT/t_pipeline_spec"
