#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Decode the existing vk/check.sh fake-v13 view-format trace, without a new workload.
set -euo pipefail
export LC_ALL=C
V=$(cd -- "$(dirname -- "$0")/.." && pwd)
MESA=${MESA_SRC:-"$V/../third_party/mesa"}
BUILD=${MESA_BUILD:-"$V/../third_party/build-vk"}
GEN="$BUILD/src/panfrost/genxml"
TRACE="$V/out/native/golden/vfmt-v13.jsonl"
test -s "$GEN/v13_pack.h"
test -s "$TRACE"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc -std=gnu11 -O1 -DHAVE_ENDIAN_H -DHAVE_PTHREAD \
   -DHAVE_FUNC_ATTRIBUTE_PURE -DHAVE_FUNC_ATTRIBUTE_CONST \
   -I"$GEN" -I"$MESA/src" -I"$MESA/src/panfrost" -I"$MESA/include" -I"$BUILD/src" \
   -o "$work/oracle-v13" "$V/tests/t_vfmt_genxml_oracle.c" -lm -pthread
GOLDEN_ARCH=13 python3 -I -B "$V/tests/test_vfmt_genxml.py" \
   "$V/tests/golden.py" "$TRACE" "$work/oracle-v13"
