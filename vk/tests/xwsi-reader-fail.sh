#!/bin/bash
# SPDX-License-Identifier: MIT
# Fault the first WSI CPU touch: product copies fail closed; optional dumps skip only the failed frame.
set -eu
OUT=$(cd "$1" && pwd)
command -v gamescope >/dev/null && command -v Xwayland >/dev/null || { echo "skip: no headless X server"; exit 0; }
[ -x "$OUT/t_vk_xcb" ] || { echo "skip: no t_vk_xcb"; exit 0; }
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
cat >"$W/run.sh" <<EOF
#!/bin/sh
export ENABLE_GAMESCOPE_WSI=0 MALI_BACKEND=fake MALI_FAKE_GPU=v11 MALI_SOFT=1
export VK_DRIVER_FILES="$OUT/mali_icd.json" VK_ICD_FILENAMES="$OUT/mali_icd.json"
export MALI_TEST_WSI_TOUCH_FAIL=1 MALI_WSI_DEBUG=1
MALI_WSI=hw timeout 60 "$OUT/t_vk_xcb" --direct "$OUT/libvulkan_mali.so" >"$W/shm.log" 2>&1; echo \$? >"$W/shm.rc"
MALI_WSI=xput timeout 60 "$OUT/t_vk_xcb" --direct "$OUT/libvulkan_mali.so" >"$W/xput.log" 2>&1; echo \$? >"$W/xput.rc"
MALI_WSI=hw MALI_WSI_DUMP="$W/dump" MALI_WSI_DUMP_EVERY=1 timeout 60 "$OUT/t_vk_xcb" --direct "$OUT/libvulkan_mali.so" >"$W/dump.log" 2>&1; echo \$? >"$W/dump.rc"
EOF
chmod +x "$W/run.sh"
timeout 120 gamescope --backend headless -W 640 -H 480 -- "$W/run.sh" >"$W/gamescope.log" 2>&1 || :
for mode in shm xput; do
   [ "$(cat "$W/$mode.rc" 2>/dev/null || echo missing)" = 1 ] &&
   grep -q 'FAIL present frame 0 = -4 per-result=-4' "$W/$mode.log" ||
      { echo "FAIL $mode: expected present and per-result DEVICE_LOST"; tail -10 "$W/$mode.log" 2>/dev/null || cat "$W/gamescope.log"; exit 1; }
done
grep -q 'x11 present: shm=1' "$W/shm.log" || { echo "FAIL shm path not selected"; exit 1; }
grep -q 'x11 present:.*putimage' "$W/xput.log" || { echo "FAIL xput path not selected"; exit 1; }
[ "$(cat "$W/dump.rc" 2>/dev/null || echo missing)" = 0 ] &&
grep -q 'file=none reason="CPU reader synchronization failed"' "$W/dump.txt" &&
grep -q '^PASS' "$W/dump.log" &&
[ -z "$(find "$W" -name 'dump-*-sc0-1.ppm' -print -quit)" ] &&
[ -n "$(find "$W" -name 'dump-*-sc0-2.ppm' -print -quit)" ] ||
   { echo "FAIL optional dump failure/retry"; tail -15 "$W/dump.log" 2>/dev/null || :; exit 1; }
echo "ok    WSI reader failure: shm and PutImage reject; dump skips and retries"
