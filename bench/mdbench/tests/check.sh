#!/bin/bash
# SPDX-License-Identifier: MIT
# VULKAN_HEADERS may point to a standalone Vulkan-Headers include directory.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
${CC:-cc} -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
    -I"${VULKAN_HEADERS:-$here/../../third_party/mesa/include}" \
    "$here/tests/test_regressions.c" -ldl -lm -o "$tmp/test_regressions"
timeout 120 "$tmp/test_regressions"
