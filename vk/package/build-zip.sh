#!/bin/bash
# SPDX-License-Identifier: MIT
# Package the own Vulkan driver as a DroidDeck/MediaDeck "Linux Vulkan driver" zip.
#   ./build-zip.sh [-o outdir] [--bundle <PanVK-Android adrenotools zip>] [variant...]     variants: a64-glibc a64-glibc-wsi a64-glibc-wl native   (default: a64-glibc a64-glibc-wsi)
# --release-main FULL_SHA --android-sha256 FULL_SHA256: pin both release inputs.
# Output: <outdir>/mali-open-<variant>-<YYYYmmdd>.zip   (outdir default: ./dist)
# Date and ZIP timestamps use SOURCE_DATE_EPOCH or the source commit's time, in UTC.
# a64-* zips are importable in the app. The "native" zip is x86-64, for verify-zip.sh on the laptop ONLY (the app rejects non-aarch64).
#
# --bundle: ALSO write a pair ZIP for a64-glibc-wsi; other selected variants still get only their flat ZIP.
#   The bundle id starts with "PanVK-MaliOpen-" on purpose: DriverPairs.isNonAdreno() only accepts ids matching ^PanVK-..., and only then does
#   the app set BL_OPEN_DRIVER=1 and count the open driver as able to draw (DeviceSupport.openDriverActive/canDraw). The android half
#   (display side) is a stock PanVK adrenotools driver from the --bundle zip; it is only used for display on non-system-Vulkan phones.
#
# Layout (flat, the shape LinuxVulkanDriverManager.installDriver() reads: first libvulkan_{panfrost,freedreno,radeon}*.so + meta.json):
#   libvulkan_panfrost.so  our libvulkan_mali.so under the NAME THE IMPORTER ALLOWS (isDriverLibrary). SONAME inside stays libvulkan_mali.so.
#   meta.json              kind=linux-vulkan-icd, glibc, minGlibc
#   icd.json               reference ICD manifest (relative library_path); the app writes its own with an absolute path
#   LICENSE, NOTICE-MESA.txt, VERSION, NEEDED.txt (readelf NEEDED), SHA256SUMS, README.txt
set -euo pipefail
export LC_ALL=C TZ=UTC0
P=$(cd "$(dirname "$0")" && pwd); V=$(dirname "$P"); MESA=$V/../third_party/mesa
. "$P/pair-id.sh"
. "$P/package-variant.sh"
. "$P/android-elf.sh"
out=$P/dist
requested_out=$out
android_zip=
release_main=
release_android_sha=
while [[ ${1:-} = -o || ${1:-} = --bundle || ${1:-} = --release-main || ${1:-} = --android-sha256 ]]; do
   [ $# -ge 2 ] || { printf '%s requires a value\n' "$1" >&2; exit 2; }
   case $1 in
      -o) requested_out=$2; out=$(realpath -m "$2") ;;
      --bundle) android_zip=$(realpath "$2") ;;
      --release-main)
         [[ -z $release_main && $2 =~ ^[0-9a-f]{40}$ ]] ||
            { echo "--release-main requires one full main commit SHA" >&2; exit 2; }
         release_main=$2
         ;;
      --android-sha256)
         [[ -z $release_android_sha && $2 =~ ^[0-9a-f]{64}$ ]] ||
            { echo "--android-sha256 requires one full lowercase SHA-256" >&2; exit 2; }
         release_android_sha=$2
         ;;
   esac
   shift 2
done
# a64-glibc-wsi (Wayland + X11) is the shipping WSI variant: Steam's CEF/ANGLE client and GLX/zink are X11 clients of Xwayland.
# a64-glibc-wl (Wayland only) stays importable but cannot create an X11 surface (VK_KHR_xlib/xcb_surface absent).
variants=("$@")
if [ "${#variants[@]}" -eq 0 ]; then
   if [ -n "$release_main" ]; then variants=(a64-glibc-wsi)
   else variants=(a64-glibc a64-glibc-wsi); fi
fi
if [[ -n $release_android_sha && -z $release_main ]]; then
   echo "--android-sha256 requires --release-main" >&2; exit 2
