#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Usage: build-t_txf_pair.sh OUTPUT. Set CC to a cross compiler for the target.
set -euo pipefail
out=${1:?expected output executable path}
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
for mode in combined image; do
   opts=()
   if [[ $mode == image ]]; then opts+=(-DIMAGE_FIRST=1); fi
   glslangValidator -V "${opts[@]}" --vn "txf_$mode" -o "$tmp/txf_$mode.h" "$here/t_txf_pair.comp"
done
headers=()
if [[ -n ${VULKAN_HEADERS:-} ]]; then headers+=("-I$VULKAN_HEADERS"); fi
"${CC:-cc}" "${headers[@]}" -std=c11 -O2 -Wall -Wextra -Werror -I"$tmp" "$here/t_txf_pair.c" -ldl -o "$out"
