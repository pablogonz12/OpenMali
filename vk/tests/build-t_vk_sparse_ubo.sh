#!/bin/bash
# SPDX-License-Identifier: MIT
# Build the loader-based sparse descriptor oracle; does not execute it.
set -euo pipefail

if [[ $# != 1 || -z "$1" ]]; then
   echo "Usage: $0 OUTPUT_DIRECTORY" >&2
   exit 2
fi
src=$(cd "$(dirname "$0")" && pwd)
mkdir -p -- "$1"
out=$(cd "$1" && pwd)
header_flags=()
if [[ -n "${VULKAN_HEADERS:-}" ]]; then
   header_flags=(-I "$VULKAN_HEADERS")
fi
glslangValidator --target-env vulkan1.1 -V "$src/sparse_ubo.comp" -o "$out/sparse_ubo.spv"
spirv-val --target-env vulkan1.1 "$out/sparse_ubo.spv"
python3 - "$out" <<'PY'
import struct
import sys
from pathlib import Path

out = Path(sys.argv[1])
words = struct.iter_unpack("<I", (out / "sparse_ubo.spv").read_bytes())
header = "static const uint32_t shader[] = {\n"
header += "".join(f"   0x{value:08x},\n" for (value,) in words)
(out / "sparse_ubo_spv.h").write_text(header + "};\n", encoding="ascii")
PY
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "${header_flags[@]}" -I "$out" \
   "$src/t_vk_sparse_ubo.c" -ldl -o "$out/t_vk_sparse_ubo"
printf 'Built %s\n' "$out/t_vk_sparse_ubo"
