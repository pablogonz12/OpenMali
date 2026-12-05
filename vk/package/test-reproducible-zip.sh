#!/bin/bash
# SPDX-License-Identifier: MIT
# Run against a built a64-glibc-wsi ICD and a flat Android PanVK ZIP.
set -euo pipefail
P=$(cd "$(dirname "$0")" && pwd)
[ $# -eq 1 ] || { echo "usage: $0 <flat-panvk-android.zip>" >&2; exit 2; }
android_zip=$(realpath "$1")
w=$(mktemp -d "$P/../out/reproducible-zip.XXXXXX")
trap 'rm -rf "$w"' EXIT
export TMPDIR="$w/tmp" SOURCE_DATE_EPOCH=1704153600 # 2024-01-02T00:00:00Z
mkdir -p "$TMPDIR" "$w/android"

# Rewrap the same Android contents with different extraction times and modes.
unzip -q "$android_zip" -d "$w/android"
chmod 0600 "$w"/android/*
touch -d '2024-02-01T12:00:00Z' "$w"/android/*
(cd "$w/android" && zip -q "$w/first.zip" ./*)
chmod 0644 "$w"/android/*
touch -d '2025-03-01T19:00:00Z' "$w"/android/*
(cd "$w/android" && zip -q "$w/second.zip" ./*)

(umask 022; TZ=Pacific/Honolulu bash "$P/build-zip.sh" -o "$w/one" --bundle "$w/first.zip" a64-glibc-wsi)
(umask 077; TZ=Asia/Tokyo bash "$P/build-zip.sh" -o "$w/two" --bundle "$w/second.zip" a64-glibc-wsi)
for prefix in mali-open-a64-glibc-wsi mali-open-bundle-a64-glibc-wsi; do
   one=("$w"/one/"$prefix"-*.zip)
   two=("$w"/two/"$prefix"-*.zip)
   if [ "${one[0]##*/}" != "${two[0]##*/}" ] || ! cmp -s "${one[0]}" "${two[0]}"; then
      sha256sum "${one[0]}" "${two[0]}"
      echo "FAIL: identical inputs produced different $prefix ZIPs" >&2
      exit 1
   fi
   [[ ${one[0]##*/} == "$prefix"-20240102* ]] || { echo "FAIL: release date did not use SOURCE_DATE_EPOCH" >&2; exit 1; }
   bash "$P/verify-zip.sh" "${one[0]}"
done
echo "OK: flat and pair ZIPs are byte-identical across time zones, input ZIP timestamps and file modes"
