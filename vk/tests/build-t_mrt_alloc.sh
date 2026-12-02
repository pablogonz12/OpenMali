#!/bin/bash
# SPDX-License-Identifier: MIT
# Standalone host descriptor test, no device access.
set -euo pipefail
V=$(cd "$(dirname "$0")/.." && pwd)
KB=$V/../libkbase
MESA=${MESA_SRC:-$V/../third_party/mesa}
OUT=${OUT:-$V/out/native}
mkdir -p "$OUT"
cc -std=gnu11 -D_GNU_SOURCE -O1 -Wall -Wextra -Werror -I"$MESA/include" -I"$V/src" -I"$KB/include" \
   -o "$OUT/t_mrt_alloc" "$V/tests/t_mrt_alloc.c" "$V/src/mali_render.c" "$KB/src/fb.c" "$KB/src/draw.c" -lm
timeout 120 "$OUT/t_mrt_alloc"
