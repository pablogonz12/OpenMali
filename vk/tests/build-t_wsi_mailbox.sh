#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cc -std=c11 -O2 -Wall -Wextra -Werror -I"$here/../../third_party/mesa/include" "$here/t_wsi_mailbox.c" -o "$tmp/t"
"$tmp/t"
