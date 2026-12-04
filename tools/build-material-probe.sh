#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build a standalone diagnostic from the pinned draft sources.
set -euo pipefail
draw=300ee38314ae6b226abc57dd448c043b8a259dce
fragment=material_ubo.frag
if [[ "${1:-}" == --sparse ]]; then
    draw=3a02f78a407109c8b3f931f7d50b44de2ec0ebb7
    fragment=material_sparse.frag
    shift
fi
if [[ $# != 2 || "$1" == -* ]]; then
    echo "usage: $0 [--sparse] <Vulkan-include-dir> <new-output-path>" >&2
    exit 2
fi
include=$(realpath "$1")
output=$(realpath "$(dirname "$2")")/$(basename "$2")
[[ -f "$include/vulkan/vulkan.h" && ! -e "$output" && ! -L "$output" ]] || {
    echo "missing Vulkan headers or output already exists" >&2; exit 2;
}
root=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
embed=1473409217dcee72e6eabcc61c3980480e9e06fa
tmp=$(mktemp -d "$(dirname "$output")/.material-probe.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
git -C "$root" show "$draw:vk/tests/t_vk_draw.c" > "$tmp/draw.c"
git -C "$root" show "$embed:tools/embed-probe-spv.py" > "$tmp/embed.py"
for shader in rot.vert "$fragment"; do
    git -C "$root" show "$draw:vk/shader/$shader.spv" > "$tmp/$shader.spv"
    spirv-val "$tmp/$shader.spv"
done
python3 "$tmp/embed.py" "$tmp/rot.vert.spv" "$tmp/$fragment.spv" > "$tmp/embed.c"
"${CC:-cc}" -std=gnu11 -O2 -ffile-prefix-map="$tmp"=. -Wall -Wextra -I"$include" "$tmp/draw.c" "$tmp/embed.c" \
    -Wl,--wrap=fopen -ldl -lm -pthread -o "$tmp/probe"
ln -T -- "$tmp/probe" "$output"
sha256sum "$output"
