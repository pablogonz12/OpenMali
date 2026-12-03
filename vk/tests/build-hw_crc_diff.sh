#!/bin/bash
# SPDX-License-Identifier: MIT
# Standalone loader client; no ICD or shader files are linked into it.
set -euo pipefail
V=$(cd "$(dirname "$0")/.." && pwd)
CC_A64=${CC_A64:-$HOME/Projects/mali-gaming/droidtest/tools/cc-aarch64-glibc}
mkdir -p "$V/out"
flags=(-std=gnu11 -O2 -Wall -Wextra -Werror -I"$V/../third_party/mesa/include")
case "${1:-all}" in
   native) cc "${flags[@]}" -o "$V/out/crc_diff-native" "$V/tests/hw_crc_diff.c" -ldl ;;
   aarch64) "$CC_A64" "${flags[@]}" -o "$V/out/crc_diff-aarch64" "$V/tests/hw_crc_diff.c" -ldl ;;
   all) "$0" native; "$0" aarch64 ;;
   *) echo "usage: $0 [native|aarch64|all]" >&2; exit 2 ;;
esac
