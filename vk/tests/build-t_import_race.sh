#!/bin/bash
# Host frontend+kbase race test; fake kernel, ThreadSanitizer.
set -euo pipefail
V=$(cd "$(dirname "$0")/.." && pwd); D=$V/..; KB=$D/libkbase
B=${MESA_BUILD:-$D/third_party/build-vk}; [ -z "${MESA_BUILD:-}" ] && [ -f "$D/third_party/build-vk-x86-x11/build.ninja" ] && B=$D/third_party/build-vk-x86-x11
OUT=${OUT:-$V/out/native}; mkdir -p "$OUT"
cd "$B"
CMDS=$(ninja -t commands src/panfrost/vulkan/libvulkan_panfrost.so)
CCLINE=$(grep -m1 -- 'panvk_instance\.c$' <<<"$CMDS")
CC=$(sed -E 's# -MD -MQ [^ ]+ -MF [^ ]+##; s# -o [^ ]+ -c [^ ]+$##; s# -I[^ ]*src/panfrost/vulkan[^ ]*##g; s#^([^ ]*/)?(sccache|ccache) +##' <<<"$CCLINE")
FLAGS="-fsanitize=thread -O1 -g -ffunction-sections -fdata-sections -Wno-unused-parameter -I$V/out/native/gen -I$V/src -I$KB/include -I$KB/src"
eval "$CC $FLAGS -c $V/tests/t_import_race.c -o $OUT/t_import_race.o"
eval "$CC $FLAGS -c $V/src/mali_buffer.c -o $OUT/t_import_race_buffer.o"
eval "$CC $FLAGS -c $V/src/mali_image.c -o $OUT/t_import_race_image.o"
cc -std=gnu11 -D_GNU_SOURCE -fsanitize=thread -O1 -g -I"$KB/include" -I"$KB/src" \
   -Dopen=__wrap_open -Dclose=__wrap_close -Dioctl=__wrap_ioctl -Dmmap=__wrap_mmap -Dmunmap=__wrap_munmap \
   -c "$KB/src/backend_fake.c" -o "$OUT/t_import_race_fake.o"
cc -std=gnu11 -D_GNU_SOURCE -fsanitize=thread -O1 -g -ffunction-sections -fdata-sections -I"$V/src" -I"$KB/include" -I"$KB/src" \
   -Wl,--gc-sections,--wrap=open,--wrap=close,--wrap=ioctl,--wrap=mmap,--wrap=munmap \
   -o "$OUT/t_import_race" "$OUT/t_import_race.o" "$OUT/t_import_race_buffer.o" "$OUT/t_import_race_image.o" "$V/src/mali_backend_kbase.c" "$V/src/mali_crc_fault.c" \
   "$KB/src/ctx.c" "$KB/src/bo.c" "$KB/src/queue.c" "$KB/src/sync.c" "$KB/src/wait_worker.c" "$KB/src/heap.c" "$KB/src/draw.c" "$KB/src/draw_v13.c" "$KB/src/fb.c" "$OUT/t_import_race_fake.o" -lpthread -lm
KB_FAKE_ARCH=11 timeout 120 "$OUT/t_import_race"
