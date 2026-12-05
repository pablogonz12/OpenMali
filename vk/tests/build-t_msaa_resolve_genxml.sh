#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Same-build fake control plus the existing vk/check.sh fake-v13 captures.
set -euo pipefail
export LC_ALL=C
V=$(cd -- "$(dirname -- "$0")/.." && pwd)
OUT="$V/out/native"
MESA=${MESA_SRC:-"$V/../third_party/mesa"}
BUILD=${MESA_BUILD:-"$V/../third_party/build-vk"}
GEN="$BUILD/src/panfrost/genxml"
test -s "$GEN/v13_pack.h"
test -x "$OUT/t_vk_meta"
test -s "$OUT/libvulkan_mali.so"
for toggle in 0 1; do
   test -s "$OUT/preload_stream/v13-msaa_load_resolve-$toggle.jsonl"
done
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc -std=gnu11 -O1 -DHAVE_ENDIAN_H -DHAVE_PTHREAD \
   -DHAVE_FUNC_ATTRIBUTE_PURE -DHAVE_FUNC_ATTRIBUTE_CONST \
   -I"$GEN" -I"$MESA/src" -I"$MESA/src/panfrost" -I"$MESA/include" -I"$BUILD/src" \
   -o "$work/oracle-v13" "$V/tests/t_msaa_resolve_genxml_oracle.c" -lm -pthread

if ! timeout -k 5 35 env -u MALI_PRELOAD_INTERSECT \
   MALI_BACKEND=fake MALI_FAKE_GPU=v13 MALI_EXPERIMENTAL_MSAA=1 MALI_SHADER_CACHE= MALI_META_PREWARM=0 \
   MALI_FAKE_DUMP="$work/control.jsonl" "$OUT/t_vk_meta" --direct "$OUT/libvulkan_mali.so" \
   --only resolve --loop 1 >"$work/control.stdout" 2>"$work/control.stderr"; then
   cat "$work/control.stdout" "$work/control.stderr" >&2
   exit 1
fi
test -s "$work/control.jsonl"
GOLDEN_ARCH=13 python3 -I -B "$V/tests/test_msaa_resolve_genxml.py" \
   "$V/tests/golden.py" "$OUT/preload_stream" "$work/control.jsonl" \
   "$work/control.stdout" "$work/oracle-v13"
