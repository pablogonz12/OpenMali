#!/bin/bash
# SPDX-License-Identifier: MIT
# Optional host microbenchmark. Requires cc, Python, Vulkan headers and git.
set -euo pipefail
ROOT=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
OUT=${OUT:-$ROOT/bench/bo-registry/out}
BASELINE=${BASELINE:-1ab474efc5d1fd8d519c868e02bae1a754532419}
mkdir -p "$OUT"
python3 - "$ROOT" "$BASELINE" "$OUT" <<'PY'
import pathlib, subprocess, sys
root, baseline, out = sys.argv[1:]
source = subprocess.check_output(
    ["git", "-C", root, "show", baseline + ":vk/src/mali_backend_kbase.c"], text=True)
start = source.index("static bool\ntrack_bo(")
end = source.index("{", start) + 1
depth = 1
while depth:
    depth += (source[end] == "{") - (source[end] == "}")
    end += 1
helper = source[start:end].replace("track_bo(", "before_track_bo(", 1) + "\n"
pathlib.Path(out, "track_before.h").write_text(helper)
PY
# Keep source paths out of the binary's assertion strings. Both timed paths
# retain assertions, mutex locking and the same noinline wrapper boundary.
${CC:-cc} -std=gnu11 -D_GNU_SOURCE -O2 -ffunction-sections -fdata-sections \
   -ffile-prefix-map="$ROOT/"= ${CFLAGS:-} \
   -I"$OUT" -I"$ROOT/vk/src" -I"$ROOT/libkbase/include" -I"$ROOT/libkbase/src" \
   "$ROOT/bench/bo-registry/bench.c" -Wl,--gc-sections -lpthread \
   -o "$OUT/bench_registry" ${LDFLAGS:-}
timeout 120 "$OUT/bench_registry" > "$OUT/results.jsonl"
python3 - "$ROOT" "$BASELINE" "$OUT" <<'PY'
import hashlib, json, pathlib, subprocess, sys
root, baseline, out = map(pathlib.Path, sys.argv[1:])
files = {
    "binary": out / "bench_registry",
    "baseline_helper": out / "track_before.h",
    "candidate_backend": root / "vk/src/mali_backend_kbase.c",
    "benchmark_source": root / "bench/bo-registry/bench.c",
    "raw_pairs": out / "results.jsonl",
}
record = {
    "baseline_commit": str(baseline),
    "candidate_commit": subprocess.check_output(
        ["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip(),
    "sha256": {name: hashlib.sha256(path.read_bytes()).hexdigest()
               for name, path in files.items()},
    "default_flags": "-std=gnu11 -D_GNU_SOURCE -O2 -ffunction-sections -fdata-sections "
             "-ffile-prefix-map=SOURCE_ROOT/= -Wl,--gc-sections -lpthread",
}
(out / "metadata.json").write_text(json.dumps(record, indent=2) + "\n")
print("Wrote results.jsonl and metadata.json in", out)
PY
