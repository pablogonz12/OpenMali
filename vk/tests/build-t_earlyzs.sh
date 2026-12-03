#!/usr/bin/env bash
set -eu
V=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$V/out/native"
${CC:-cc} -std=c11 -Wall -Wextra -Werror "$V/tests/t_earlyzs.c" -o "$V/out/native/t_earlyzs"
timeout 120 "$V/out/native/t_earlyzs"
