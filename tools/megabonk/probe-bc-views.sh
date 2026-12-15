#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Reduced host probe for reviewed view-selection implementations.
# Exit 0 for no mismatch, 1 for mismatches, 2 for an unsupported source or fixture.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=${1:-"$here/../.."}
src="$root/vk/src"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Extract the assignment verbatim only from reviewed versions. A new
# representation requires a new probe, especially if it adds a second plane.
hash() { sha256sum "$src/$1" | cut -d' ' -f1; }
flags=()
core=$(hash mali_bc.c)
single=d6dca215485eb67b192972bbcc4ecd133e8e796f944a7bd58ddec467e9c6ba2c
case "$(hash mali_image.c):$(hash mali_bc.h)" in
   c69c79e84a4ecfca9e0ff6d43bdadddb354150f51bd6d8e6ab1745b9f4e11a48:812da9744eb4c610f9603c1db48f7cf2c46dc1ea93f7a9bdaf41eed94086943f)
      [[ $core == "$single" ]] || exit 2
      sed -n '/^ *v->vd.format = img->bc_lay.fmt->shadow;$/p' "$src/mali_image.c" > "$tmp/select.inc" ;;
   0cd1693a898db4d9dd31186dce46b967155b8344e9fc6caaaaf4ed405226b53d:ec6f48d18c558b4bfb03150bd772da87e35c5dcbe9220034ee0a7ccd19e704ae)
      [[ $core == "$single" ]] || exit 2
      sed -n '/const struct mali_bc_fmt \*base = img->bc_lay.fmt;/,/^ *? view->shadow : base->shadow;/p' \
         "$src/mali_image.c" > "$tmp/select.inc" ;;
   7596a647b52fc8b82cdc0b350ad8e5404e7dcb1cb5bb0f39bf18817b399df11c:25fb7a36c0740dcde26dc450e217693cdc1a7deb2750d9dc7a8507dd9767b586)
      [[ $core == 27780f45cf57346c9dee7a55e9e1cd99c4d9b8a1edf790e04ce36a276333d98e ]] || exit 2
      flags+=(-DDUAL_SHADOW)
      sed -n '/const struct mali_bc_fmt \*base = img->bc_lay.fmt;/,/v->vd.format = view .*base->shadow;/p' \
         "$src/mali_image.c" > "$tmp/select.inc"
      sed -n '/^requested_view_format(/,/^}/p' "$src/mali_image.c" > "$tmp/requested.inc"
      sed -n '/^   uint64_t va = img->va;$/,/^      va += img->bc_lay.shadow.size;$/p' \
         "$src/mali_image.c" > "$tmp/address.inc" ;;
   *) echo "Unsupported image selector or BC layout" >&2; exit 2 ;;
esac
test -s "$tmp/select.inc" || exit 2
timeout 120 "${CC:-cc}" -std=c11 "${flags[@]}" -O2 -Wall -Wextra -Werror -I"$tmp" -I"$src" \
   -I"${VULKAN_INCLUDE:-$root/third_party/mesa/include}" \
   "$here/probe-bc-views.c" "$src/mali_bc.c" -o "$tmp/probe" || exit 2
timeout 120 "$tmp/probe"
