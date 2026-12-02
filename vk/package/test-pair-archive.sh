#!/bin/bash
# SPDX-License-Identifier: MIT
# Exercise build + verify using a built a64-glibc-wsi ICD and a flat Android
# PanVK ZIP whose Vulkan ELF needs the shipped libdrm_full.so.
set -euo pipefail
P=$(cd "$(dirname "$0")" && pwd)
[ $# -eq 1 ] || { echo "usage: $0 <flat-panvk-android.zip>" >&2; exit 2; }
android_zip=$(realpath "$1")
w=$(mktemp -d "$P/../out/pair-archive-test.XXXXXX")
trap 'rm -rf "$w"' EXIT
export TMPDIR="$w/tmp"
mkdir -p "$TMPDIR"

bash "$P/build-zip.sh" -o "$w/good" --bundle "$android_zip" a64-glibc-wsi
pair=("$w"/good/mali-open-bundle-*.zip)
unzip -p "$android_zip" libdrm_full.so > "$w/expected.so"
unzip -p "${pair[0]}" android/libdrm_full.so > "$w/actual.so" || {
   echo "FAIL: packager lost required Android libdrm_full.so" >&2
   exit 1
}
cmp "$w/expected.so" "$w/actual.so"
bash "$P/verify-zip.sh" "${pair[0]}"

cp "$android_zip" "$w/missing.zip"
zip -qd "$w/missing.zip" libdrm_full.so
if bash "$P/build-zip.sh" -o "$w/bad" --bundle "$w/missing.zip" a64-glibc-wsi > "$w/build.log" 2>&1 ||
   ! grep -Fq 'missing Android dependency libdrm_full.so' "$w/build.log"; then
   cat "$w/build.log" >&2
   echo "FAIL: builder did not reject the missing Android dependency" >&2
   exit 1
fi

cp "${pair[0]}" "$w/damaged.zip"
zip -qd "$w/damaged.zip" android/libdrm_full.so
if bash "$P/verify-zip.sh" "$w/damaged.zip" > "$w/verify.log" 2>&1 ||
   ! grep -Fq 'missing Android dependency libdrm_full.so' "$w/verify.log"; then
   cat "$w/verify.log" >&2
   echo "FAIL: verifier did not reject the missing Android dependency" >&2
   exit 1
fi
cp "${pair[0]}" "$w/tampered.zip"
mkdir "$w/android"
unzip -p "${pair[0]}" android/meta.json | jq '.description = "tampered"' > "$w/android/meta.json"
(cd "$w" && zip -q tampered.zip android/meta.json)
if bash "$P/verify-zip.sh" "$w/tampered.zip" > "$w/tampered.log" 2>&1 ||
   ! grep -Fxq 'FAIL  pair SHA256SUMS' "$w/tampered.log"; then
   cat "$w/tampered.log" >&2
   echo "FAIL: verifier did not reject changed metadata" >&2
   exit 1
fi
echo "OK: Android dependency preserved byte for byte; missing helper and changed metadata rejected"
