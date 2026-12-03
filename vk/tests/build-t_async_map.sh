#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail
V=$(cd "$(dirname "$0")/.." && pwd); D=$V/..; KB=$D/libkbase
OUT=${OUT:-$V/out/native}; mkdir -p "$OUT"
cc -std=gnu11 -D_GNU_SOURCE -DMALI_TEST_GATE_STATUS -O1 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
   -I"$V/src" -I"$KB/include" -I"$KB/src" -o "$OUT/t_async_map" "$V/tests/t_async_map.c" \
   "$V/src/mali_backend_kbase.c" "$V/src/mali_crc_fault.c" "$KB/src/ctx.c" "$KB/src/bo.c" "$KB/src/queue.c" "$KB/src/sync.c" "$KB/src/wait_worker.c" \
   "$KB/src/heap.c" "$KB/src/draw.c" "$KB/src/draw_v13.c" "$KB/src/fb.c" "$KB/src/backend_fake.c" -lpthread
KB_FAKE_ARCH=11 KB_FAKE_KCPU_ASYNC=1 timeout -k 5 120 "$OUT/t_async_map"
cc -std=gnu11 -O2 -Wall -Wextra -Werror -I"$V/src" -o "$OUT/t_ring_wait" "$V/tests/t_ring_wait.c"
timeout -k 5 120 "$OUT/t_ring_wait"
