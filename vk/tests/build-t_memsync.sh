#!/bin/bash
# Host test for the MEM_SYNC policy of the kbase backend (libkbase fake kernel, no Mesa needed).
set -e
V=$(cd "$(dirname "$0")/.." && pwd); KB=$V/../libkbase; OUT=${OUT:-$V/out/native}; mkdir -p "$OUT"
cc -std=gnu11 -D_GNU_SOURCE -O1 -w -I"$V/src" -I"$KB/include" -I"$KB/src" -o "$OUT/t_memsync" "$V/tests/t_memsync.c" "$V/src/mali_backend_kbase.c" "$V/src/mali_crc_fault.c" \
   "$KB/src/ctx.c" "$KB/src/bo.c" "$KB/src/queue.c" "$KB/src/sync.c" "$KB/src/wait_worker.c" "$KB/src/heap.c" "$KB/src/draw.c" "$KB/src/draw_v13.c" "$KB/src/fb.c" "$KB/src/backend_fake.c" -lpthread -Wl,--wrap=kb_fence_wait_observe,--wrap=clock_gettime,--wrap=pthread_mutex_lock,--wrap=pthread_mutex_trylock
KB_FAKE_ARCH=11 timeout 120 "$OUT/t_memsync"
env -u MALI_PROF KB_FAKE_ARCH=11 timeout 30 "$OUT/t_memsync" --profile-wait-lock
KB_FAKE_ARCH=11 MALI_PROF=1 timeout 30 "$OUT/t_memsync" --profile-wait-lock
KB_FAKE_ARCH=13 timeout 30 "$OUT/t_memsync" --contended-error
