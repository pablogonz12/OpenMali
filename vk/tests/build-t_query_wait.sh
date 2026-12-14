#!/bin/bash
# SPDX-License-Identifier: MIT
# Compile the production query wait wrapper and core with scripted host completion. No Mesa build or GPU needed.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd); V=$D/vk; OUT=$V/out/native; mkdir -p "$OUT"
python3 - "$V/src/mali_query.c" "$OUT/query_wait_source.h" <<'PY'
import json
import sys
from pathlib import Path

src, out = map(Path, sys.argv[1:])
text = src.read_text()
start = text.index("struct qwait ")
end = text.index("\nVKAPI_ATTR void VKAPI_CALL\nmali_CmdResetQueryPool", start)
out.write_text(f"#line {text[:start].count(chr(10)) + 1} {json.dumps(str(src))}\n" + text[start:end])
PY
# Function sections let this host test link the complete core without its unused GPU meta planners.
# shellcheck disable=SC2086
"${CC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-unused-function ${CFLAGS:-} \
   -ffunction-sections -fdata-sections -I"$V/src" -I"$OUT" \
   "$V/tests/t_query_wait.c" "$V/src/mali_query_core.c" \
   -Wl,--gc-sections ${LDFLAGS:-} -o "$OUT/t_query_wait"
timeout -k 5 120 "$OUT/t_query_wait"
