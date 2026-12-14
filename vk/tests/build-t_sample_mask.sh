#!/usr/bin/env bash
set -eu
V=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$V/out/native"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -I"$V/../libkbase/include" \
   "$V/tests/t_sample_mask.c" "$V/../libkbase/src/draw.c" -o "$V/out/native/t_sample_mask"
timeout 120 "$V/out/native/t_sample_mask"
