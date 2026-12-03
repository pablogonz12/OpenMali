#!/bin/bash
# SPDX-License-Identifier: MIT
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
export MALI_TEST_MULTI_SHM_FAIL=1 MALI_WSI_DEBUG=1 MALI_WSI=hw
timeout 60 "$OUT/t_vk_xcb" --direct "$OUT/libvulkan_mali.so" >"$W/client.log" 2>&1
echo \$? >"$W/rc"
EOF
chmod +x "$W/run.sh"
timeout 120 gamescope --backend headless -W 640 -H 480 -- "$W/run.sh" >"$W/server.log" 2>&1 || :
[ "$(cat "$W/rc" 2>/dev/null || echo missing)" = 0 ] &&
grep -q 'multi result=-4 per=0,-4' "$W/client.log" &&
grep -q 'wsi present image .*path shm' "$W/client.log" &&
[ "$(grep -c 'wsi shm present fence index' "$W/client.log" || :)" = 1 ] &&
awk '/wsi present image .*path shm/ {copied=1}
     /wsi shm present fence index 0 -> 0/ {if (copied) signaled=1}
     END {exit !signaled}' "$W/client.log" ||
   { echo "FAIL multi SHM present/fence"; tail -30 "$W/client.log" 2>/dev/null || cat "$W/server.log"; exit 1; }
echo "ok    first SHM present fence signaled once before second reader failure"
