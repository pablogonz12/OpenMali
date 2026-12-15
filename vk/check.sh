#!/bin/bash
# SPDX-License-Identifier: MIT
# Offline check of the ICD (no GPU, no phone). Prints one line per case and "OK" or "FAILED".
#   ./check.sh [--no-build] [-v] [--bless]
#     --bless   regenerate vk/tests/golden/*.txt (decoded command streams of t_vk_draw/t_vk_feat/t_vk_meta on both fake GPUs) from the
#               current driver; review `git diff vk/tests/golden` and commit it with the change that caused it
#     --deqp-host  also run deqp/host-run.sh (host dEQP-VK vs the ASan fake-backend ICD, ~2 min); skipped with a message if the host deqp-vk
#               build (third_party/build-vk-x86-host) is absent
#   MALI_SAN=1 ./check.sh   same cases with ASan+UBSan driver objects (out/native-san; the standalone build-t_*.sh tests are skipped)
#   MALI_TSAN=1 ./check.sh  same cases with ThreadSanitizer driver objects (out/native-tsan; standalone build-t_*.sh tests are skipped)
set -uo pipefail
V=$(cd "$(dirname "$0")" && pwd)
SAN=${MALI_SAN:-0}
TSAN=${MALI_TSAN:-0}
if [ "$SAN" = 1 ] && [ "$TSAN" = 1 ]; then echo "MALI_SAN and MALI_TSAN require separate builds"; exit 2; fi
if [ "$SAN" = 1 ]; then export MALI_TARGET=native-san; OUT=$V/out/native-san
elif [ "$TSAN" = 1 ]; then export MALI_TARGET=native-tsan; OUT=$V/out/native-tsan
elif [ "${MALI_COV:-0}" = 1 ]; then export MALI_TARGET=native-cov; OUT=$V/out/native-cov   # gcov build (tools/coverage.sh)
else OUT=$V/out/native; fi
build=1; verbose=0; bless=0; deqp_host=0
for a in "$@"; do
   case $a in --no-build) build=0 ;; -v) verbose=1 ;; --bless) bless=1 ;; --deqp-host) deqp_host=1 ;; *) echo "usage: check.sh [--no-build] [-v] [--bless] [--deqp-host]"; exit 2 ;; esac
done
if [ "$SAN" = 1 ]; then
   # The test executables are not sanitized; the sanitized driver .so needs the runtime preloaded. Leaks are reported by LSan at exit.
   export LD_PRELOAD="$(gcc -print-file-name=libasan.so)"
   export ASAN_OPTIONS=detect_leaks=${MALI_SAN_LEAKS:-0}:abort_on_error=0:halt_on_error=1
   # LD_PRELOAD also reaches gcc/sed/bash spawned by the cases; their own leaks are not ours.
   export LSAN_OPTIONS=suppressions=$V/tests/lsan.supp:print_suppressions=0
   export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
elif [ "$TSAN" = 1 ]; then
   export LD_PRELOAD="$(gcc -print-file-name=libtsan.so)"
   export TSAN_OPTIONS=${TSAN_OPTIONS:-suppressions=$V/tests/tsan.supp:halt_on_error=1}
fi
# The compile cache (mali_compile.c, ~/.cache by default) must not decide a golden: a stale entry from an older compiler made main's own goldens
# fail on a clean cache (vk_draw FS FAU 0x40 vs the fresh 0x09000000). Every check run starts from an empty private cache.
# MALI_OPT_GCM=1 bypasses the cache (mali_compile.c use_cache), which the cold/warm and damaged-entry checks below need active: do not inherit it.
unset MALI_OPT_GCM
export MALI_SHADER_CACHE=$OUT/shader-cache; rm -rf "$MALI_SHADER_CACHE"; mkdir -p "$MALI_SHADER_CACHE"
if [ $build = 1 ]; then env -u LD_PRELOAD "$V/build.sh" >/dev/null || { echo "FAILED: build"; exit 1; }; fi

fail=0
export MALI_DIRTY_CHECK=1   # trap: build_draw_descs aborts when the record-time dirty mask reuses state the old compares would not
# Only our ICD, no implicit layers, so the result does not depend on the laptop's drivers.
# Number of DXVK-required core/1.1-1.3/robustness2 features still false (of 49); lower it only with a passing test for the new feature.
# measured with t_dxvk_caps. sampleRateShading is advertised at 1 sample (t_vk_feat samplerate); MALI_EXPERIMENTAL_MSAA only adds 4x draws.
# 2026-11-22 robustness2: the list grew 47 -> 49 because robustness2.robustBufferAccess2/nullDescriptor are DXVK 3.1.1
# requirements (DXVK-GAP.md:11) that t_dxvk_caps never counted; robustBufferAccess2 is advertised now (vk_feat robust2,
# X4 6/6), so the honest count is 3/49 where main's 47-row list read 3.
DXVK_MISSING=3
DXVK_MISSING_MSAA=$DXVK_MISSING
LOADER_ENV="VK_DRIVER_FILES=$OUT/mali_icd.json VK_ICD_FILENAMES=$OUT/mali_icd.json VK_LOADER_LAYERS_DISABLE=~all~"

run() { # name, expected exit status, command...
   local name=$1 want=$2 out rc first; shift 2
   out=$(timeout -k 5 120 env "$@" 2>&1); rc=$?
   first=${out%%$'\n'*}
   if [ "$rc" -eq "$want" ] && [[ $first == skipped:* ]]; then echo "skip  $name ($first)"
   elif [ "$rc" -eq "$want" ]; then echo "ok    $name"
   elif [ $rc -eq 124 ] || [ $rc -eq 137 ]; then echo "FAIL  $name TIMEOUT (120 s, exit $rc)"; fail=1
   else echo "FAIL  $name (exit $rc, want $want)"; fail=1; fi
   if [ $verbose = 1 ] || [ $rc -ne "$want" ]; then echo "$out" | sed 's/^/        /'; fi
}

run "loader v11"         0 $LOADER_ENV MALI_BACKEND=fake MALI_FAKE_GPU=v11 "$OUT/t_icd" --expect-name "Mali-G615"
run "loader v13"         0 $LOADER_ENV MALI_BACKEND=fake MALI_FAKE_GPU=v13 "$OUT/t_icd" --expect-name "Mali-G925"
run "direct v11"         0 MALI_BACKEND=fake MALI_FAKE_GPU=v11 "$OUT/t_icd" --direct "$OUT/libvulkan_mali.so" --expect-name "Mali-G615"
run "direct v13"         0 MALI_BACKEND=fake MALI_FAKE_GPU=v13 "$OUT/t_icd" --direct "$OUT/libvulkan_mali.so" --expect-name "Mali-G925"
run "refuse unknown compute case" 2 MALI_BACKEND=fake MALI_FAKE_GPU=v11 "$OUT/t_vk_compute" --direct "$OUT/libvulkan_mali.so" --only buf
run "direct no backend"  0 -u MALI_BACKEND "$OUT/t_icd" --direct "$OUT/libvulkan_mali.so" --expect-none
run "direct bad fake gpu" 0 MALI_BACKEND=fake MALI_FAKE_GPU=v99 "$OUT/t_icd" --direct "$OUT/libvulkan_mali.so" --expect-none
for g in v11 v13; do run "vk_info $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_info" --direct "$OUT/libvulkan_mali.so"; done
# RUNG2 state sweep (samplers / blend / depth-stencil). The fake backend executes nothing, so the host side checks that
# every case builds its Vulkan state, sampler and pipeline and that the case table is complete; the pixel verdicts are
# hardware-only (vk/tests/build-t_state_sweep.sh native; notes/state-sweep.md).
if [ -x "$V/out/t_state_sweep-native" ]; then
   for g in v11 v13; do run "state sweep fake $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$V/out/t_state_sweep-native" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader"; done
