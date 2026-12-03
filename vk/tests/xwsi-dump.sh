#!/bin/bash
# SPDX-License-Identifier: MIT
# Two XCB fixture processes share a dump prefix. Each destroys and recreates a swapchain in slot zero.
# Usage: xwsi-dump.sh <out dir with libvulkan_mali.so, mali_icd.json, t_vk_xcb> [gpu v10|v11|v13]
# MALI_WSI_DUMP_XVFB=1 uses a private Xvfb server instead of headless gamescope/Xwayland.
set -u
OUT=$1; GPU=${2:-v10}
if [ "${MALI_WSI_DUMP_XVFB:-0}" = 1 ]; then
   for c in Xvfb xvfb-run xauth; do
      command -v "$c" >/dev/null || { echo "FAIL: Xvfb requested but $c is missing"; exit 1; }
   done
   [ -x "$OUT/t_vk_xcb" ] || { echo "FAIL: Xvfb requested but no t_vk_xcb in $OUT"; exit 1; }
else
   [ -x "$OUT/t_vk_xcb" ] || { echo "skipped: no t_vk_xcb in $OUT"; exit 0; }
   for c in gamescope Xwayland; do command -v "$c" >/dev/null || { echo "skipped: no $c"; exit 0; }; done
fi
OUT=$(cd "$OUT" && pwd) || exit 1
W=$(mktemp -d) || exit 1
trap 'rm -rf "$W"' EXIT
mkdir "$W/dumps" || exit 1

cat >"$W/inner.sh" <<'INNER'
#!/bin/sh
OUT=$1; GPU=$2; W=$3
export MALI_BACKEND=fake MALI_FAKE_GPU="$GPU" MALI_SOFT=1 MALI_WSI=hw MESA_VK_WSI_DEBUG=sw
export VK_DRIVER_FILES="$OUT/mali_icd.json" VK_ICD_FILENAMES="$OUT/mali_icd.json"
export MALI_WSI_DEBUG=1 MALI_WSI_DEBUG_EVERY=1 MALI_WSI_DUMP="$W/dumps/f" MALI_WSI_DUMP_EVERY=1
timeout 50 "$OUT/t_vk_xcb" --recreate --direct "$OUT/libvulkan_mali.so" >"$W/a.log" 2>&1 &
a=$!
timeout 50 "$OUT/t_vk_xcb" --recreate --direct "$OUT/libvulkan_mali.so" >"$W/b.log" 2>&1 &
b=$!
wait "$a"; echo $? >"$W/a.rc"
wait "$b"; echo $? >"$W/b.rc"
ls -1 "$W/dumps" >"$W/before.ls" && cp "$W/dumps/f.txt" "$W/before.txt" || exit 1
unset MALI_WSI_DUMP MALI_WSI_DUMP_EVERY
(cd "$W/dumps" && timeout 50 "$OUT/t_vk_xcb" --direct "$OUT/libvulkan_mali.so") >"$W/q.log" 2>&1
echo $? >"$W/q.rc"
ls -1 "$W/dumps" >"$W/after.ls"
INNER
chmod +x "$W/inner.sh" || exit 1
if [ "${MALI_WSI_DUMP_XVFB:-0}" = 1 ]; then
   # A fixture disconnects between swapchain lifetimes. Keep the server ready between clients.
   timeout 110 env -u DISPLAY -u WAYLAND_DISPLAY xvfb-run -a -e "$W/xvfb.log" \
      -s '-screen 0 640x480x24 -nolisten tcp -noreset' "$W/inner.sh" "$OUT" "$GPU" "$W" >"$W/server.log" 2>&1
else
   timeout 110 gamescope --backend headless -W 640 -H 480 -- "$W/inner.sh" "$OUT" "$GPU" "$W" >"$W/server.log" 2>&1
fi
server_rc=$?

for x in a b q; do
   rc=$(cat "$W/$x.rc" 2>/dev/null || echo 1)
   [ "$rc" = 0 ] || { echo "FAIL: run $x exit $rc (server exit $server_rc)"; tail -n 8 "$W/$x.log" "$W/server.log"; exit 1; }
done
[ "$server_rc" = 0 ] || { echo "FAIL: headless server exit $server_rc"; tail -8 "$W/server.log"; exit 1; }

# Check the whole PPM-to-sidecar mapping. Both lifetimes reuse sc0 and start at frame 1.
shopt -s nullglob
files=("$W"/dumps/*.ppm)
[ "${#files[@]}" = 12 ] || { echo "FAIL: expected 12 dumps, got ${#files[@]}"; ls "$W/dumps"; exit 1; }
declare -A chains first_frames
for file in "${files[@]}"; do
   name=${file##*/}
   if [[ $name =~ ^f-t_vk_xcb-([0-9]+)-sc0c([0-9]+)-([1-3])\.ppm$ ]] && [ -s "$file" ]; then
      pid=${BASH_REMATCH[1]} chain=${BASH_REMATCH[2]} frame=${BASH_REMATCH[3]}
   else
      echo "FAIL: unusable dump $name"; exit 1
   fi
   record=$(grep -F "dump frame=$frame sc=0 chain=$chain comm=t_vk_xcb pid=$pid " "$W/dumps/f.txt")
   if [[ $record == *$'\n'* || $record != *" file=$file" ||
         $record != *" platform=xcb surface=0x"* ||
         $record != *" format=44(VK_FORMAT_B8G8R8A8_UNORM) layout=linear "* ]]; then
      echo "FAIL: expected one matching XCB sidecar record for $name"; exit 1
   fi
   chains["$pid:$chain"]=$(( ${chains["$pid:$chain"]:-0} + 1 ))
   if [ "$frame" = 1 ]; then first_frames["$pid"]=$(( ${first_frames["$pid"]:-0} + 1 )); fi
done
[ "${#first_frames[@]}" = 2 ] || { echo "FAIL: expected dumps from two processes"; exit 1; }
for count in "${first_frames[@]}"; do
   [ "$count" = 2 ] || { echo "FAIL: a process did not dump both swapchain creations"; exit 1; }
done
for count in "${chains[@]}"; do
   [ "$count" = 3 ] || { echo "FAIL: a swapchain did not dump all three frames"; exit 1; }
done
lines=$(wc -l < "$W/dumps/f.txt")
[ "$lines" -eq "${#files[@]}" ] || { echo "FAIL: $lines sidecar lines for ${#files[@]} dumps"; exit 1; }

for x in a b; do
   summaries=$(grep -Ec '^mali_vk: wsi present: sc0 xcb .* sw=1 frames=[1-3] image=[0-9]+' "$W/$x.log")
   [ "$summaries" = 6 ] || { echo "FAIL: run $x has $summaries per-chain summaries, expected 6"; exit 1; }
done
cmp -s "$W/before.ls" "$W/after.ls" && cmp -s "$W/before.txt" "$W/dumps/f.txt" \
   || { echo "FAIL: the run with MALI_WSI_DUMP unset changed the dumps or sidecar"; exit 1; }

echo "ok    wsi dump ($GPU): 12 dumps and 12 records, two swapchain creations per process, no output with dumping unset"
