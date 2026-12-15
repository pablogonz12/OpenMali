#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
timeout 120 cc -O2 -Wall -Werror -ffunction-sections -fdata-sections -Ivk/src -Ilibkbase/include \
  -I"${MESA_SRC:-third_party/mesa}/include" vk/tests/t_draw_recycle.c vk/src/mali_cs_emit.c \
  -Wl,--gc-sections,--wrap=realloc,--wrap=free -pthread -lm -o "$out/test"
timeout 120 "$out/test"