fi
if [ -n "$release_main" ]; then
   . "$P/release-provenance.sh"
   if [[ -z $android_zip || -z $release_android_sha || ${#variants[@]} -ne 1 || ${variants[0]} != a64-glibc-wsi ]]; then
      echo "--release-main requires --bundle, --android-sha256 and only a64-glibc-wsi" >&2; exit 2
   fi
   openmali_release_snapshot_ok "$V/.." "$release_main" ||
      { echo "release requires clean checkout HEAD and origin/main matching the approved full SHA" >&2; exit 1; }
fi
modes=()
has_pair=false
for var in "${variants[@]}"; do
   mode=$(openmali_variant_mode "$var" "$android_zip") ||
      { printf 'unknown package variant: %s\n' "$var" >&2; exit 2; }
   modes+=("$mode")
   if [ "$mode" = pair ]; then has_pair=true; fi
done
if [ -n "$android_zip" ] && [ "$has_pair" = false ]; then
   echo "--bundle requires a64-glibc-wsi in selected variants" >&2
   exit 2
fi
epoch_ref=${release_main:-HEAD}
epoch=${SOURCE_DATE_EPOCH-$(git -C "$V" show -s --format=%ct "$epoch_ref" 2>/dev/null)}
if [[ ! $epoch =~ ^[0-9]+$ ]] ||
   ! date=$(date -u -d "@$epoch" +%Y%m%d) ||
   [[ ! $date =~ ^[0-9]{8}$ || $date > 21071231 ]]; then
   echo "set SOURCE_DATE_EPOCH to a valid nonnegative Unix timestamp (through 2107)" >&2
   exit 2
fi
# ZIP DOS timestamps start in 1980. Keep the requested release date in VERSION.
zip_epoch=$epoch
if [[ $date < 19800101 ]]; then zip_epoch=315532800; fi
if [ -n "$release_main" ]; then
   out_parent=$(realpath -m -- "$(dirname -- "$requested_out")")
   out=$out_parent/$(basename -- "$requested_out")
   [ ! -e "$out" ] && [ ! -L "$out" ] ||
      { echo "release output directory must not already exist" >&2; exit 1; }
   mkdir -p -- "$out_parent"
else
   mkdir -p "$out"
fi

write_zip() { # Run from the staging directory; pass regular files in fixed order.
   local archive=$1; shift
   chmod 0644 -- "$@"
   touch -d "@$zip_epoch" -- "$@"
   rm -f -- "$archive"
   zip -q -X -9 "$archive" "$@"
}

for index in "${!variants[@]}"; do
   var=${variants[index]}
   so=$V/out/$var/libvulkan_mali.so
   [ -f "$so" ] || { echo "missing $so (build: ../cross/build-cross.sh all / ../build.sh)"; exit 1; }
   case $var in native) arch=x86_64; test_only=true ;; *) arch=aarch64; test_only=false ;; esac
   if [ -n "$release_main" ]; then
      # Keep packaging scratch and publication on the same filesystem.
      w=$(mktemp -d -- "$out_parent/.openmali-release.XXXXXX")
      trap 'rm -rf -- "$w"' EXIT
      results=$w/results
      mkdir -- "$results"
   else
      w=$(mktemp -d); trap 'rm -rf "$w"' EXIT
      results=$out
   fi
   packed_so=$w/libvulkan_panfrost.so
   metadata_so=$so
   if [ -n "$release_main" ]; then
      release_hash=$(openmali_release_receipt_digest "$so.provenance" "$release_main") ||
         { echo "release receipt must bind one clean main commit and ICD SHA-256" >&2; exit 1; }
      # This uses the existing OFF-FLEET build check; no deployment or device access.
      if ! checked=$("$V/../tools/build-artefact.sh" --check --allow-branch 2>&1); then
         printf 'release build receipt check failed:\n%s\n' "$checked" >&2; exit 1
      fi
   fi
   cp "$so" "$packed_so"
   if [ -n "$release_main" ]; then
      openmali_release_staged_hash "$release_hash" "$packed_so" ||
         { echo "staged ICD bytes do not match the approved release receipt" >&2; exit 1; }
      receipt_now=$(openmali_release_receipt_digest "$so.provenance" "$release_main") ||
         { echo "release receipt invalid after staging" >&2; exit 1; }
      [ "$receipt_now" = "$release_hash" ] ||
         { echo "release receipt changed during staging" >&2; exit 1; }
      metadata_so=$packed_so
   fi
   if [ $arch = aarch64 ]; then
      readelf -h "$w/libvulkan_panfrost.so" | grep -q 'AArch64' || { echo "$var: not AArch64"; exit 1; }
      grep -aq 'libc.so.6' "$w/libvulkan_panfrost.so" || { echo "$var: no libc.so.6 string (importer would reject: not glibc)"; exit 1; }
   fi
   # highest GLIBC symbol version needed -> minGlibc
   minglibc=$(readelf -V "$metadata_so" 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sed 's/GLIBC_//' | sort -V | tail -1 || true)
   [ -n "$minglibc" ] || minglibc=2.38
   mesa_ver=$(cat "$MESA/VERSION" 2>/dev/null || echo unknown)
   if [ -n "$release_main" ]; then src_id=$release_main
   else src_id=$(cd "$V" && git rev-parse --short HEAD 2>/dev/null || echo nogit); fi
   cat > "$w/meta.json" <<J
{
  "schemaVersion": 1,
  "kind": "linux-vulkan-icd",
  "name": "Mali-open ($var)",
  "driverVersion": "own Vulkan 1.0 ICD 0.1.0 (Mesa $mesa_ver runtime, $src_id)",
  "libc": "glibc",
  "minGlibc": "$minglibc",
  "libraryName": "libvulkan_panfrost.so",
  "arch": "$arch",
  "variant": "$var",
  "testOnly": $test_only,
  "hwGenerations": ["v11 (G615/G715)", "v13 (G925)"]
}
J
   cat > "$w/icd.json" <<'J'
{"file_format_version":"1.0.1","ICD":{"library_path":"./libvulkan_panfrost.so","api_version":"1.3.0"}}
J
   echo "0.1.0 $date $var mesa-$mesa_ver $src_id" > "$w/VERSION"
   cat > "$w/LICENSE" <<'J'
MIT License

Copyright (c) 2026 the mali-open authors

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files
(the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge,
publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so,
subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE
FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
J
   {
      echo "This binary statically links parts of Mesa $mesa_ver (https://gitlab.freedesktop.org/mesa/mesa, tag mesa-$mesa_ver):"
      echo "the Vulkan runtime (vk_*), WSI, NIR, SPIR-V, the Panfrost/Bifrost compiler and lib. Mesa is MIT-licensed (and a few"
      echo "files under other permissive licences: see Mesa's docs/license.rst and licenses/). No PanVK driver code is linked."
      echo "Mesa copyright notices apply to those parts; the MIT text in LICENSE applies to them as well."
      echo
      echo "Corresponding Mesa licence text, docs/license.rst:"; echo
      cat "$MESA/docs/license.rst" 2>/dev/null || echo "(not available when packaged)"
      [ -f "$MESA/licenses/MIT" ] && { echo; echo "---- licenses/MIT ----"; cat "$MESA/licenses/MIT"; }
   } > "$w/NOTICE-MESA.txt"
   {
      echo "# readelf -d NEEDED (libs the guest rootfs must provide; none are bundled, the importer copies one .so only)"
      readelf -d "$metadata_so" | grep NEEDED
       echo; echo "# highest GLIBC symbol version: $minglibc"
   } > "$w/NEEDED.txt"
   cat > "$w/README.txt" <<J
Mali-open $var: own Vulkan ICD for Mali (Valhall v11 and 5th-gen v13 picked at runtime from the GPU id).
Import in DroidDeck/MediaDeck: Setup > GPU drivers > import Linux driver, pick this zip. Details: driver/vk/package/README.md.
Needs in the guest: $(readelf -d "$metadata_so" | grep -o 'Shared library: \[[^]]*\]' | sed 's/.*\[\(.*\)\]/\1/' | tr '\n' ' ')
J
   (cd "$w" && sha256sum $(ls | grep -v SHA256SUMS) > SHA256SUMS)
   name=mali-open-$var-$date.zip
   [ "$test_only" = true ] && name=mali-open-$var-TESTONLY-$date.zip
   (cd "$w" && write_zip "$results/$name" meta.json libvulkan_panfrost.so icd.json LICENSE NOTICE-MESA.txt VERSION NEEDED.txt README.txt SHA256SUMS)
   if [ -z "$release_main" ]; then
      echo "$out/$name  ($(du -h "$out/$name" | cut -f1); needs: $(readelf -d "$metadata_so" | grep -o 'Shared library: \[[^]]*\]' | sed 's/.*\[\(.*\)\]/\1/' | tr '\n' ' '))"
   fi
   if [ "${modes[index]}" = pair ]; then
      b=$w/bundle; mkdir -p "$b/android" "$b/linux"
      android_input=$android_zip
      if [ -n "$release_main" ]; then
         android_input=$w/android-input.zip
         openmali_release_stage_android_input "$release_android_sha" "$android_zip" "$android_input" ||
            { echo "Android bundle input does not match the approved SHA-256" >&2; exit 1; }
      fi
      unzip -q -j "$android_input" libvulkan_panfrost.so meta.json -d "$b/android"
      android_entries=$(unzip -Z1 "$android_input")
      if grep -qxF 'libdrm_full.so' <<<"$android_entries"; then
         unzip -q -j "$android_input" libdrm_full.so -d "$b/android"
      fi
      android_info=$(read_android_aarch64_elf "$b/android/libvulkan_panfrost.so" driver) ||
         { echo "$var: Android driver failed AArch64 ELF/dependency checks" >&2; exit 1; }
      if android_elf_needs_helper "$android_info" && [ ! -f "$b/android/libdrm_full.so" ]; then
         echo "$var: missing Android dependency libdrm_full.so in --bundle input" >&2
         exit 1
      fi
      if [ -f "$b/android/libdrm_full.so" ]; then
         read_android_aarch64_elf "$b/android/libdrm_full.so" helper >/dev/null ||
            { echo "$var: Android libdrm_full.so failed AArch64 ELF/dependency checks" >&2; exit 1; }
      fi
      cp "$w/libvulkan_panfrost.so" "$w/meta.json" "$w/icd.json" "$w/LICENSE" "$w/NOTICE-MESA.txt" "$w/VERSION" "$b/linux/"
      # Stock DroidDeck removes an installed non-Adreno pair on a tag match.
      # Keep different packages installed side by side, even on the same day.
      pair_id=$(openmali_pair_id "$b")
      tag=PanVK-MaliOpen-$pair_id
      cat > "$b/manifest.json" <<J
{"package":"PanVK-MaliOpen","version":"own ICD 0.1.0 ($var, $src_id, ${pair_id:0:8})","tag":"$tag","drivers":{"android":{"path":"android"},"linux":{"path":"linux"}}}
J
      (cd "$b" && sha256sum manifest.json android/* linux/* > SHA256SUMS)
       bn=mali-open-bundle-$var-$date-$pair_id.zip
      if [ -n "$release_main" ]; then
         (cd "$b" && write_zip "$results/$bn" manifest.json SHA256SUMS android/* linux/*)
         packed_hash=$(unzip -p "$results/$bn" linux/libvulkan_panfrost.so | sha256sum)
         flat_hash=$(unzip -p "$results/$name" libvulkan_panfrost.so | sha256sum)
         [[ ${packed_hash%% *} = "$release_hash" && ${flat_hash%% *} = "$release_hash" ]] ||
            { echo "archived ICD bytes do not match the approved release receipt" >&2; exit 1; }
         zip_hash=$(sha256sum <"$results/$bn")
         printf 'sourceCommit %s\nlinuxIcdSha256 %s\nandroidInputZipSha256 %s\npairZipSha256 %s\n' \
            "$release_main" "$release_hash" "$release_android_sha" "${zip_hash%% *}" >"$results/$bn.provenance"
         openmali_release_snapshot_ok "$V/.." "$release_main" &&
            [ "$(openmali_release_receipt_digest "$so.provenance" "$release_main")" = "$release_hash" ] ||
            { echo "release checkout or build receipt changed before output" >&2; exit 1; }
         openmali_release_staged_hash "$release_android_sha" "$android_input" ||
            { echo "staged Android input changed before output" >&2; exit 1; }
         openmali_release_publish_dir "$results" "$out" ||
            { echo "release output was not published; existing output was not overwritten" >&2; exit 1; }
         echo "$out/$name  (flat WSI archive)"
      else
         (cd "$b" && write_zip "$out/$bn" manifest.json SHA256SUMS android/* linux/*)
      fi
      echo "$out/$bn  (bundle, id $tag, android half from $(basename "$android_zip"))"
   fi
   rm -rf "$w"; trap - EXIT
done
