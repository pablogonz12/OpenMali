#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail
V=$(cd "$(dirname "$0")/.." && pwd)
KB=$V/../libkbase
OUT=${OUT:-$V/out/native}
mkdir -p "$OUT"
cc -std=gnu11 -D_GNU_SOURCE -O1 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
   -I"$V/src" -I"$KB/include" -I"$KB/src" -o "$OUT/t_probe_timestamp" "$V/tests/t_probe_timestamp.c" \
   "$V/src/mali_backend_kbase.c" "$V/src/mali_crc_fault.c" "$KB/src/"{ctx,bo,queue,sync,wait_worker,heap,draw,draw_v13,fb,backend_fake}.c \
   -pthread -Wl,--wrap=fstat,--wrap=kb_props,--wrap=kb_uapi_version,--wrap=ioctl
KB_FAKE_ARCH=11 timeout 30 "$OUT/t_probe_timestamp"
