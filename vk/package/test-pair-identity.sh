#!/bin/bash
# SPDX-License-Identifier: MIT
# Host-only: feed a verified a64-glibc-wsi ICD and a flat Android driver archive
# through the public package builder. Never load the synthetic test payloads.
set -euo pipefail
P=$(cd "$(dirname "$0")" && pwd)
[ $# -eq 2 ] || { echo "usage: $0 <glibc-wsi.so> <android.zip>" >&2; exit 2; }
so=$(realpath "$1")
android_zip=$(realpath "$2")
mkdir -p "$P/../out"
w=$(mktemp -d "$P/../out/pair-test.XXXXXX")
trap 'rm -rf "$w"' EXIT
export TMPDIR="$w/tmp"
mkdir -p "$TMPDIR" "$w/package" "$w/out/a64-glibc-wsi" "$w/android"
cp "$P/build-zip.sh" "$P/pair-id.sh" "$w/package/"
# Pin the wall date for the collision regression (and avoid a midnight flake).
mkdir "$w/bin"
printf '#!/bin/sh\nprintf "%%s\\n" 20261202\n' > "$w/bin/date"
chmod +x "$w/bin/date"
export PATH="$w/bin:$PATH"

build_tag() {
    local dest=$1 input=$2 files
    bash "$w/package/build-zip.sh" -o "$dest" --bundle "$input" a64-glibc-wsi >&2
    files=("$dest"/mali-open-bundle-*.zip)
    unzip -p "${files[0]}" manifest.json | jq -er .tag
}

staged="$w/out/a64-glibc-wsi/libvulkan_mali.so"
install -m 0644 "$so" "$staged"
first=$(build_tag "$w/first" "$android_zip")
printf 'different Linux payload\n' >> "$staged"
second=$(build_tag "$w/second" "$android_zip")
[ "$first" != "$second" ] || {
    echo "FAIL: distinct same-day Linux payloads share stock DroidDeck tag $first" >&2
    exit 1
}

cp "$so" "$staged"
unzip -q -j "$android_zip" meta.json -d "$w/android"
jq '.description = "different Android payload"' "$w/android/meta.json" > "$w/android/new.json"
mv "$w/android/new.json" "$w/android/meta.json"
install -m 0644 "$android_zip" "$w/changed.zip"
(cd "$w/android" && zip -q "$w/changed.zip" meta.json)
third=$(build_tag "$w/third" "$w/changed.zip")
[ "$first" != "$third" ] || { echo "FAIL: Android half did not change pair identity" >&2; exit 1; }
again=$(build_tag "$w/again" "$android_zip")
[ "$first" = "$again" ] || { echo "FAIL: pair identity changed for identical inputs" >&2; exit 1; }

for tag in "$first" "$second" "$third"; do
    # DriverPairs.isNonAdreno() and LinuxVulkanDriverManager.sanitizeId() in DroidDeck 0.7.11.
    [[ $tag =~ ^PanVK-[A-Za-z0-9]+(-[A-Za-z0-9]+)*$ && ${#tag} -le 64 ]] || {
        echo "FAIL: stock DroidDeck cannot preserve non-Adreno tag $tag" >&2
        exit 1
    }
done
for dest in first second third; do
    cp "$w/$dest"/mali-open-bundle-*.zip "$w/again/"
done
files=("$w"/again/mali-open-bundle-*.zip)
[ "${#files[@]}" -eq 3 ] || { echo "FAIL: distinct pairs share an output filename" >&2; exit 1; }
echo "OK: distinct pairs retain separate import IDs and filenames; rebuilding a pair keeps its ID"
