#!/bin/bash
# SPDX-License-Identifier: MIT
# M8: builds and runs t_cmd (command buffers -> frame -> CS, v11 and v13) entirely offline (no adb, no phone):
#   1. t_cmd{11,13}: the ICD (static) + libkbase on its FAKE backend + the M8 sources record the t_uniform scenes through the Vulkan
#      entrypoints; libkbase's backend_fake.c dumps the CS ring + BOs at every kick ($KB_FAKE_DUMP).
#   2. libkbase t_uniform / t_uniform_v13 (the hand-built reference, proven on the phones) are built and dumped the same way.
#   3. tests/cmp_cmd.py diffs both dumps field by field (VAs allowlisted) and runs decode_stream.py's static rules on ours.
# Usage: build-t_cmd.sh [-v | --clear-words-only]. Full comparison keeps its own 5 s budget.
set -euo pipefail
clear_words_only=0
for arg in "$@"; do
   if [ "$arg" = --clear-words-only ]; then
      [ "$#" -eq 1 ] || { echo '--clear-words-only must be used alone' >&2; exit 2; }
      clear_words_only=1
   fi
done
D=$(cd "$(dirname "$0")/../.." && pwd); V=$D/vk; KB=$D/libkbase
MESA=${MESA_SRC:-$D/third_party/mesa}
B=${MESA_BUILD:-$D/third_party/build-vk}; OUT=$V/out/native/tcmd
if [ "$clear_words_only" -eq 1 ]; then OUT=$V/out/native/tcmd-clear-words; fi
GEN=$OUT/gen; mkdir -p "$OUT" "$GEN"
export PATH=$D/third_party/venv/bin:$PATH
PY=$D/third_party/venv/bin/python
# Regenerate whenever the generator arguments (stamp), the generator or the registry change; a bare "-f" test kept a table
# generated before mali_v10 existed and broke t_cmd with "mali_v10_device_entrypoints undeclared".
GENARGS="--proto --weak --prefix mali --device-prefix mali_v10 --device-prefix mali_v11 --device-prefix mali_v13 --beta false"
if [ ! -f "$GEN/mali_entrypoints.c" ] || [ "$(cat "$GEN/.args" 2>/dev/null)" != "$GENARGS" ] \
   || [ "$MESA/src/vulkan/util/vk_entrypoints_gen.py" -nt "$GEN/mali_entrypoints.c" ] || [ "$MESA/src/vulkan/registry/vk.xml" -nt "$GEN/mali_entrypoints.c" ]; then
   "$PY" "$MESA/src/vulkan/util/vk_entrypoints_gen.py" --xml "$MESA/src/vulkan/registry/vk.xml" \
      --out-h "$GEN/mali_entrypoints.h" --out-c "$GEN/mali_entrypoints.c" $GENARGS
   echo "$GENARGS" > "$GEN/.args"
fi
cd "$B"
CMDS=$(ninja -t commands src/panfrost/vulkan/libvulkan_panfrost.so)
CCLINE=$(grep -m1 -- 'panvk_instance\.c$' <<<"$CMDS")
LDLINE=$(tail -1 <<<"$CMDS")
CC=$(sed -E 's# -MD -MQ [^ ]+ -MF [^ ]+##; s# -o [^ ]+ -c [^ ]+$##; s# -I[^ ]*src/panfrost/vulkan[^ ]*##g' <<<"$CCLINE")
LDSYS=$(tr ' ' '\n' <<<"$LDLINE" | grep -E '^(/.*\.so(\.[0-9.]+)?|/usr/.*\.a|-l[A-Za-z0-9_+.-]+|-pthread)$' | tr '\n' ' ')
CXX=$(cut -d' ' -f1 <<<"$LDLINE")

ICD="mali_instance mali_physical_device mali_device mali_memory mali_dmabuf mali_sync mali_queue mali_fprof mali_backend_fake mali_backend_kbase
 mali_format mali_image mali_buffer mali_sampler mali_descriptor mali_descriptor_lower mali_pipeline_layout mali_compile mali_gs mali_resources mali_soft"
