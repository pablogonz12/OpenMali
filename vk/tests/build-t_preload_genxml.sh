#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Decode existing vk/check.sh fake-v13 color LOAD traces. No new workloads.
set -euo pipefail
export LC_ALL=C
V=$(cd -- "$(dirname -- "$0")/.." && pwd)
MESA=${MESA_SRC:-"$V/../third_party/mesa"}
BUILD=${MESA_BUILD:-"$V/../third_party/build-vk"}
GEN="$BUILD/src/panfrost/genxml"
test -s "$GEN/v13_pack.h"
if [[ $# != 1 ]]; then
   echo 'usage: build-t_preload_genxml.sh PRELOAD_TRACE_DIR' >&2
   exit 2
fi
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cc -std=gnu11 -O1 -DHAVE_ENDIAN_H -DHAVE_PTHREAD \
   -DHAVE_FUNC_ATTRIBUTE_PURE -DHAVE_FUNC_ATTRIBUTE_CONST \
   -I"$GEN" -I"$MESA/src" -I"$MESA/src/panfrost" -I"$MESA/include" -I"$BUILD/src" \
   -o "$work/oracle-v13" "$V/tests/t_preload_genxml_oracle.c" -lm -pthread
GOLDEN_ARCH=13 python3 -I -B "$V/tests/test_preload_genxml.py" "$1" "$work/oracle-v13"
