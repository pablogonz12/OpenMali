#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Simulated v13 partial color LOAD/STORE descriptor capture. No pixel test.
set -euo pipefail
export LC_ALL=C
V=$(cd -- "$(dirname -- "$0")/.." && pwd)
MESA=${MESA_SRC:-"$V/../third_party/mesa"}
BUILD=${MESA_BUILD:-"$V/../third_party/build-vk"}
GEN="$BUILD/src/panfrost/genxml"
test -s "$GEN/v13_pack.h"
test -x "$V/out/native/t_vk_feat"
test -s "$V/out/native/libvulkan_mali.so"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc -std=gnu11 -O1 -DHAVE_ENDIAN_H -DHAVE_PTHREAD \
   -DHAVE_FUNC_ATTRIBUTE_PURE -DHAVE_FUNC_ATTRIBUTE_CONST \
   -I"$GEN" -I"$MESA/src" -I"$MESA/src/panfrost" -I"$MESA/include" -I"$BUILD/src" \
   -o "$work/oracle-v13" "$V/tests/t_partial_load375_genxml.c" -lm -pthread
for mode in each last; do
   if ! timeout 45 env -u MALI_BBOX32 -u MALI_CRC -u MALI_PRELOAD_INTERSECT \
            MALI_BACKEND=fake MALI_FAKE_GPU=v13 MALI_FAKE_DUMP="$work/$mode.jsonl" \
            "$V/out/native/t_vk_feat" --direct "$V/out/native/libvulkan_mali.so" \
            --spv-dir "$V/shader" --only "partial_load_trace_$mode" >"$work/$mode.stdout" 2>"$work/$mode.stderr"; then
      cat "$work/$mode.stdout" "$work/$mode.stderr" >&2
      exit 1
   fi
   test -s "$work/$mode.jsonl"
   copies=1
   if [[ "$mode" == each ]]; then copies=16; fi
   grep -Fxq "{\"test\":\"partial_load_trace\",\"load_passes\":16,\"copies_recorded\":$copies,\"skipped\":\"pixels: fake backend\",\"ok\":true}" "$work/$mode.stdout"
   grep -Fxq '{"pass":true}' "$work/$mode.stdout"
   grep -Fxq 'libkbase: kb_fb_pack packs Valhall v11 descriptors, GPU is arch 13: layout UNVERIFIED, expect faults' "$work/$mode.stderr"
done
GOLDEN_ARCH=13 python3 -I -B "$V/tests/partial_load375.py" "$work/each.jsonl" "$work/last.jsonl" "$work/oracle-v13"