M8="mali_cs_emit mali_blend mali_render mali_crc_fault mali_cmd mali_pipeline mali_wsi mali_meta mali_bc mali_meta_vk mali_query mali_query_core mali_event mali_event_vk mali_maint5"
W="-DMALI_CRC_TEST_HOOK -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 -O2 -Werror -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable -I$GEN -I$V/src -I$KB/include"
# Objects are rebuilt when a source/header is newer (the compile line is long; a full rebuild takes ~20 s on 4 cores).
newer() { [ ! -f "$1" ] || [ -n "$(find "$2" "$V"/src/*.h -newer "$1" -print -quit)" ]; }
pids=()
for f in $ICD $M8; do
   if newer "$OUT/$f.o" "$V/src/$f.c"; then eval "$CC $W -o $OUT/$f.o -c $V/src/$f.c" & pids+=($!); fi
done
for f in ctx bo queue sync wait_worker heap fb draw draw_v13 backend_fake; do
   if newer "$OUT/kb_$f.o" "$KB/src/$f.c"; then eval "$CC -D_GNU_SOURCE -I$KB/include -I$KB/src -w -o $OUT/kb_$f.o -c $KB/src/$f.c" & pids+=($!); fi
done
if newer "$OUT/mali_entrypoints.o" "$GEN/mali_entrypoints.c"; then eval "$CC -D_GNU_SOURCE $W -o $OUT/mali_entrypoints.o -c $GEN/mali_entrypoints.c" & pids+=($!); fi
eval "$CC $W -DARCH=11 -o $OUT/t_cmd11.o -c $V/tests/t_cmd.c" & pids+=($!)
if [ "$clear_words_only" -eq 0 ]; then
   eval "$CC $W -DARCH=13 -o $OUT/t_cmd13.o -c $V/tests/t_cmd.c" & pids+=($!)
   eval "$CC $W -DARCH=10 -o $OUT/t_cmd10.o -c $V/tests/t_cmd.c" & pids+=($!)
fi
for p in "${pids[@]}"; do wait "$p"; done

WHOLE="src/vulkan/runtime/libvulkan_lite_runtime.a src/vulkan/runtime/libvulkan_runtime.a
       src/vulkan/runtime/libvulkan_instance.a src/vulkan/wsi/libvulkan_wsi.a"
PANLIBS="src/panfrost/compiler/libpanfrost_compiler.a src/panfrost/compiler/midgard/libpanfrost_midgard.a
      src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a src/panfrost/compiler/bifrost/libpanfrost_bifrost.a
      src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a
      src/panfrost/model/libpanfrost_model_lib.a src/panfrost/lib/libpanfrost_lib.a
      src/panfrost/lib/libpan-format-v10.a src/panfrost/lib/libpan-format-v11.a src/panfrost/lib/libpan-format-v13.a src/panfrost/lib/libpan-arch-v10.a src/panfrost/lib/libpan-arch-v11.a
      src/panfrost/lib/libpan-arch-v13.a src/panfrost/lib/kmod/libpankmod_lib.a src/panfrost/genxml/libpanfrost_decode.a
      src/panfrost/genxml/libpandecode-arch-v10.a src/panfrost/genxml/libpandecode-arch-v11.a src/panfrost/genxml/libpandecode-arch-v13.a"
LIBS="$PANLIBS src/vulkan/util/libvulkan_util.a src/compiler/nir/libnir.a src/compiler/libcompiler.a
      src/compiler/spirv/libvtn.a src/util/libmesa_util.a src/util/libmesa_util_simd.a
      src/util/blake3/libblake3.a src/c11/impl/libmesa_util_c11.a src/util/libxmlconfig.a"
