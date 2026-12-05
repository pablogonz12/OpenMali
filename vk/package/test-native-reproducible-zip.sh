#!/bin/bash
# SPDX-License-Identifier: MIT
# Exercise the CI-built native ICD; this is not a test of Android or DroidDeck.
set -euo pipefail
export LC_ALL=C SOURCE_DATE_EPOCH=1704153600 # 2024-01-02T00:00:00Z
P=$(cd "$(dirname "$0")" && pwd)
w=$(mktemp -d)
trap 'rm -rf -- "$w"' EXIT
name=mali-open-native-TESTONLY-20240102.zip

(umask 022; TZ=Pacific/Honolulu bash "$P/build-zip.sh" -o "$w/one" native)
(umask 077; TZ=Asia/Tokyo bash "$P/build-zip.sh" -o "$w/two" native)
cmp -- "$w/one/$name" "$w/two/$name"
sha256sum -- "$w/one/$name" "$w/two/$name"
unzip -p "$w/one/$name" meta.json | jq -e '.variant == "native" and .arch == "x86_64" and .testOnly == true' >/dev/null
unzip -p "$w/one/$name" libvulkan_panfrost.so | cmp - "$P/../out/native/libvulkan_mali.so"
bash "$P/verify-zip.sh" "$w/one/$name"
echo "OK: native TESTONLY ZIP is byte-identical across time zones and umasks, contains the just-built ICD, and verifies"