else
   echo "skip  state sweep (no vk/out/t_state_sweep-native: tests/build-t_state_sweep.sh native)"
fi
# Fixed-function blend equation packing (host, no GPU): every (op, src factor, dst factor) the blender can express must
# evaluate to the Vulkan formula. On main the SRC_COLOR/DST_COLOR ADD pair packed 2*src*dst instead of src^2+dst^2 and
# this row failed; the pair now declines and goes through the blend shader.
if cc -std=gnu11 -O2 -Wall -Wextra -I"$V/src" -o "$OUT/t_blend_eq" "$V/tests/t_blend_eq.c" "$V/src/mali_blend.c" 2>"$OUT/t_blend_eq.build.log"; then
   run "blend equation" 0 "$OUT/t_blend_eq"
else
   echo "FAIL  blend equation (build)"; sed 's/^/        /' "$OUT/t_blend_eq.build.log"; fail=1
fi
for g in v11 v13; do run "vk_mem $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_mem" --direct "$OUT/libvulkan_mali.so"; done
run "mapped memory range bounds" 0 -u LD_PRELOAD python3 -I "$V/tests/test_mapped_ranges.py"
run "external submit wait" 0 -u MALI_ASYNC_EXT_WAIT MALI_BACKEND=fake MALI_FAKE_GPU=v11 "$OUT/t_queue" --direct "$OUT/libvulkan_mali.so" --only extwait
for c in a b; do run "external async gate $c" 0 -u MALI_FAKE_REJECT_EXT_GATE -u MALI_FAKE_OBSERVABLE_IMPORT MALI_ASYNC_EXT_WAIT=1 MALI_BACKEND=fake "$OUT/t_queue" --direct "$OUT/libvulkan_mali.so" --only "extgate-$c"; done
run "external async gate c" 0 -u MALI_FAKE_OBSERVABLE_IMPORT MALI_ASYNC_EXT_WAIT=1 MALI_FAKE_REJECT_EXT_GATE=1 MALI_BACKEND=fake "$OUT/t_queue" --direct "$OUT/libvulkan_mali.so" --only extgate-c
run "external async gate d" 0 -u MALI_FAKE_REJECT_EXT_GATE MALI_ASYNC_EXT_WAIT=1 MALI_FAKE_OBSERVABLE_IMPORT=1 MALI_BACKEND=fake "$OUT/t_queue" --direct "$OUT/libvulkan_mali.so" --only extgate-d
run "external async gate e" 0 -u MALI_ASYNC_EXT_WAIT -u MALI_FAKE_REJECT_EXT_GATE -u MALI_FAKE_OBSERVABLE_IMPORT MALI_BACKEND=fake "$OUT/t_queue" --direct "$OUT/libvulkan_mali.so" --only extgate-e
run "KCPU pending fence model" 0 "$V/../libkbase/check-kcpu-probe.sh"
run "async import reader drain" 0 "$V/tests/build-t_async_map.sh"
for g in v10 v13; do run "wsi dump names $g" 0 "$V/tests/xwsi-dump.sh" "$OUT" $g; done
for g in v10 v13; do run "two conns $g" 0 "$V/tests/xwsi-two-conns.sh" "$OUT" $g; done
for g in v10 v13; do run "threads $g" 0 "$V/tests/xwsi-threads.sh" "$OUT" $g; done
for g in v10 v13; do run "caps2 $g" 0 "$V/tests/xwsi-caps2.sh" "$OUT" $g; done
for g in v10 v13; do run "debug sw on dri3 $g" 0 "$V/tests/xwsi-debug-sw.sh" "$OUT" $g; done
# heap 0 is the commit cap: with a cap below the fixed 1 GiB default, maxMemoryAllocationSize must be clamped to
# the heap we report (VkPhysicalDeviceLimits), and the whole heap must still be allocatable.
for g in v10 v13; do run "vk_mem cap 256 MiB $g" 0 MALI_VRAM_CAP_MB=256 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_mem" --direct "$OUT/libvulkan_mali.so"; done
# The dma-buf fd check (mali_dmabuf.c) both ways: statfs magic, the ioctl fallback with the magic arm forced off, and
# the refusals (memfd, pipe, regular file, /dev/kvm). SKIPs the accept cases on a host with no dma-buf provider.
run "dmabuf fd" 0 "$OUT/t_dmabuf"
for g in v11 v13; do run "vk_vram $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_vram" --direct "$OUT/libvulkan_mali.so"; done
for g in v11 v13; do run "vk_qerr $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_qerr" --direct "$OUT/libvulkan_mali.so"; done
for g in v11 v13; do run "dxvk_wsi $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_dxvk_wsi" --direct "$OUT/libvulkan_mali.so"; done
for g in v11 v13; do run "dxvk_caps $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_dxvk_caps" --direct "$OUT/libvulkan_mali.so" --expect-missing "$DXVK_MISSING"; done
for g in v11 v13; do run "dxvk_api $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_dxvk_api" --direct "$OUT/libvulkan_mali.so"; done
for g in v11 v13; do run "mt stress $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_mt" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader"; done  # TSan/ASan: tests/tsan.supp
run "meta command ownership" 0 -u LD_PRELOAD python3 -I "$V/tests/test_meta_cmd.py"
run "stress startup" 0 -u LD_PRELOAD python3 -I "$V/tests/test_mt_startup.py"
for g in v11 v13; do run "angle_seq $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_angle_seq" --direct "$OUT/libvulkan_mali.so"; done
run "nokopper shim"      0 sh "$V/tests/t_nokopper.sh"
run "banner status file" 0 sh "$V/tests/t_banner.sh" "$OUT"
# Steam session (STEAM-GAPS.md): none of gamescope's vkCreateDevice requirements is missing any more.
STEAM_MISSING=0
# zink (STEAM-GAPS.md): logicOp is on main; EXT_physical_device_drm is advertised only together with a DRM alias of the
# GPU node (t_vk_drm below), which the fake backend has none of, so it stays in this count.
ZINK_MISSING=1
for g in v11 v13; do run "vk_headless $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_headless" --direct "$OUT/libvulkan_mali.so"; done
run "ext_handles v11" 0 -u BL_DRM_STANDIN MALI_DRM_DIR=/nonexistent MALI_BACKEND=fake MALI_FAKE_GPU=v11 "$OUT/t_ext_handles" --direct "$OUT/libvulkan_mali.so"
for g in v11 v13; do run "steam_caps $g" 0 -u BL_DRM_STANDIN MALI_DRM_DIR=/nonexistent MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_steam_caps" --direct "$OUT/libvulkan_mali.so" --expect-missing "$STEAM_MISSING" --expect-zink-missing "$ZINK_MISSING"; done
# VK_EXT_physical_device_drm: the extension exists only with a node that stat() proves is the GPU char device (/dev/mali0;
# the guest's /dev/dri/renderD<N> alias, BL_DRM_STANDIN). Symlinks stand in for the guest's nodes; /dev/null is 1:3.
DRMR=$OUT/drm-render; DRMB=$OUT/drm-both; DRMX=$OUT/drm-bad
rm -rf "$DRMR" "$DRMB" "$DRMX"; mkdir -p "$DRMR" "$DRMB" "$DRMX"
ln -s /dev/null "$DRMR/renderD42"; ln -s /dev/zero "$DRMR/renderD43"; ln -s /dev/zero "$DRMR/card0"
ln -s /dev/null "$DRMB/renderD42"; ln -s /dev/null "$DRMB/card1"
ln -s /dev/zero "$DRMX/renderD43"
DRMT="$OUT/t_vk_drm --direct $OUT/libvulkan_mali.so"
run "drm absent v11"        0 -u BL_DRM_STANDIN $LOADER_ENV MALI_DRM_DIR=/nonexistent MALI_BACKEND=fake MALI_FAKE_GPU=v11 $DRMT --none
run "drm render v11"       0 $LOADER_ENV BL_DRM_STANDIN=/dev/null MALI_DRM_AUTO_STANDIN=0 MALI_DRM_DIR="$DRMR" MALI_BACKEND=fake MALI_FAKE_GPU=v11 $DRMT --node "$DRMR/renderD42"
run "drm render v13"       0 $LOADER_ENV BL_DRM_STANDIN=/dev/null MALI_DRM_AUTO_STANDIN=0 MALI_DRM_DIR="$DRMR" MALI_BACKEND=fake MALI_FAKE_GPU=v13 $DRMT --node "$DRMR/renderD42"
# Auto stand-in: the same node without MALI_DRM_AUTO_STANDIN=0 is reported as primary and render (stock app path).
run "drm auto standin v11" 0 $LOADER_ENV BL_DRM_STANDIN=/dev/null MALI_DRM_AUTO_STANDIN=1 MALI_DRM_DIR="$DRMR" MALI_BACKEND=fake MALI_FAKE_GPU=v11 $DRMT --node "$DRMR/renderD42"
# The stock app's own values (SessionService.kt:1044-1053): /dev/mali0 does not exist under that name here, so the
# driver has to resolve it to the /dev/dri alias of the GPU node we opened - render *and* primary.
run "drm stock standin v11" 0 $LOADER_ENV BL_DRM_STANDIN=/dev/null MALI_DRM_AUTO_STANDIN=1 DD_OPEN_DRIVER=1 DD_DRM_STANDIN=/dev/mali0 MALI_DRM_DIR="$DRMR" MALI_BACKEND=fake MALI_FAKE_GPU=v11 $DRMT --node "$DRMR/renderD42" --primary "$DRMR/renderD42"
run "drm render+primary"   0 $LOADER_ENV BL_DRM_STANDIN=/dev/null MALI_DRM_DIR="$DRMB" MALI_BACKEND=fake MALI_FAKE_GPU=v11 $DRMT --node "$DRMB/renderD42" --primary "$DRMB/card1"
run "drm mismatch absent"  0 $LOADER_ENV BL_DRM_STANDIN=/dev/null MALI_DRM_DIR="$DRMX" MALI_BACKEND=fake MALI_FAKE_GPU=v11 $DRMT --none
# With a node identity zink's list loses that item: only logicOp remains (0 hard).
run "steam_caps v11 drm node" 0 $LOADER_ENV BL_DRM_STANDIN=/dev/null MALI_DRM_DIR="$DRMR" MALI_BACKEND=fake MALI_FAKE_GPU=v11 "$OUT/t_steam_caps" --direct "$OUT/libvulkan_mali.so" --expect-missing "$STEAM_MISSING" --expect-zink-missing 0
rm -rf "$DRMR" "$DRMB" "$DRMX"
# 4x MSAA is opt-in (MALI_EXPERIMENTAL_MSAA=1): the plain `vk_info $g` run above asserts the default 1x, these assert the gate and
# that switching it off again (0) matches the default.
for g in v11 v13; do run "dxvk_caps $g msaa gate" 0 MALI_EXPERIMENTAL_MSAA=1 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_dxvk_caps" --direct "$OUT/libvulkan_mali.so" --expect-missing "$DXVK_MISSING_MSAA"; done
for g in v11 v13; do run "vk_info $g msaa gate" 0 MALI_EXPERIMENTAL_MSAA=1 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_info" --direct "$OUT/libvulkan_mali.so"; done
for g in v11 v13; do run "vk_info $g msaa off" 0 MALI_EXPERIMENTAL_MSAA=0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_info" --direct "$OUT/libvulkan_mali.so"; done
# Every sample-count query must agree, and image creation must refuse a count the device did not offer: with =0 the
# 4x counts are gone from the limits and from VkImageFormatProperties, so vkCreateImage(samples=4) must return
# VK_ERROR_FORMAT_NOT_SUPPORTED (it succeeded before this case existed: an app could build a 4x attachment and hit a
# refusal inside a render pass, notes/ms-stencil-load.md).
for g in v11 v13; do for e in 0 1; do run "vk_feat samplecnt $g msaa=$e" 0 MALI_EXPERIMENTAL_MSAA=$e MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only samplecnt; done; done
# VK_EXT_transform_feedback is ON by default (MALI_EXPERIMENTAL_TF=0 is the legacy opt-out, which also drops the UBO
# counts back to 12/72: the two must never be mixed, see mali_physical_device.c). The extension, the feature bit, the
# properties and the XFB lowering follow that one switch.
for g in v11 v13; do run "vk_feat tf_default $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_default; done
# Interpolation qualifiers (smooth/noperspective/flat x plain/centroid/sample, invariant on and off, forward and reversed
# winding): the fake devices create every pipeline (SPIR-V compile, varying setup, record) and skip the pixels; the
# pixel comparison is hardware-only and is the X4 sweep (notes/interp-sweep.md).
for g in v10 v11 v13; do run "vk_interp $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_interp" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader"; done
# noperspective (the 12 hardware FAILs in notes/interp-sweep.md): the VS must inline the FS's bitfield, not 0. Assert on
# the compiled stages, since the fake backend rasterises nothing: MALI_INTERP_DBG prints the mask each stage compiled with,
# and both must be 1 (varying location 0 of t_interp's noperspective shaders) - a VS with 0 renders c/w on the phone.
# sel=1 is the backend's own "mask ? v * w : v" select around the output store: with the mask 0 the multiply exists but is
# not selected, so a VS that passes this line emits the multiply on the phone (12/12, notes/interp-sweep.md).
# MALI_SHADER_CACHE= : the rows above already cached these modules, and a cache hit compiles nothing to print.
out=$(MALI_BACKEND=fake MALI_FAKE_GPU=v10 MALI_INTERP_DBG=1 MALI_SHADER_CACHE= "$OUT/t_interp" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only noperspective 2>&1)
if echo "$out" | grep -q 'mali_interp: stage=VS mask=00000001 inlined=1 sel=1' &&
   echo "$out" | grep -q 'mali_interp: stage=FS mask=00000001'; then
   echo "ok    vk_interp noperspective mask v10"
