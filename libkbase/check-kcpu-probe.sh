#!/bin/bash
# SPDX-License-Identifier: MIT
# The fake implements only already-signalled waits, not asynchronous ordering.
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p out
cc -std=gnu11 -O2 -Wall -Wextra -Werror -Iinclude -Isrc -ffunction-sections -fdata-sections \
  -o out/t_event_oom tests/t_event_oom.c src/queue.c src/ctx.c -Wl,--gc-sections
timeout -k 5 120 out/t_event_oom
cc -std=gnu11 -O2 -Wall -Wextra -Werror -Iinclude -o out/kb-kcpu-probe-fake \
  tools/kb-kcpu-probe.c src/ctx.c src/bo.c src/queue.c src/sync.c src/fb.c src/heap.c src/draw.c src/backend_fake.c
KB_FAKE_KCPU_READY_ONLY=1 timeout -k 5 120 out/kb-kcpu-probe-fake
cc -std=gnu11 -O2 -Wall -Wextra -Werror -Iinclude -o out/t_kcpu_ready \
  tests/t_kcpu_ready.c src/ctx.c src/bo.c src/queue.c src/sync.c src/fb.c src/heap.c src/draw.c src/backend_fake.c
KB_FAKE_KCPU_READY_ONLY=1 timeout -k 5 120 out/t_kcpu_ready
async_flags=()
if [ "${KCPU_TSAN:-0}" = 1 ]; then async_flags=(-fsanitize=thread -g -O1); fi
cc -std=gnu11 -O2 -Wall -Wextra -Werror -Iinclude -pthread "${async_flags[@]}" \
  -o out/t_wait_worker tests/t_wait_worker.c src/wait_worker.c
timeout -k 5 120 out/t_wait_worker
cc -std=gnu11 -O2 -Wall -Wextra -Werror -Iinclude -pthread "${async_flags[@]}" \
  -Dopen=__wrap_open -Dclose=__wrap_close -Dioctl=__wrap_ioctl -Dmmap=__wrap_mmap -Dmunmap=__wrap_munmap \
  -c src/backend_fake.c -o out/t_kcpu_async_fake.o
cc -std=gnu11 -O2 -Wall -Wextra -Werror -Iinclude -pthread "${async_flags[@]}" -o out/t_kcpu_async \
  tests/t_kcpu_async.c src/ctx.c src/bo.c src/queue.c src/sync.c src/wait_worker.c src/fb.c src/heap.c src/draw.c out/t_kcpu_async_fake.o \
  -Wl,--wrap=open,--wrap=close,--wrap=ioctl,--wrap=mmap,--wrap=munmap
KB_FAKE_KCPU_ASYNC=1 timeout -k 5 120 out/t_kcpu_async
