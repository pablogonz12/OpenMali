#!/bin/bash
# SPDX-License-Identifier: MIT
# Private registry invariants and real backend behavior with the fake kernel.
set -e
V=$(cd "$(dirname "$0")/.." && pwd)
KB=$V/../libkbase
OUT=${OUT:-$V/out/native}
mkdir -p "$OUT"
${CC:-cc} -std=gnu11 -D_GNU_SOURCE -O1 ${CFLAGS:-} \
   -I"$V/src" -I"$KB/include" -I"$KB/src" \
   -o "$OUT/t_bo_registry" "$V/tests/t_bo_registry.c" "$V/src/mali_crc_fault.c" \
   "$KB/src/ctx.c" "$KB/src/bo.c" "$KB/src/queue.c" "$KB/src/sync.c" \
   "$KB/src/wait_worker.c" "$KB/src/heap.c" "$KB/src/draw.c" \
   "$KB/src/draw_v13.c" "$KB/src/fb.c" "$KB/src/backend_fake.c" \
   -Wl,--wrap=kb_ioctl_fd -lpthread ${LDFLAGS:-}
if [ "${1:-}" = --registry-only ]; then
   timeout 120 "$OUT/t_bo_registry" --registry-only
else
   for arch in 11 13; do
      KB_FAKE_ARCH=$arch timeout 120 "$OUT/t_bo_registry"
   done
fi