else
   echo "FAIL  vk_interp noperspective mask v10"; echo "$out" | grep -E 'mali_interp|FAIL|fail' | head -5 | sed 's/^/        /'; fail=1
fi
for g in v11 v13; do run "vk_info $g tf opt-out" 0 MALI_EXPERIMENTAL_TF=0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_info" --direct "$OUT/libvulkan_mali.so"; done
for g in v11 v13; do run "vk_feat tf_default $g opt-out" 0 MALI_EXPERIMENTAL_TF=0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_default; done
for g in v11 v13; do run "vk_feat tf_record $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_record; done
for g in v11 v13; do run "vk_feat tf_write $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_write; done
# robustness2 (VK_EXT_robustness2 robustBufferAccess2, DXVK 3.1.1 device creation): every access in shader/robust2.comp is one
# element past its descriptor. --robust2 enables the feature at device creation, so the pipeline carries the bounds-checked
# size loads (get_ssbo_size/get_ubo_size -> descriptor dw1 via resource table 62); on the phone the loads must read 0,
# the OOB store/atomic are discarded, and the null descriptor reads 0.
for g in v10 v11 v13; do run "vk_feat robust2 $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only robust2 --robust2; done
for g in v11 v13; do run "vk_feat tf_reject $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_reject; done
# tf_inactive is the guard that makes default-on safe: an XFB program drawn outside Begin/End runs the pipeline's second,
# non-XFB vertex program. The case asserts the driver's own accounting (MALI_TF_DBG names the program and its address, and
# the two draws must pick different binaries); tf_reset asserts the same after a vkResetCommandBuffer.
for g in v11 v13; do run "vk_feat tf_inactive $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_inactive; done
for g in v11 v13; do run "vk_feat tf_reset $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_reset; done
# documented limits, asserted rather than hidden: no counter/append support, no size clamp
for g in v11 v13; do run "vk_feat tf_multi $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_multi; done
for g in v11 v13; do run "vk_feat tf_overflow $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_overflow; done
# opt-out: the extension must not be advertised, so the capture cases must skip and say why (a silent skip would hide a gate that leaks)
out=$(MALI_EXPERIMENTAL_TF=0 MALI_BACKEND=fake MALI_FAKE_GPU=v11 "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only tf_write 2>&1)
if echo "$out" | grep -q '"skipped":"VK_EXT_transform_feedback not advertised"'; then echo "ok    vk_feat tf_write opt-out v11"
else echo "FAIL  vk_feat tf_write opt-out v11"; echo "$out" | sed 's/^/        /'; fail=1; fi

# M4: memory, sync, queue (fake backend; MALI_FAKE_SLOW_US makes the fences really block).
TQ="$OUT/t_queue --direct $OUT/libvulkan_mali.so"
run "queue all v11"      0 MALI_BACKEND=fake MALI_FAKE_GPU=v11 $TQ
run "submit wait profile records" 0 python3 "$V/tests/check_submit_wait_profile.py" "$OUT"
run "queue teardown v13"  0 MALI_BACKEND=fake MALI_FAKE_GPU=v13 MALI_FAKE_SLOW_US=400000 $TQ --only teardown
run "queue all v13 slow" 0 MALI_BACKEND=fake MALI_FAKE_GPU=v13 MALI_FAKE_SLOW_US=200 $TQ --submits 1000
# present ordering (queue-order): the commit never precedes the frame; with a fence it may (MALI_PRESENT_FENCE forces the kernel capability)
for m in 0 1; do run "present order fence=$m" 0 MALI_BACKEND=fake MALI_FAKE_SLOW_US=100000 MALI_PRESENT_FENCE=$m $TQ --only order; done
run "timeout-0 poll does not queue behind a blocking wait" 0 MALI_BACKEND=fake MALI_FAKE_SLOW_US=300000 $TQ --only poll0
run "signal-less submit skips the fence" 0 MALI_BACKEND=fake MALI_FAULT_INJECT=5 $TQ --only nofence
run "MALI_FENCE_ALWAYS restores it (expected fail)" 1 MALI_BACKEND=fake MALI_FAULT_INJECT=5 MALI_FENCE_ALWAYS=1 $TQ --only nofence
for n in 1 50; do run "fault inject $n" 0 MALI_BACKEND=fake MALI_FAULT_INJECT=$n $TQ --only fault; done
# WSI audit regressions: fd validation, sync export waits for a queued signal, DRM modifier/bind checks, failed submit still signals
for c in wsifd syncexport; do run "wsi $c" 0 MALI_BACKEND=fake $TQ --only $c; done
for g in v10 v11 v13; do run "wsi wsiimg $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g $TQ --only wsiimg; done
run "wsi failsignal" 0 MALI_BACKEND=fake MALI_FAULT_INJECT=5 $TQ --only failsignal

# M15: frame profiler (mali_fprof.c) on the fake backend. The last case leaves MALI_FRAME_PROF unset and requires
# silent output: the unset path is the normal driver path, and the test fails if anything is printed or written.
for g in v11 v13; do
   run "frameprof $g"       0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_frameprof" --direct "$OUT/libvulkan_mali.so"
   run "frameprof $g unset" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_frameprof" --direct "$OUT/libvulkan_mali.so" --off
done

# M5/M7: buffers, images, views, samplers, memory binding, descriptor sets, updates, templates (white-box, static link).
for g in v11 v13; do run "resources $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_resources"; done
# Compressed upload objects, exact CPU copy replay and fallback decode-job counts.
# No GPU execution: sampled pixels and decode output still need device validation.
for g in v10 v11 v13; do run "native compressed uploads $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_native_upload"; done
# Temporary combined validation: the staged pipeline adapter is applied here.
for g in v10 v11 v13; do
   run "pipeline full specialization $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g MALI_SHADER_CACHE= \
      "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only spec_many
done
run "resources CRC v11" 0 MALI_BACKEND=fake MALI_FAKE_GPU=v11 MALI_CRC=1 MALI_PROF=1 "$OUT/t_resources"
run "resources CRC write mode disabled v11" 0 MALI_BACKEND=fake MALI_FAKE_GPU=v11 MALI_CRC=write "$OUT/t_resources"
# Count actual descriptor-copy runs as well as checking their bytes. This
# focused host check supplements the complete Mesa-linked t_desc client.
if [ "$SAN" = 1 ]; then
   run "descriptor copy runs" 0 -u LD_PRELOAD python3 "$V/tests/test_descriptor_copy.py" --sanitize
else
   run "descriptor copy runs" 0 python3 "$V/tests/test_descriptor_copy.py"
fi

# Small narrow-texel texture matrix (Chromium path masks). The fake backend executes no shader: this proves only that every
# variant is accepted, recorded and submitted; pixels need a phone (smoke --guest-bin). Copy-plan arithmetic is checked by t_meta.
for g in v10 v11; do run "texupload matrix (no pixels) $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_texupload" --direct "$OUT/libvulkan_mali.so" --quiet; done

# A 4x pass with colour STORE + a resolve attachment must plan a real resolve: the region used to be rebuilt from the wiped
# frame (0x0), so the resolve image was never written (Chromium's path-atlas icons: stale memory or blank).
for g in v10 v11 v13; do
   out=$(MALI_META_DBG=1 MALI_BACKEND=fake MALI_FAKE_GPU=$g timeout -k 5 120 "$OUT/t_texupload" --direct "$OUT/libvulkan_mali.so" --only msaa --quiet 2>&1); rc=$?
   empty=$(grep -c "CmdResolveImage2: emit 0 jobs" <<<"$out"); real=$(grep -c "CmdResolveImage2: emit [1-9]" <<<"$out")
   # 4 formats x 8 sizes x 8 resolves: 6 in-pass STORE ones (pattern, edge, load x2 passes, stencil, subarea) + 2 explicit
   # vkCmdResolveImage = 192 + 64 = 256
   if [ $rc -eq 0 ] && [ "$empty" -eq 0 ] && [ "$real" -ge 256 ]; then echo "ok    msaa store+resolve plans a non-empty resolve $g ($real)"
   else echo "FAIL  msaa store+resolve plans a non-empty resolve $g (exit $rc, empty $empty, real $real)"; fail=1; fi
done

# M9: client draws through the ICD (fake backend: API sequence, compile, CS build and submit; pixels only on hardware).
for g in v11 v13; do
   run "vk_draw no colour blend $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only no_color_blend
   run "vk_draw unused colour blend $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only unused_color_blend
   run "vk_draw $g"       0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --loop 200
   run "vk_draw many $g"  0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only many_draws
   run "vk_draw fl_bound $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only fl_bound
   run "vk_draw sets8 $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only sets8
   run "vk_draw reset $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --loop 1000 --loop-reset
   run "vk_draw blitreplay $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only blitreplay
done

# Geometry shaders, lane 1 (notes/gs-design.md §4). A *provable* pass-through GS is drawn by the vertex program alone
# (zero extra work); every other GS is refused at pipeline creation, and the feature bit is NOT advertised.
# MALI_EXPERIMENTAL_GS=1 is the development gate these cases need -- and gs_limits asserts that even with it set,
# VkPhysicalDeviceFeatures::geometryShader is false, which is the state every application sees (DXVK keeps refusing at
# init). The refusal reasons are checked by name: a bare VK_ERROR_FEATURE_NOT_PRESENT is not evidence of a decision.
for g in v11 v13; do
   # both halves of the Required Limits rule: 0 for every maxGeometry* while the feature is unsupported (gate off),
   # the would-be numbers while the development gate is on -- and geometryShader is false either way
   run "vk_feat gs_limits $g" 0 MALI_EXPERIMENTAL_GS=1 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only gs_limits
   run "vk_feat gs_limits $g gate off" 0 -u MALI_EXPERIMENTAL_GS MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only gs_limits
   run "vk_draw gs_passthrough $g" 0 MALI_EXPERIMENTAL_GS=1 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only gs_passthrough
   run "vk_draw gs_reject $g" 0 MALI_EXPERIMENTAL_GS=1 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only gs_reject
done
out=$(MALI_EXPERIMENTAL_GS=1 MALI_PIPE_DBG=1 MALI_BACKEND=fake MALI_FAKE_GPU=v11 timeout -k 5 120 env "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only gs_reject 2>&1)
gs_rc=$?   # a crash or a timeout must not read as "all six reasons printed"
gs_n=0
for r in "an output is computed, not copied from the input vertex" "max_vertices 6 is not 3" "control flow (opcode" \
         "reads gl_PrimitiveID" "pass-through GS needs a triangle list topology" "geometryShader is not advertised"; do
   echo "$out" | grep -qF "geometry shader refused: $r" && gs_n=$((gs_n+1))
done
if [ $gs_rc -ne 0 ]; then echo "FAIL  gs refusal diagnostic exited $gs_rc (want 0)"; echo "$out" | tail -5 | sed 's/^/        /'; fail=1
elif [ $gs_n -eq 6 ]; then echo "ok    gs refusals name their reason (6/6)"
else echo "FAIL  gs refusals name their reason ($gs_n/6)"; echo "$out" | grep "geometry shader refused" | sed 's/^/        /'; fail=1; fi

# Reference scene (docs/desktop-gpu.md): the real scene, recorded through the ICD with an OPTIMAL-tiled (AFBC on Mali)
# colour attachment read back by vkCmdCopyImageToBuffer. The fake backend executes nothing, so this is the record-side gate
# that keeps the client honest; the RADV reference run and the phone comparison are documented commands, not check.sh cases.
for g in v11 v13; do
   run "vk_ref $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_ref" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader"
done
run "refdiff selftest" 0 python3 -I "$V/tests/refdiff.py" --selftest

# R4-B2: DXVK-required core feature tests (pixels only on hardware).
for g in v11 v13; do
   run "vk_feat $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader"
done

# Optional A8 alpha textures: public capability and command/compile checks;
# sampling and byte readback assertions run only on a real device.
for g in v10 v11 v13; do
   run "vk_feat a8 $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only a8
done

# VK_EXT_provoking_vertex: the fake backend asserts the two hardware copies of "First provoking vertex" (FBD word 11 bit 14, tiler ctx
# word 2 bit 18) in t_cmd --extra (build-t_cmd.sh, below); the t_vk_feat provoking case (flat v0 red / v2 blue) is named here so the
# fake-backend gate cannot silently drop it. Its pixel assertion only runs on hardware (FIRST=red, LAST=blue).
for g in v11 v13; do
   run "vk_feat provoking $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_feat" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only provoking
done

# M11: compute through the ICD (fake backend: compile, CS build and submit; results only on hardware).
# At the advertised 1D limit, prove API completion and require the fake-readback marker.
for g in v10 v11 v13; do
   run "vk_compute 128-wide cross-lane scan (fake only) $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU="$g" bash -ceu '
      receipt=$("$@")
      printf "%s\n" "$receipt"
      grep -Fxq "{\"test\":\"scan128\",\"groups\":4,\"n\":1,\"ok\":true,\"skipped\":\"results: fake backend\"}" <<<"$receipt"
      grep -Fxq "{\"pass\":true}" <<<"$receipt"
   ' scan128 "$OUT/t_vk_compute" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only scan128
done
for g in v11 v13; do
   run "vk_compute $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_compute" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --loop 200
   run "vk_compute shared32 $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_compute" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only shared32
   # A batch of 8 compute pipelines in one call goes through the parallel create path (cache is cold here, so it really compiles). The
   # batch<seq timing assert stays off: MALI_SHADER_CACHE is a path, and a timing check would flake on a loaded host.
   run "vk_compute batch $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_compute" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only batch
   run "vk_meta $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_meta" --direct "$OUT/libvulkan_mali.so" --loop 20
   # A meta op inside a render pass is deferred: recording succeeds, and on hardware the copy/fill runs after the
   # pass; the test asserts the ordering contract, not an immediate refusal.
   run "vk_meta inpass $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_meta" --direct "$OUT/libvulkan_mali.so" --only inpass
   run "vk_meta tiled_reject $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_meta" --direct "$OUT/libvulkan_mali.so" --only tiled_reject
   # packed A8B8G8R8 render target + a 2D view of one slice of a 3D image (zink's 3D render targets)
   run "vk_meta argb8srgb $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_meta" --direct "$OUT/libvulkan_mali.so" --only argb8srgb
   run "vk_meta view3d2d $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_meta" --direct "$OUT/libvulkan_mali.so" --only view3d2d
   # loadOp LOAD of the formats Source-engine/wined3d content uses: D24S8 depth (zs_format 2) and A8B8G8R8 colour.
   run "vk_draw load_d24s8 $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only load_depth24s8
   run "vk_draw load_argb8 $g" 0 MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only load_colour_argb8
done

# Golden command streams + hardware-bug rules (tests/golden.py): the fake backend dumps every submitted CS with the live BOs
# (MALI_FAKE_DUMP); the dump is rendered address-normalised and diffed against tests/golden/<test>-<gpu>.txt. BO flag rules run in the
# fake backend's bo_alloc (a violation fails the test itself).
GOLD=$V/tests/golden; GDIR=$OUT/golden; mkdir -p "$GOLD" "$GDIR"
run "golden packed TLS" 0 python3 -I "$V/tests/test_golden_tls.py"
golden() { # test, gpu, extra args...
   local t=$1 g=$2 name out rc; shift 2
   name=$t-$g; rm -f "$GDIR/$name.jsonl" "$GDIR/$name.txt"
   out=$(MALI_FAKE_DUMP="$GDIR/$name.jsonl" timeout -k 5 120 env MALI_EXPERIMENTAL_MSAA=${GOLD_MSAA:-0} MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_$t" --direct "$OUT/libvulkan_mali.so" "$@" 2>&1); rc=$?
   if [ $rc -ne 0 ]; then echo "FAIL  golden $name (test exit $rc)"; echo "$out" | tail -15 | sed 's/^/        /'; fail=1; return; fi
   out=$(GOLDEN_ARCH=${g#v} timeout -k 5 120 python3 -I "$V/tests/golden.py" "$GDIR/$name.jsonl" "$GDIR/$name.txt" 2>&1); rc=$?
   if [ $rc -ne 0 ]; then echo "FAIL  rules $name"; echo "$out" | head -20 | sed 's/^/        /'; fail=1; return; fi
   [ $verbose = 1 ] && echo "$out" | sed 's/^/        /'
   if [ $bless = 1 ]; then cp "$GDIR/$name.txt" "$GOLD/$name.txt"; echo "bless $name ($(wc -l <"$GOLD/$name.txt") lines)"; return; fi
   if [ ! -f "$GOLD/$name.txt" ]; then echo "FAIL  golden $name: no tests/golden/$name.txt (run ./check.sh --bless)"; fail=1
   elif cmp -s "$GOLD/$name.txt" "$GDIR/$name.txt"; then echo "ok    golden $name ($(grep -c '^kick' "$GOLD/$name.txt") kicks)"
   else echo "FAIL  golden $name differs (./check.sh --bless if intended):"; diff -u "$GOLD/$name.txt" "$GDIR/$name.txt" | head -30 | sed 's/^/        /'; fail=1; fi
}
for g in v11 v13; do
   golden vk_draw $g --spv-dir "$V/shader"
   golden vk_feat $g --spv-dir "$V/shader"
   GOLD_MSAA=1 golden vk_meta $g
done
# Mutable-format views (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT): a render pass renders with the VIEW's format, not the image's.
# PanVK takes the colour attachment format from the image view (panvk_vX_cmd_draw.c:159,171) and its blend conversion format
# from that (:794). The fake backend has no shader interpreter, so t_vk_draw's pixel checks are hardware-only; what it does
# emit is the RT descriptor, whose clear-value words carry the conversion. Frame 1 (R8G8B8A8_UNORM image, SRGB view, 0.5
# linear grey) must hold the sRGB encoding 0xbc, not 0x80; frame 2 (SRGB image, UNORM view) 0x80, not 0xbc.
for g in v10 v11 v13; do
   name=vfmt-$g; rm -f "$GDIR/$name.jsonl" "$GDIR/$name.txt"
   out=$(MALI_FAKE_DUMP="$GDIR/$name.jsonl" MALI_BACKEND=fake MALI_FAKE_GPU=$g timeout -k 5 120 "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only view_format 2>&1); rc=$?
   out2=$(GOLDEN_ARCH=${g#v} timeout -k 5 120 python3 -I "$V/tests/golden.py" "$GDIR/$name.jsonl" "$GDIR/$name.txt" 2>&1); grc=$?
   if [ $rc -ne 0 ]; then echo "FAIL  view_format $g (test exit $rc)"; echo "$out" | tail -8 | sed 's/^/        /'; fail=1
   elif [ $grc -ne 0 ]; then echo "FAIL  rules view_format $g"; echo "$out2" | head -20 | sed 's/^/        /'; fail=1
   elif out=$(python3 -I "$V/tests/vfmt-words.py" "$GDIR/$name.txt" 2>&1); then echo "ok    view_format $g ($out)"
   else echo "FAIL  view_format $g: $out"; fail=1; fi
done
# MALI_PRELOAD_INTERSECT (tests/t_preload_stream.py): with the switch on, a colour LOAD frame runs its preload as pre-frame shader 0
# in mode INTERSECT (one RUN_IDVS less, DCD pointers in live BOs, RT Clean Tile Write off); the mandatory-ALWAYS cases (colour +
# depth/stencil LOAD, 4x + resolve) and switch 0 give byte-identical streams. The default build is covered by the goldens above.
for g in v10 v11 v13; do run "preload intersect CS $g" 0 python3 -I "$V/tests/t_preload_stream.py" "$OUT" "$V/shader" $g; done
# share_idx (tests/check_share_idx.py): the frame-build fast path skips the per-draw register packing when nothing differs
# (mali_cs_emit.c same_draw_words). vkCmdBindIndexBuffer sets no dirty bit, so the index-buffer VA is only protected by being part
# of that key: four draws with identical per-draw words and the index buffer alternating A B A B (an identical pipeline rebind
# before the third) must still write the index-buffer register four times. Explicit only (a new frame would change the goldens).
for g in v11 v13; do
   name=share_idx-$g; rm -f "$GDIR/$name.jsonl"
   out=$(MALI_FAKE_DUMP="$GDIR/$name.jsonl" timeout -k 5 120 env MALI_BACKEND=fake MALI_FAKE_GPU=$g "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" --only share_idx 2>&1); rc=$?
   if [ $rc -ne 0 ]; then echo "FAIL  share_idx CS $g (test exit $rc)"; echo "$out" | tail -10 | sed 's/^/        /'; fail=1; continue; fi
   out=$(timeout -k 5 120 python3 -I "$V/tests/check_share_idx.py" "$GDIR/$name.jsonl" "$g" 2>&1); rc=$?
   if [ $rc -eq 0 ]; then echo "ok    share_idx CS $g ($out)"
   else echo "FAIL  share_idx CS $g (missing per-draw index-buffer write: see same_draw_words)"; echo "$out" | sed 's/^/        /'; fail=1; fi
done
# Shader cache, cold vs warm: the same test on an empty private cache and again on the cache that run left must give byte-identical decoded
# streams (a cached shader that yields different GPU state than a fresh compile would hide behind every host run that has a warm cache; see
# tests/compile-guard.sh for the cause that was found). The warm run must really hit the cache (no new entry) and a damaged entry must be seen.
cwdump() { # test, gpu, cache dir, out name
   rm -f "$GDIR/$4.jsonl" "$GDIR/$4.txt"
   MALI_SHADER_CACHE=$3 MALI_FAKE_DUMP="$GDIR/$4.jsonl" timeout -k 5 120 env MALI_BACKEND=fake MALI_FAKE_GPU=$2 "$OUT/t_$1" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" >/dev/null 2>&1 || return 1
   GOLDEN_ARCH=${2#v} timeout -k 5 120 python3 -I "$V/tests/golden.py" "$GDIR/$4.jsonl" "$GDIR/$4.txt" >/dev/null 2>&1
}
cwpair() { # test, gpu: one cold/warm pair; prints its result lines, exits 1 on failure
   local t=$1 g=$2 fail=0 CW n0 sum0
   CW=$OUT/cw-cache-$t-$g; rm -rf "$CW"; mkdir -p "$CW"
   if ! cwdump $t $g "$CW" cw-cold-$t-$g; then echo "FAIL  cache cold/warm $t $g (cold run failed)"; return 1; fi
   n0=$(ls "$CW" | wc -l); sum0=$(cat "$CW"/*.bin 2>/dev/null | sha256sum)
   if ! cwdump $t $g "$CW" cw-warm-$t-$g; then echo "FAIL  cache cold/warm $t $g (warm run failed)"; return 1; fi
   if [ "$n0" -gt 0 ] && [ "$n0" = "$(ls "$CW" | wc -l)" ] && [ "$sum0" = "$(cat "$CW"/*.bin | sha256sum)" ] && cmp -s "$GDIR/cw-cold-$t-$g.txt" "$GDIR/cw-warm-$t-$g.txt"; then
      echo "ok    shader cache cold == warm $t $g ($n0 entries)"
   else echo "FAIL  shader cache cold != warm $t $g (entries $n0 -> $(ls "$CW" | wc -l)):"; diff -u "$GDIR/cw-cold-$t-$g.txt" "$GDIR/cw-warm-$t-$g.txt" | head -20 | sed 's/^/        /'; fail=1; fi
   return $fail
}
# the four pairs are independent (own cache dir, own output names): run them concurrently, print in the original order
cwpids=""; cwtags=""
for t in vk_draw vk_feat; do for g in v11 v13; do cwpair $t $g >"$GDIR/cw-res-$t-$g.out" 2>&1 & cwpids="$cwpids $!"; cwtags="$cwtags $t:$g"; done; done
set -- $cwpids; for tg in $cwtags; do t=${tg%:*}; g=${tg#*:}; wait "$1" || fail=1; shift; cat "$GDIR/cw-res-$t-$g.out"; done
# teeth: an entry whose immediates differ (what a stale entry of an older lowering looks like) must change the warm dump
CW=$OUT/cw-cache-vk_draw-v11
for f in "$CW"/*.bin; do python3 -I -c 'import sys; b=bytearray(open(sys.argv[1],"rb").read()); b[-1]^=0x5a; open(sys.argv[1],"wb").write(b)' "$f"; done
if cwdump vk_draw v11 "$CW" cw-bad-vk_draw-v11 && ! cmp -s "$GDIR/cw-cold-vk_draw-v11.txt" "$GDIR/cw-bad-vk_draw-v11.txt"; then echo "ok    cache cold/warm self-test fires (damaged entries change the dump)"
else echo "FAIL  cache cold/warm self-test: damaged cache entries did not change the vk_draw dump"; fail=1; fi
rm -rf "$OUT"/cw-cache-* "$GDIR"/cw-*
# The cache key knows only MALI_COMPILE_VERSION: lowering sources and the recorded version must move together.
if [ $bless = 1 ]; then "$V/tests/compile-guard.sh" --bless
elif out=$("$V/tests/compile-guard.sh" 2>&1); then echo "ok    $out"; else echo "FAIL  compile guard:"; echo "$out" | sed 's/^/        /'; fail=1; fi
# The rules must have teeth: each one is made to fire on a deliberately damaged dump / fault-injected backend.
out=$(MALI_GEOM_SIZE=4194304 MALI_FAKE_DUMP="$GDIR/geom.jsonl" MALI_BACKEND=fake MALI_FAKE_GPU=v13 timeout 120 "$OUT/t_vk_draw" --direct "$OUT/libvulkan_mali.so" --spv-dir "$V/shader" 2>&1 >/dev/null)
out=$(GOLDEN_ARCH=13 python3 -I "$V/tests/golden.py" "$GDIR/geom.jsonl" "$GDIR/geom.txt" 2>&1)
if grep -q "R-GEOM" <<<"$out"; then echo "ok    rule self-test R-GEOM fires (4 MiB geometry buffer)"; else echo "FAIL  rule self-test: R-GEOM did not fire on MALI_GEOM_SIZE=4194304"; fail=1; fi
out=$(MALI_FAKE_BADFLAGS=1 MALI_BACKEND=fake MALI_FAKE_GPU=v13 timeout 120 "$OUT/t_vk_meta" --direct "$OUT/libvulkan_mali.so" 2>&1)
if grep -q "RULE VIOLATION" <<<"$out"; then echo "ok    rule self-test R-FLAGS fires (EVENT|CACHED BO rejected)"; else echo "FAIL  rule self-test: R-FLAGS did not fire with MALI_FAKE_BADFLAGS=1"; fail=1; fi
out=$(python3 -I "$V/tests/selftest.py" "$GDIR/vk_draw-v11.jsonl" "$GDIR/vk_draw-v13.jsonl" "$GDIR" 2>&1 | grep -v '^warn:'); echo "$out"
grep -q '^FAIL' <<<"$out" && fail=1
rm -f "$GDIR/geom.jsonl"

# Standalone offline tests (each builds itself against the Mesa tree, then runs; they exit non-zero on failure).
if [ "$SAN" = 1 ] || [ "$TSAN" = 1 ]; then
   echo "skip  build-t_*.sh tests (not sanitized)"
else
   for t in afbc arena bbox bc cmd compile desc earlyzs hmask image memsync meta pipeline_spec preload_mode qpool query query_wait sample_mask txf txf_cc; do run "t_$t" 0 "$V/tests/build-t_$t.sh"; done
   for t in bc bo_registration bo_registry bopool cmd compile desc image memsync meta qpool query txf txf_cc; do run "t_$t" 0 "$V/tests/build-t_$t.sh"; done
   run "t_import_race (TSan)" 0 "$V/tests/build-t_import_race.sh"
   # Unity 2023.2 capability probe: every format it hands to vkCreateImage, and the swapchain contract (surface rows only when the tree
   # has a WSI platform; the plain build skips them with a message, the x11 run is tests/xwsi-host.sh's job).
   for g in v11 v13; do run "unity_caps $g" 0 OUT_DIR="$OUT" "$V/tests/build-t_unity_caps.sh" $g; done
fi

# v10 (Mali-G610, Poco X4 GT): every fake-backend case above, once more on MALI_FAKE_GPU=v10.
G=v10; F="MALI_BACKEND=fake MALI_FAKE_GPU=v10"; DL="--direct $OUT/libvulkan_mali.so"
run "loader v10"      0 $LOADER_ENV $F "$OUT/t_icd" --expect-name "Mali-G610"
run "direct v10"      0 $F "$OUT/t_icd" $DL --expect-name "Mali-G610"
run "vk_info v10"     0 $F "$OUT/t_vk_info" $DL
run "dxvk_caps v10"   0 $F "$OUT/t_dxvk_caps" $DL --expect-missing "$DXVK_MISSING"
run "steam_caps v10"   0 $F "$OUT/t_steam_caps" $DL --expect-missing "$STEAM_MISSING" --expect-zink-missing "$ZINK_MISSING"
run "vk_trace v10"    0 $F "$OUT/t_vk_trace" $DL
# the trace handler observes and chains: a SIGSEGV the program fixes up (mprotect + return), a SIGBUS it longjmps out of, an
# ignored SIGBUS and the no-handler (SIG_DFL) death path (FEX: replacing FEX's own SIGBUS handler killed the game)
run "trace chain v10" 0 $F "$OUT/t_trace_chain" $DL
run "angle_seq v10"   0 $F "$OUT/t_angle_seq" $DL
run "queue all v10"   0 $F $TQ
run "resources v10"   0 $F "$OUT/t_resources"
run "vk_draw v10"       0 $F "$OUT/t_vk_draw" $DL --spv-dir "$V/shader" --loop 200
run "vk_draw many v10"  0 $F "$OUT/t_vk_draw" $DL --spv-dir "$V/shader" --only many_draws
run "vk_draw sets8 v10" 0 $F "$OUT/t_vk_draw" $DL --spv-dir "$V/shader" --only sets8
run "vk_draw reset v10" 0 $F "$OUT/t_vk_draw" $DL --spv-dir "$V/shader" --loop 1000 --loop-reset
run "vk_draw blitreplay v10" 0 $F "$OUT/t_vk_draw" $DL --spv-dir "$V/shader" --only blitreplay
run "vk_ref v10"        0 $F "$OUT/t_vk_ref" $DL --spv-dir "$V/shader"
run "zink host triangle v10" 0 "$V/tests/zink-host.sh" "$OUT" v10
# X11 WSI (skips itself without gamescope, t_vk_xcb, or an ICD built from a Mesa tree with -Dplatforms=x11): xcb swapchain + glxinfo -B via zink
for g in v10 v13; do run "x11 wsi host $g" 0 "$V/tests/xwsi-host.sh" "$OUT" $g; done
for g in v10 v13; do run "x11 shm leak $g" 0 "$V/tests/xwsi-shm-leak.sh" "$OUT" $g; done
for g in v10 v13; do run "x11 shm gate $g" 0 "$V/tests/xwsi-shm-gate.sh" "$OUT" $g; done
for g in v10 v13; do run "wl mock host $g" 0 "$V/tests/wlmock-host.sh" "$OUT" $g; done
run "vk_feat v10"     0 $F "$OUT/t_vk_feat" $DL --spv-dir "$V/shader"
run "vk_compute v10"  0 $F "$OUT/t_vk_compute" $DL --spv-dir "$V/shader" --loop 200
run "vk_meta v10"     0 $F "$OUT/t_vk_meta" $DL --loop 20
cc -std=gnu11 -I"$V/../libkbase/include" -I"$V/../libkbase/src" -o "$OUT/t_v10_cs" "$V/tests/t_v10_cs.c" "$V/../libkbase/src/draw.c" && run "v10 cs/zsd packers" 0 "$OUT/t_v10_cs" || { echo "FAIL  t_v10_cs build"; fail=1; }

# Exported symbols: the three loader entry points and nothing else.
syms=$(nm -D --defined-only "$OUT/libvulkan_mali.so" | awk '{print $3}' | grep -v '^$' | sort | tr '\n' ' ')
want="vk_icdGetInstanceProcAddr vk_icdGetPhysicalDeviceProcAddr vk_icdNegotiateLoaderICDInterfaceVersion "
if [ "$syms" = "$want" ]; then echo "ok    exported symbols"; else echo "FAIL  exported symbols: $syms"; fail=1; fi

# No LGPL libelf on the link line (R3-PLAN.md section 7).
if readelf -d "$OUT/libvulkan_mali.so" | grep NEEDED | grep -qi libelf; then echo "FAIL  libelf in NEEDED"; fail=1; else echo "ok    no libelf in NEEDED"; fi

# No PanVK code in the binary.
if nm "$OUT/libvulkan_mali.so" 2>/dev/null | grep -qi 'panvk'; then echo "FAIL  panvk symbols linked"; fail=1; else echo "ok    no panvk symbols"; fi

# Desktop software rasteriser (MALI_SOFT=1, docs/host-harness.md): real frames rendered on the CPU from the frame record and
# compared tile by tile with tests/golden/soft-frame.txt. Deterministic across v10/v11/v13 (the CPU path never looks at the arch).
if [ -x "$OUT/t_soft_frame" ]; then
   if [ $bless = 1 ]; then
      # a failed render under --bless must fail the gate: the golden is then stale or untouched, not blessed
      if out=$(MALI_TARGET=${MALI_TARGET:-native} "$V/tests/soft-frame.sh" --bless 2>&1); then echo "ok    soft frames (golden re-blessed)"
      else echo "FAIL  soft frames (--bless):"; echo "$out" | sed 's/^/        /'; fail=1; fi
   elif out=$(MALI_TARGET=${MALI_TARGET:-native} "$V/tests/soft-frame.sh" 2>&1); then echo "ok    ${out#ok }"
   else echo "FAIL  soft frames:"; echo "$out" | sed 's/^/        /'; fail=1; fi
else
   echo "skip  soft frames (t_soft_frame not built)"
fi

if command -v vulkaninfo >/dev/null; then
   out=$(env $LOADER_ENV MALI_BACKEND=fake MALI_FAKE_GPU=v13 vulkaninfo --summary 2>&1); rc=$?
   if [ $rc -eq 0 ] && grep -q "Mali-G925 MC11 (mali-own, fake backend)" <<<"$out"; then echo "ok    vulkaninfo --summary"; else echo "FAIL  vulkaninfo --summary (exit $rc)"; fail=1; echo "$out" | tail -20; fi
   out=$(env $LOADER_ENV MALI_BACKEND=fake MALI_FAKE_GPU=v11 vulkaninfo 2>&1); rc=$?
   if [ $rc -eq 0 ] && grep -q "maxImageDimension2D" <<<"$out"; then echo "ok    vulkaninfo (full)"; else echo "FAIL  vulkaninfo full (exit $rc)"; fail=1; echo "$out" | tail -20; fi
else
   echo "skip  vulkaninfo (not installed)"
fi

# progress diagram (docs/progress.svg) is current: derived from the tree, offline, well under a second
if [ -n "${MALI_SKIP_PROGRESS_CHECK:-}" ]; then echo "skip  progress diagram (CI refreshes it on main)"
elif out=$(python3 "$V/../tools/progress.py" --check 2>&1); then echo "ok    progress diagram"; else echo "FAIL  progress diagram"; echo "$out" | sed 's/^/        /'; fail=1; fi

# no private identifiers (serials, home paths, IPs, emails) in tracked files
if env -u LD_PRELOAD "$V/../tools/private-lint.sh" >/dev/null; then echo "ok    private-lint"; else echo "FAIL  private-lint"; env -u LD_PRELOAD "$V/../tools/private-lint.sh" | sed 's/^/        /'; fail=1; fi

# opt-in: host dEQP-VK gate (slow; needs the host deqp-vk build, see deqp/README.md)
if [ $deqp_host = 1 ]; then
   hd=${DEQP_VK:-$V/../third_party/build-vk-x86-host/external/vulkancts/modules/vulkan/deqp-vk}
   if [ ! -x "$hd" ]; then echo "skip  host dEQP (--deqp-host): no deqp-vk at ${hd#$V/../} -- build it first, see deqp/README.md"
   else
      [ -f "$V/out/native-san/libvulkan_mali.so" ] || (MALI_SAN=1 MALI_TARGET=native-san "$V/build.sh" >/dev/null 2>&1)
      out=$(timeout 900 "$V/deqp/host-run.sh" 2>&1); rc=$?
      if [ $rc -eq 0 ]; then echo "ok    host dEQP (no new Crash/Timeout/NotSupported)"; else echo "FAIL  host dEQP gate"; echo "$out" | grep -v '^  v1[13]: ' | tail -25 | sed 's/^/        /'; fail=1; fi
   fi
fi

[ $fail = 0 ] && echo OK || { echo FAILED; exit 1; }
