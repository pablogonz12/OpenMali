#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Decode existing vk/check.sh fake-v13 framebuffer traces. No new workloads.
set -euo pipefail
export LC_ALL=C
V=$(cd -- "$(dirname -- "$0")/.." && pwd)
MESA=${MESA_SRC:-"$V/../third_party/mesa"}
BUILD=${MESA_BUILD:-"$V/../third_party/build-vk"}
GEN="$BUILD/src/panfrost/genxml"
test -s "$GEN/v13_pack.h"
if [[ $# -lt 1 || $# -gt 2 ]]; then
   echo 'usage: build-t_preload_genxml.sh PRELOAD_TRACE_DIR [color|stencil|msaa-layered]' >&2
   exit 2
fi
case "${2:-color}" in
   color) oracle=t_preload_genxml_oracle.c; replay=test_preload_genxml.py ;;
   stencil) oracle=t_stencil_load_genxml_oracle.c; replay=test_stencil_load_genxml.py ;;
   msaa-layered) oracle=t_msaa_layered_genxml_oracle.c; replay=test_msaa_layered_genxml.py ;;
   *) echo 'expected color, stencil or msaa-layered' >&2; exit 2 ;;
esac
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc -std=gnu11 -O1 -DHAVE_ENDIAN_H -DHAVE_PTHREAD \
   -DHAVE_FUNC_ATTRIBUTE_PURE -DHAVE_FUNC_ATTRIBUTE_CONST \
   -I"$GEN" -I"$MESA/src" -I"$MESA/src/panfrost" -I"$MESA/include" -I"$BUILD/src" \
   -o "$work/oracle-v13" "$V/tests/$oracle" -lm -pthread
GOLDEN_ARCH=13 python3 -I -B "$V/tests/$replay" "$1" "$work/oracle-v13"