for l in src/loader/libloader_wayland_helper.a src/x11/libloader_x11.a src/loader/libloader.a; do [ -f "$l" ] && LIBS="$LIBS $l"; done   # WSI trees (wayland/x11) need the loader archives; absent in the default tree
for l in src/util/libmesa_util_clflush.a src/util/libmesa_util_clflushopt.a; do [ -f "$l" ] && LIBS="$LIBS $l"; done
OBJS=""; for f in $ICD $M8; do OBJS="$OBJS $OUT/$f.o"; done
for f in ctx bo queue sync wait_worker heap fb draw draw_v13 backend_fake; do OBJS="$OBJS $OUT/kb_$f.o"; done
for a in 10 11 13; do
   if [ "$clear_words_only" -eq 1 ] && [ "$a" -ne 11 ]; then continue; fi
   if [ -x "$OUT/t_cmd$a" ] && [ -z "$(find "$OUT" -maxdepth 1 -name '*.o' -newer "$OUT/t_cmd$a" -print -quit)" ]; then continue; fi
   # shellcheck disable=SC2086
   $CXX -o "$OUT/t_cmd$a" "$OUT/t_cmd$a.o" "$OUT/mali_entrypoints.o" $OBJS -Wl,--start-group -Wl,--whole-archive $WHOLE \
      -Wl,--no-whole-archive $LIBS -Wl,--end-group $LDSYS -lm &
   if [ "$clear_words_only" -eq 1 ]; then wait "$!"; fi
done
wait

if [ "$clear_words_only" -eq 1 ]; then
   exec timeout -k 2 10 env -i PATH=/usr/bin:/bin LC_ALL=C \
      MALI_BACKEND=fake MALI_FAKE_GPU=v11 KB_FAKE_ARCH=11 \
      VK_DRIVER_FILES=/dev/null VK_ICD_FILENAMES=/dev/null \
      "$OUT/t_cmd11" --clear-words-only
fi

# Hand-built libkbase references (same compile as libkbase/check.sh); rebuilt only when a libkbase file is newer.
KSRC="$KB/src/ctx.c $KB/src/bo.c $KB/src/queue.c $KB/src/sync.c $KB/src/wait_worker.c $KB/src/fb.c $KB/src/heap.c $KB/src/draw.c $KB/src/backend_fake.c"
stale() { [ ! -x "$1" ] || [ -n "$(find "$KB/src" "$KB/include" "$KB/tests" -type f -newer "$1" -print -quit)" ]; }
if stale "$OUT/ref_uniform11"; then cc -std=gnu11 -O1 -I"$KB/include" -o "$OUT/ref_uniform11" "$KB/tests/t_uniform.c" $KSRC -lm & fi
if stale "$OUT/ref_uniform13"; then cc -std=gnu11 -O1 -I"$KB/include" -o "$OUT/ref_uniform13" "$KB/tests/t_uniform_v13.c" $KSRC "$KB/src/draw_v13.c" -lm & fi
wait
cd "$D/.."
timeout -k 5 120 env MALI_CRC=1 MALI_CRC_FAULT_TEST=1 KB_FAKE_ARCH=11 "$OUT/t_cmd11" --extra
timeout -k 5 120 env MALI_CRC=1 MALI_PROF=1 MALI_CRC_RACE_TEST=1 KB_FAKE_ARCH=11 "$OUT/t_cmd11" --extra
for route in partial intersect mrt copy blit resolve clear; do
   timeout -k 5 120 env MALI_CRC=1 MALI_PROF=1 MALI_PRELOAD_INTERSECT=1 MALI_CRC_BUILD_ROUTE="$route" KB_FAKE_ARCH=11 "$OUT/t_cmd11" --extra
done
for route in mrt clear clear_attachments resubmit copy_image copy_buffer blit resolve resolve_attachment; do
   timeout -k 5 120 env MALI_CRC=1 MALI_PROF=1 MALI_CRC_WIRING_ROUTE="$route" KB_FAKE_ARCH=11 "$OUT/t_cmd11" --extra
done
timeout -k 5 120 env KB_FAKE_ARCH=10 "$OUT/t_cmd10" --loadstore >/dev/null
timeout -k 5 20 env MALI_ASYNC_EXT_WAIT=1 KB_FAKE_ARCH=11 "$OUT/t_cmd11" --gate-read
# The 5 s budget covers record + submit + decode + diff (everything after the build).
exec timeout -k 5 120 python3 -I "$V/tests/cmp_cmd.py" "$OUT" "$KB/tools/decode_stream.py" "$(date +%s.%N)" "$@"
