#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail
if [[ $# != 1 ]]; then echo "Usage: $0 OUTPUT_DIRECTORY" >&2; exit 2; fi
src=$(cd "$(dirname "$0")" && pwd)
mkdir -p -- "$1"
out=$(cd "$1" && pwd)
cd "$out"
flags=()
[[ -z "${VULKAN_HEADERS:-}" ]] || flags=(-I "$VULKAN_HEADERS")
for shader in vert frag comp; do
  glslangValidator --target-env vulkan1.1 -V "$src/probe.$shader" -o "$shader.spv"
  spirv-val --target-env vulkan1.1 "$shader.spv"
done
python3 - <<'PY'
import struct
from pathlib import Path
with Path('probe_spv.h').open('w',encoding='ascii') as f:
    for s in ('vert','frag','comp'):
        words=struct.iter_unpack('<I',Path(f'{s}.spv').read_bytes())
        f.write(f'static const uint32_t probe_{s}[]={{'+','.join(f'0x{x:08x}' for (x,) in words)+'};\n')
PY
# Read from stdin so the generated header is always the new output's copy.
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "${flags[@]}" -I "$out" -x c - -ldl -o bindpoint-gpu < "$src/bindpoint_gpu.c"
