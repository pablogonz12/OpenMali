#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build a standalone diagnostic from the pinned draft sources.
set -euo pipefail
if [[ $# != 2 ]]; then
    echo "usage: $0 <Vulkan-include-dir> <new-output-path>" >&2
    exit 2
fi
include=$(realpath "$1")
output=$(realpath "$(dirname "$2")")/$(basename "$2")
[[ -f "$include/vulkan/vulkan.h" && ! -e "$output" && ! -L "$output" ]] || {
    echo "missing Vulkan headers or output already exists" >&2; exit 2;
}
root=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
draw=300ee38314ae6b226abc57dd448c043b8a259dce
embed=1473409217dcee72e6eabcc61c3980480e9e06fa
tmp=$(mktemp -d "$(dirname "$output")/.material-probe.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
git -C "$root" show "$draw:vk/tests/t_vk_draw.c" > "$tmp/draw.c"
git -C "$root" show "$embed:tools/embed-probe-spv.py" > "$tmp/embed.py"
for shader in rot.vert material_ubo.frag; do
    git -C "$root" show "$draw:vk/shader/$shader.spv" > "$tmp/$shader.spv"
    spirv-val "$tmp/$shader.spv"
done
python3 "$tmp/embed.py" "$tmp/rot.vert.spv" "$tmp/material_ubo.frag.spv" > "$tmp/embed.c"
"${CC:-cc}" -std=gnu11 -O2 -ffile-prefix-map="$tmp"=. -Wall -Wextra -I"$include" "$tmp/draw.c" "$tmp/embed.c" \
    -Wl,--wrap=fopen -ldl -lm -pthread -o "$tmp/probe"
ln -T -- "$tmp/probe" "$output"
sha256sum "$output"
