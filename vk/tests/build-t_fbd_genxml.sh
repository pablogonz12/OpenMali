#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Decode the real FBD packer's exact D24S8+RGBA8 CLEAR/LOAD subset using the
# already-pinned Mesa generated headers. No Mesa drivers or GPU are loaded.
set -euo pipefail
export LC_ALL=C
V=$(cd -- "$(dirname -- "$0")/.." && pwd)
KB="$V/../libkbase"
MESA=${MESA_SRC:-"$V/../third_party/mesa"}
BUILD=${MESA_BUILD:-"$V/../third_party/build-vk"}
GEN="$BUILD/src/panfrost/genxml"
test -s "$GEN/v11_pack.h"
test -s "$GEN/v13_pack.h"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc -std=gnu11 -D_GNU_SOURCE -O1 -Wall -Wextra -Werror \
   -I"$MESA/include" -I"$V/src" -I"$KB/include" \
   -o "$work/emitter" "$V/tests/t_fbd_genxml_emit.c" "$V/src/mali_render.c" \
   "$V/src/mali_crc_fault.c" "$KB/src/fb.c" "$KB/src/draw.c" -lm -pthread
for v in 11 13; do
   flag=0
   if [[ "$v" == 13 ]]; then flag=1; fi
   cc -std=gnu11 -O1 -DORACLE_V13="$flag" -DHAVE_ENDIAN_H -DHAVE_PTHREAD \
      -DHAVE_FUNC_ATTRIBUTE_PURE -DHAVE_FUNC_ATTRIBUTE_CONST \
      -I"$GEN" -I"$MESA/src" -I"$MESA/src/panfrost" -I"$MESA/include" -I"$BUILD/src" \
      -o "$work/oracle-v$v" "$V/tests/t_fbd_genxml_oracle.c" -lm -pthread
done
for arch in 11 13; do
   for mode in clear load; do
      desc="$work/$arch-$mode"
      env -u MALI_BBOX32 -u MALI_CRC -u MALI_PRELOAD_INTERSECT \
         "$work/emitter" "$arch" "$mode" >"$desc.bin" 2>"$desc.emit.err"
      test "$(wc -c <"$desc.bin")" -eq 256
      if [[ "$arch" == 13 ]]; then
         # Require the current compatibility warning. Passing this subset is not
         # grounds to drop a warning about the broader v13 layout.
         grep -Fxq 'libkbase: kb_fb_pack packs Valhall v11 descriptors, GPU is arch 13: layout UNVERIFIED, expect faults' "$desc.emit.err"
         test "$(wc -l <"$desc.emit.err")" -eq 1
      else
         test ! -s "$desc.emit.err"
      fi
      for decoder in "$arch" 13; do
         if ! "$work/oracle-v$decoder" "$arch" "$mode" <"$desc.bin" 2>"$desc.decode.err"; then
            cat "$desc.decode.err" >&2
            exit 1
         fi
         if [[ -s "$desc.decode.err" ]]; then
            cat "$desc.decode.err" >&2
            exit 1
         fi
         # v11 is checked with both decoders; v13 only needs its own.
         if [[ "$arch" == 13 ]]; then break; fi
      done
   done
done
for bad in bad-hsr bad-depth; do
   rc=0
   "$work/oracle-v13" 13 load "$bad" <"$work/13-load.bin" 2>"$work/$bad.err" || rc=$?
   test "$rc" -eq 1
done
grep -Fq 'hsr_prepass_enable' "$work/bad-hsr.err"
grep -Fq 'zs.write_format' "$work/bad-depth.err"
echo 'Negative controls: HSR and depth-format corruptions correctly rejected.'
