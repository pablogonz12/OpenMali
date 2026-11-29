#!/bin/sh
set -eu
d=$(mktemp -d "${TMPDIR:-/tmp}/recfps-test.XXXXXX")
trap 'rm -f "$d/rec.mp4" "$d/run.json"; rmdir "$d"' EXIT
ffmpeg -v error -f lavfi -i 'testsrc=size=64x64:rate=10:duration=2' \
    -c:v mpeg4 -y "$d/rec.mp4"
printf '%s\n' '{"env":["MALI_TEST=1"]}' > "$d/run.json"
"$(dirname "$0")/recfps" "$d" | python3 -I -c '
import json, sys
r = json.load(sys.stdin)
assert r["frames"] == 20 and abs(r["duration_s"] - 1.9) < 1e-6
assert abs(r["displayed_fps"] - 10) < 1e-6
assert all(abs(r[k] - 100) < 1e-6 for k in ("p50_ms", "p95_ms", "p99_ms"))
assert r["intervals_over_2x_median"] == 0 and r["env"] == ["MALI_TEST=1"]
print("recfps synthetic: OK")
'
