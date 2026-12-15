#!/bin/bash
# SPDX-License-Identifier: MIT
# M7: builds and runs t_desc (layouts, descriptor bytes vs libkbase, compile with layout). Usage: build-t_desc.sh [-v]
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd); V=$D/vk
B=${MESA_BUILD:-$D/third_party/build-vk}; OUT=$V/out/native; mkdir -p "$OUT"
export PATH=$D/third_party/venv/bin:$PATH
cd "$B"
# Flags: the compile/link lines of a panfrost compiler consumer in the Mesa tree (same trick as compiler-spike/build.sh).
CMDS=$(ninja -t commands src/panfrost/vulkan/libvulkan_panfrost.so)
CC=$(grep -m1 -- 'panvk_instance\.c$' <<<"$CMDS" | sed -E 's# -MD -MQ [^ ]+ -MF [^ ]+##; s# -o [^ ]+ -c [^ ]+$##; s# -I[^ ]*src/panfrost/vulkan[^ ]*##g')
# Mesa creates these cache-maintenance archives only on x86. Its native ARM
# libraries do not need them; all remaining libraries are checked below.
CPU_CACHE_LIBS=
for f in src/util/libmesa_util_clflush.a src/util/libmesa_util_clflushopt.a; do
  if [ -f "$f" ]; then CPU_CACHE_LIBS="$CPU_CACHE_LIBS $f"; fi
done
LIBS="src/panfrost/compiler/libpanfrost_compiler.a src/panfrost/compiler/midgard/libpanfrost_midgard.a
 src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a src/compiler/nir/libnir.a src/compiler/libcompiler.a
 src/util/libmesa_util.a $CPU_CACHE_LIBS src/util/libmesa_util_simd.a
 src/util/blake3/libblake3.a src/c11/impl/libmesa_util_c11.a src/panfrost/compiler/bifrost/libpanfrost_bifrost.a
 src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a
 src/panfrost/model/libpanfrost_model_lib.a src/compiler/spirv/libvtn.a src/panfrost/lib/libpanfrost_lib.a
 src/panfrost/lib/libpan-format-v10.a src/panfrost/lib/libpan-format-v11.a src/panfrost/lib/libpan-format-v13.a src/panfrost/lib/libpan-arch-v10.a src/panfrost/lib/libpan-arch-v11.a
 src/panfrost/lib/libpan-arch-v13.a src/panfrost/lib/kmod/libpankmod_lib.a src/panfrost/genxml/libpanfrost_decode.a
 src/panfrost/genxml/libpandecode-arch-v10.a src/panfrost/genxml/libpandecode-arch-v11.a src/panfrost/genxml/libpandecode-arch-v13.a
 src/vulkan/runtime/libvulkan_runtime.a src/vulkan/runtime/libvulkan_instance.a src/vulkan/util/libvulkan_util.a src/vulkan/runtime/libvulkan_lite_runtime.a"
SYS="-lSPIRV-Tools-opt -lSPIRV-Tools -lz -lzstd -ldrm -lm -pthread"
for f in $LIBS; do [ -f $f ] || { echo "missing $B/$f"; exit 1; }; done
W="-Wno-unused-parameter -Wno-unused-function -I$V/src"
compile_pids=()
for f in mali_compile mali_descriptor mali_descriptor_lower mali_pipeline_layout mali_sampler; do
  eval "$CC $W -c $V/src/$f.c -o $OUT/$f.o" &
  compile_pids+=("$!")
done
eval "$CC $W -c $V/tests/t_desc.c -o $OUT/t_desc.o" &
compile_pids+=("$!")
eval "$CC -w -I$D/libkbase/include -c $D/libkbase/src/draw.c -o $OUT/kb_draw.o" &
compile_pids+=("$!")
# A plain wait returns success even when a compiler failed. Do not link stale
# objects left by an earlier unit test or a previous invocation of this helper.
compile_failed=0
for compile_pid in "${compile_pids[@]}"; do
  wait "$compile_pid" || compile_failed=1
done
[ "$compile_failed" = 0 ] || exit 1
# shellcheck disable=SC2086
c++ -o "$OUT/t_desc" "$OUT/t_desc.o" "$OUT/mali_compile.o" "$OUT/mali_descriptor.o" "$OUT/mali_descriptor_lower.o" "$OUT/mali_pipeline_layout.o" "$OUT/mali_sampler.o" "$OUT/kb_draw.o" -Wl,--start-group $LIBS -Wl,--end-group $SYS
cd "$D/.."
timeout -k 5 120 "$OUT/t_desc" "$V/shader" "$@"
