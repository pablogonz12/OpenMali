#!/bin/bash
# SPDX-License-Identifier: MIT
# No driver, ELF, Android archive, loader, or device is used.
set -euo pipefail
export LC_ALL=C SOURCE_DATE_EPOCH=1704153600
P=$(cd "$(dirname "$0")" && pwd)
. "$P/package-variant.sh"

for v in native a64-glibc a64-glibc-wl a64-glibc-wsi; do
   [ "$(openmali_variant_mode "$v" "")" = flat ]
   expected=flat
   if [ "$v" = a64-glibc-wsi ]; then expected=pair; fi
   [ "$(openmali_variant_mode "$v" requested)" = "$expected" ]
done
if openmali_variant_mode invalid requested; then exit 1; fi

# An existing marker path is sufficient for option parsing. No build fixture
# exists in this isolated directory, so no archive reader can be invoked.
w=$(mktemp -d)
trap 'rm -rf -- "$w"' EXIT
mkdir "$w/package"
cp "$P/build-zip.sh" "$P/pair-id.sh" "$P/package-variant.sh" "$P/android-elf.sh" "$w/package/"
touch "$w/bundle-marker"
build="$w/package/build-zip.sh"

require_preflight_error() {
   local reason=$1 rc=0
   shift
   bash "$build" -o "$w/dest" "$@" >"$w/log" 2>&1 || rc=$?
   [ "$rc" -eq 2 ]
   grep -Fx -- "$reason" "$w/log"
   [ ! -e "$w/dest" ]
}
require_preflight_error "unknown package variant: invalid" a64-glibc invalid
require_preflight_error "unknown package variant: invalid" --bundle "$w/bundle-marker" a64-glibc-wsi invalid
require_preflight_error "--bundle requires a64-glibc-wsi in selected variants" --bundle "$w/bundle-marker" a64-glibc-wl native

# A selected non-WSI variant must still reach its flat build when a WSI variant
# allows bundle mode, including the default variant selection.
require_selected_build() {
   local variant=$1 rc=0
   shift
   bash "$build" -o "$w/dest" "$@" >"$w/log" 2>&1 || rc=$?
   [ "$rc" -eq 1 ]
   grep -F -- "missing $w/out/$variant/libvulkan_mali.so (build:" "$w/log"
   [ -z "$(find "$w/dest" -mindepth 1 -print -quit)" ]
}
require_selected_build a64-glibc-wl --bundle "$w/bundle-marker" a64-glibc-wl a64-glibc-wsi
require_selected_build a64-glibc --bundle "$w/bundle-marker"
require_selected_build native native
echo "OK: only a64-glibc-wsi can emit a release pair; flat variants remain selected"
