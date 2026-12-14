#!/bin/bash
# SPDX-License-Identifier: MIT
# Real backend plus fake kernel; no Mesa build or Mali hardware needed.
set -e
V=$(cd "$(dirname "$0")/.." && pwd)
KB=$V/../libkbase
OUT=${OUT:-$V/out/native}
mkdir -p "$OUT"
${CC:-cc} -std=gnu11 -D_GNU_SOURCE -O1 ${CFLAGS:-} \
   -I"$V/src" -I"$KB/include" -I"$KB/src" \
   -o "$OUT/t_bo_registration" "$V/tests/t_bo_registration.c" \
   "$V/src/mali_backend_kbase.c" "$V/src/mali_crc_fault.c" \
   "$KB/src/ctx.c" "$KB/src/bo.c" "$KB/src/queue.c" "$KB/src/sync.c" \
   "$KB/src/wait_worker.c" "$KB/src/heap.c" "$KB/src/draw.c" \
   "$KB/src/draw_v13.c" "$KB/src/fb.c" "$KB/src/backend_fake.c" \
   -Wl,--wrap=realloc -lpthread ${LDFLAGS:-}
# The fake kernel models uAPI 1.21/1.30 only. An arch=10 environment still
# reports the v11 GPU/uAPI, so it cannot establish X4/v10 coverage.
for arch in 11 13; do
   KB_FAKE_ARCH=$arch timeout 120 "$OUT/t_bo_registration"
done
