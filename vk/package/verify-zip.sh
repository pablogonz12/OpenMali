#!/bin/bash
# SPDX-License-Identifier: MIT
# Unpack a mali-open zip into a scratch dir and check it the way DroidDeck's importer would (LinuxVulkanDriverManager.adopt):
# meta.json kind, library name allowlist, ELF class, "libc.so.6" string. A native (x86-64, TESTONLY) zip is additionally run through
# the system Vulkan loader on the fake backend (v11 and v13) with t_icd and vulkaninfo.
# For an OpenMali release pair, also check the manifest, Android ABI, packaged helper and hashes covering both halves.
#   ./verify-zip.sh <zip> [--t-icd path]      default t_icd: ../out/native/t_icd
set -uo pipefail
export LC_ALL=C
P=$(cd "$(dirname "$0")" && pwd); V=$(dirname "$P")
. "$P/pair-id.sh"
[ $# -ge 1 ] || { echo "usage: verify-zip.sh <zip> [--t-icd path]"; exit 2; }
zip=$(realpath "$1"); shift
ticd=$V/out/native/t_icd
[ "${1:-}" = "--t-icd" ] && ticd=$(realpath "$2")
fail=0
ok()   { echo "ok    $*"; }
bad()  { echo "FAIL  $*"; fail=1; }

scope=$(python3 -B "$P/package_archive.py" "$zip") ||
   { bad "ZIP member inventory"; exit 1; }
scratch=$(mktemp -d); trap 'rm -rf "$scratch"' EXIT
unzip -q "$zip" -d "$scratch" || { echo "FAIL  unzip"; exit 1; }
cd "$scratch" || exit 1   # scratch dir is ours; nothing in it is executed except via explicit paths below

if [ "$scope" = pair ]; then
   # Only preflight-admitted fixed payload filenames take part in the manifest.
   pair_payload=(manifest.json android/*.so android/meta.json
      linux/LICENSE linux/NOTICE-MESA.txt linux/VERSION linux/icd.json linux/libvulkan_panfrost.so linux/meta.json)
   sha256sum "${pair_payload[@]}" | cmp -s - SHA256SUMS ||
      { bad "pair SHA256SUMS"; exit 1; }
   ok "pair SHA256SUMS"
   jq -e '(.tag | type == "string" and length <= 64 and test("^PanVK-MaliOpen-[A-Za-z0-9]+(-[A-Za-z0-9]+)*$")) and
      .package == "PanVK-MaliOpen" and (.version | type == "string" and length > 0) and
      .drivers.android.path == "android" and .drivers.linux.path == "linux"' manifest.json >/dev/null ||
      { bad "pair manifest"; exit "$fail"; }
   ok "pair manifest"
   pair_tag=$(jq -er .tag manifest.json) && openmali_pair_tag_matches . "$pair_tag" ||
      { bad "pair tag does not match package identity"; exit "$fail"; }
   ok "pair tag matches package identity"
   jq -e '.libraryName == "libvulkan_panfrost.so" and
      (.kind != "linux-vulkan-icd" and .kind != "wayland-game-driver")' android/meta.json >/dev/null &&
      ok "Android metadata" || bad "Android metadata"
   android_so=android/libvulkan_panfrost.so
   android_dynamic=$(readelf -d "$android_so")
   if readelf -h "$android_so" | grep -q 'Machine:.*AArch64' &&
      grep -q 'Shared library: \[libc\.so\]' <<<"$android_dynamic" &&
      ! grep -aqF 'libc.so.6' "$android_so"; then
      ok "Android AArch64 Bionic ELF"
   else
      bad "Android library is not an AArch64 Bionic ELF"
   fi
   if grep -q 'Shared library: \[libdrm_full\.so\]' <<<"$android_dynamic" &&
      [ ! -f android/libdrm_full.so ]; then
      bad "missing Android dependency libdrm_full.so"
   fi
   if [ -f android/libdrm_full.so ]; then
      readelf -h android/libdrm_full.so | grep -q 'Machine:.*AArch64' &&
         ok "Android libdrm_full.so AArch64 ELF" || bad "Android libdrm_full.so is not AArch64"
   fi
   cd linux || exit 1
else
   flat_payload=(LICENSE NEEDED.txt NOTICE-MESA.txt README.txt VERSION icd.json libvulkan_panfrost.so meta.json)
   sha256sum "${flat_payload[@]}" | cmp -s - SHA256SUMS ||
      { bad "flat SHA256SUMS"; exit 1; }
   ok "flat SHA256SUMS"
fi

for f in meta.json libvulkan_panfrost.so icd.json LICENSE NOTICE-MESA.txt VERSION; do
   [ -f "$f" ] && ok "has $f" || bad "missing $f"
done

lib=libvulkan_panfrost.so
elf=$(readelf -W -h "$lib" 2>/dev/null) || { bad "cannot read packaged Linux ELF"; exit 1; }
grep -Eq 'Class:[[:space:]]+ELF64$' <<<"$elf" &&
   grep -Eq 'Data:.*little endian$' <<<"$elf" &&
   grep -Eq 'Type:[[:space:]]+DYN([[:space:]]|$)' <<<"$elf" ||
   { bad "packaged Linux ELF must be 64-bit, little-endian and shared"; exit 1; }
mach=$(awk -F: '/Machine/{sub(/^ +/,"",$2);print $2}' <<<"$elf")
case $mach in
   "Advanced Micro Devices X86-64") machine=x86_64 ;;
   AArch64) machine=aarch64 ;;
   *) bad "unsupported packaged Linux ELF machine: $mach"; exit 1 ;;
esac
pkg=$(jq -ers -L "$P" --arg scope "$scope" --arg machine "$machine" '
   include "linux-package-schema";
   openmali_linux_package($scope; $machine) | [.variant, (.testOnly | tostring)] | @tsv
' meta.json) || { bad "Linux variant/architecture/testOnly metadata"; exit 1; }
IFS=$'\t' read -r variant testonly <<<"$pkg"
ok "Linux $variant, machine $machine, testOnly $testonly"
jq -e '.name and .driverVersion and .minGlibc' meta.json >/dev/null && ok "meta name/driverVersion/minGlibc" || bad "meta fields"
jq -r '.ICD.library_path' icd.json | grep -q '^\./libvulkan_panfrost.so$' && ok "icd.json relative library_path" || bad "icd.json library_path"

if [ "$testonly" = false ]; then
   grep -aq 'libc.so.6' "$lib" && ok "contains libc.so.6 (importer isGlibc)" || bad "no libc.so.6 string"
fi
# WSI: ANGLE's VerifyExtensionsPresent needs VK_EXT_headless_surface (with the headless platform's vkCreateHeadlessSurfaceEXT compiled in)
for n in VK_EXT_headless_surface vkCreateHeadlessSurfaceEXT VK_EXT_swapchain_colorspace; do
   grep -aq "$n" "$lib" && ok "contains $n" || bad "no $n string (headless/colorspace WSI missing)"
done
# exports: loader entry points only
syms=$(nm -D --defined-only "$lib" | awk '{print $3}' | sort | tr '\n' ' ')
want="vk_icdGetInstanceProcAddr vk_icdGetPhysicalDeviceProcAddr vk_icdNegotiateLoaderICDInterfaceVersion "
[ "$syms" = "$want" ] && ok "exports = 3 loader entry points" || bad "exports: $syms"
echo "# NEEDED: $(readelf -d "$lib" | grep -o 'Shared library: \[[^]]*\]' | sed 's/.*\[\(.*\)\]/\1/' | tr '\n' ' ')"
echo "# highest GLIBC: $(readelf -V "$lib" | grep -o 'GLIBC_[0-9.]*' | sort -V | tail -1)  (meta minGlibc: $(jq -r .minGlibc meta.json))"
# WSI variant: the X11 surface names are what Steam's CEF/ANGLE client asks for through the loader (VK_KHR_xlib/xcb_surface). A Wayland-only
# library in that slot is the failure this check exists for, so a wsi zip must carry both names and the libxcb NEEDED entry.
case $variant in
   *-wsi)
      for n in VK_KHR_surface VK_KHR_xcb_surface VK_KHR_xlib_surface VK_KHR_wayland_surface; do
         grep -aq "$n" "$lib" && ok "wsi: advertises $n" || bad "wsi: $n not in the library"
      done
      readelf -d "$lib" | grep -q 'libxcb.so.1' && ok "wsi: links libxcb.so.1 (wsi_common_x11)" || bad "wsi: no libxcb.so.1 NEEDED"
      ;;
   *-wl)
      grep -aq 'VK_KHR_wayland_surface' "$lib" && ok "wl: advertises VK_KHR_wayland_surface" || bad "wl: no wayland surface"
      echo "# note: $variant has no X11 surface (Steam's CEF client needs the -wsi variant)"
      ;;
esac

if [ "$testonly" = true ]; then
   [ "$fail" -eq 0 ] || { echo "FAILED: not loading an unverified native package"; exit "$fail"; }
   [ -x "$ticd" ] || { bad "t_icd not found at $ticd (run ../build.sh)"; exit 1; }
   env_base="VK_DRIVER_FILES=$scratch/icd.json VK_ICD_FILENAMES=$scratch/icd.json VK_LOADER_LAYERS_DISABLE=~all~ MALI_BACKEND=fake"
   for g in "v11 Mali-G615" "v13 Mali-G925"; do
      set -- $g
      out=$(env $env_base MALI_FAKE_GPU=$1 "$ticd" --expect-name "$2" 2>&1) && ok "t_icd via loader $1 ($2)" || { bad "t_icd loader $1"; echo "$out" | sed 's/^/        /'; }
      out=$(env MALI_BACKEND=fake MALI_FAKE_GPU=$1 "$ticd" --direct "$scratch/$lib" --expect-name "$2" 2>&1) && ok "t_icd direct $1" || { bad "t_icd direct $1"; echo "$out" | sed 's/^/        /'; }
      if command -v vulkaninfo >/dev/null; then
         out=$(env $env_base MALI_FAKE_GPU=$1 vulkaninfo --summary 2>&1); echo "$out" | grep -q "$2" && ok "vulkaninfo $1 sees $2" || { bad "vulkaninfo $1"; echo "$out" | tail -8 | sed 's/^/        /'; }
      else echo "# vulkaninfo not installed, skipped"; fi
   done
else
   echo "# aarch64 zip: loader run skipped on this host (no qemu-user); verify the native TESTONLY zip for the runtime check, or on a phone via driver/vk/tests/m2guest.sh"
fi
[ $fail = 0 ] && echo "OK" || echo "FAILED"
exit $fail
