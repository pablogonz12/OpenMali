#!/bin/bash
# SPDX-License-Identifier: MIT
# Uncapped, balanced benchmark suite: one GPU-heavy workload, one CPU-heavy workload and one
# named app workload, all with no vsync and no frame limiter. Every run writes one JSON line
# (schema mali-bench/1) with metric "render_fps" and, separately, displayed_fps only when a
# presentation path exists.
#
#   tools/bench/suite.sh [--seconds N] [--reps N] [--workloads gpu,cpu,app]
#                        [--out FILE] [--bin-dir DIR] [--spv-dir DIR] [--icd FILE]
#                        [--panel-hz N] [--app-cmd CMD] [--app-name NAME] [--json-only]
#
# Defaults: 15 s per run, one rep, workloads gpu,cpu,app, stdout plus the --out file.
# The tests are normal Vulkan clients: the ICD is whatever --icd sets (it is exported as
# VK_DRIVER_FILES/VK_ICD_FILENAMES), otherwise the environment's own ICD is used.
#
# Env: GPU_SIZE=1920x1080 GPU_SAMPLES=1 GPU_LAYERS=1 CPU_DRAWS=50000 APP_CMD=... APP_NAME=...
#      MALI_PANEL_HZ=120 MALI_UTIL=<file> MALI_TEMP_ZONE=<dir or temp file>
#      MALI_UTIL_UNIT=percent|permille MALI_TEMP_UNIT=celsius|millicelsius (manual sensors).
#      BENCH_BIN_DIR=... BENCH_DRIVER=... BENCH_DISPLAYED_FPS=... BENCH_ALLOW_PRESENTED=0
# Mali sysfs is read when present; otherwise gpu_busy_pct / temp are null (printed as n/a).
set -uo pipefail

D=$(cd "$(dirname "$0")/../.." && pwd)
SECS=15
REPS=1
WORKLOADS=gpu,cpu,app
OUT=
BIN_DIR=${BENCH_BIN_DIR:-$D/vk/out/${MALI_TARGET:-native}}
SPV_DIR=$D/vk/shader
ICD=
PANEL_HZ=${MALI_PANEL_HZ:-}
APP_CMD=${APP_CMD:-}
APP_NAME=${APP_NAME:-app}
JSON_ONLY=0

usage() {
   sed -n '3,20p' "$0" | sed 's/^# \{0,1\}//'
   exit 2
}

while [ $# -gt 0 ]; do
   case $1 in
      --seconds) SECS=${2:?}; shift 2 ;;
      --reps) REPS=${2:?}; shift 2 ;;
      --workloads) WORKLOADS=${2:?}; shift 2 ;;
      --out) OUT=${2:?}; shift 2 ;;
      --bin-dir) BIN_DIR=${2:?}; shift 2 ;;
      --spv-dir) SPV_DIR=${2:?}; shift 2 ;;
      --icd) ICD=${2:?}; shift 2 ;;
      --panel-hz) PANEL_HZ=${2:?}; shift 2 ;;
      --app-cmd) APP_CMD=${2:?}; shift 2 ;;
      --app-name) APP_NAME=${2:?}; shift 2 ;;
      --json-only) JSON_ONLY=1; shift ;;
      -h|--help) usage ;;
      *) echo "unknown argument: $1" >&2; usage ;;
   esac
done

case $SECS in ''|*[!0-9]*) echo "--seconds must be an integer" >&2; exit 2 ;; esac
case $REPS in ''|*[!0-9]*) echo "--reps must be an integer" >&2; exit 2 ;; esac
[ "$SECS" -ge 1 ] && [ "$REPS" -ge 1 ] || { echo "--seconds and --reps must be >= 1" >&2; exit 2; }

if [ -n "${ICD:-}" ]; then
   [ -f "$ICD" ] || { echo "no ICD manifest at $ICD" >&2; exit 2; }
   export VK_DRIVER_FILES=$ICD VK_ICD_FILENAMES=$ICD
fi
export VK_LOADER_LAYERS_DISABLE=${VK_LOADER_LAYERS_DISABLE:-~all~}

TMP=$(mktemp -d "${TMPDIR:-/tmp}/bench-suite.XXXXXX") || exit 1
trap 'rm -rf "$TMP"' EXIT

# ---------------------------------------------------------------- Mali sysfs (absent or unproven = null)
UTIL_FILE=
UTIL_UNIT=
find_util() {
   local c
   if [ -n "${MALI_UTIL:-}" ]; then
      UTIL_FILE=$MALI_UTIL
      UTIL_UNIT=${MALI_UTIL_UNIT:-}
      return
   fi
   for c in /sys/class/misc/mali0/device/gpu_busy_percent /sys/class/devfreq/*/gpu_busy_percent; do
      [ -r "$c" ] && { UTIL_FILE=$c; UTIL_UNIT=percent; return; }
   done
   # The vendor attributes do not identify their units in the path.
   [ -n "${MALI_UTIL_UNIT:-}" ] || return 0
   for c in /sys/class/misc/mali0/device/utilisation /sys/class/misc/mali0/device/gpu_busy \
            /sys/kernel/debug/mali0/utilisation; do
      [ -r "$c" ] && { UTIL_FILE=$c; UTIL_UNIT=$MALI_UTIL_UNIT; return; }
   done
}
find_util

TEMP_FILE=
TEMP_UNIT=
find_temp() {
   local z t
   if [ -n "${MALI_TEMP_ZONE:-}" ]; then
      if [ -d "$MALI_TEMP_ZONE" ]; then TEMP_FILE=$MALI_TEMP_ZONE/temp; else TEMP_FILE=$MALI_TEMP_ZONE; fi
      TEMP_UNIT=${MALI_TEMP_UNIT:-}
      return
   fi
   for z in /sys/class/thermal/thermal_zone*; do
      [ -r "$z/temp" ] || continue
      t=$(cat "$z/type" 2>/dev/null)
      case $t in *gpu*|*GPU*|*soc*|*SOC*|*mtktsgpu*)
         TEMP_FILE=$z/temp; TEMP_UNIT=millicelsius; return ;;
      esac
   done
}
find_temp

read_sensor_scalar() {
   local file=$1 unit=$2 kind=$3
   [ -n "$file" ] && [ -f "$file" ] && [ -r "$file" ] || return 1
   case "$kind:$unit" in
      util:percent|util:permille|temp:celsius|temp:millicelsius) ;;
      *) return 1 ;;
   esac
   # Read enough to detect an overlong line or a second line. Do not strip
   # punctuation or guess a unit from the value's magnitude.
   LC_ALL=C head -c 130 -- "$file" 2>/dev/null |
      LC_ALL=C awk -v kind="$kind" -v unit="$unit" '
         NR == 1 { raw = $0 }
         END {
            if (NR != 1 || length(raw) > 128 ||
                raw !~ /^[[:space:]]*[+-]?([0-9]+([.][0-9]*)?|[.][0-9]+)[[:space:]]*$/) exit 1
            v = raw + 0
            if (unit == "permille") v /= 10
            if (unit == "millicelsius") v /= 1000
            if (kind == "util") {
               if (v < 0 || v > 100) exit 1
               printf "%.6f\n", v
            } else {
               if (v < -40 || v > 200) exit 1
               printf "%.1f\n", v
            }
         }'
}

read_util() { read_sensor_scalar "$UTIL_FILE" "$UTIL_UNIT" util; }
read_temp() { read_sensor_scalar "$TEMP_FILE" "$TEMP_UNIT" temp; }

cpu_idle_total() { # "idle jiffies" and "total jiffies"
   awk '/^cpu / { idle=$5+$6; total=0; for (i=2;i<=NF;i++) total+=$i; print idle, total; exit }' /proc/stat
}

host_name() {
   if [ -n "${BENCH_HOST:-}" ]; then echo "$BENCH_HOST"; return; fi
   if [ -r /proc/device-tree/model ]; then tr -d '\0' </proc/device-tree/model; return; fi
   hostname 2>/dev/null || echo unknown
}

# ---------------------------------------------------------------- one run
# run_one <workload> <class> <rep> <cmd...>
run_one() {
   local wl=$1 class=$2 rep=$3; shift 3
   local log=$TMP/run.log util=$TMP/util.txt temp_b temp_a idle0_t= idle0_tot= idle1_t= idle1_tot=
   : >"$util"
   temp_b=$(read_temp)
   read -r idle0_t idle0_tot < <(cpu_idle_total)

   [ "$JSON_ONLY" = 1 ] || printf '%s: %s (%s s) ... ' "$wl" "$*" "$SECS" >&2
   rm -f "$TMP/stop"
   (
      while [ ! -e "$TMP/stop" ]; do
         if u=$(read_util); then
            printf '%s\n' "$u" >>"$util"
         else
            printf '%s\n' invalid >>"$util"
         fi
         sleep 0.2
      done
   ) &
   local sampler=$!
   "$@" >"$log" 2>&1
   local rc=$?
   : >"$TMP/stop"
   wait "$sampler" 2>/dev/null
   temp_a=$(read_temp)
   read -r idle1_t idle1_tot < <(cpu_idle_total)

   local render_fps frames window_s resolution samples draws cpu_ms present bound
   kv() { sed -n "s/^$1=//p" "$log" | tail -1; }
   render_fps=$(kv render_fps)
   frames=$(kv frames)
   window_s=$(kv seconds)
   resolution=$(kv resolution)
   samples=$(kv samples)
   draws=$(kv draws_per_frame)
   cpu_ms=$(kv cpu_ms_per_frame)
   present=$(kv present_path)
   bound=$(kv bound)

   # The built-in mdbench call is explicitly started headless; an external
   # app is not assumed to be uncapped when it does not report its path.
   present=${present#"${present%%[![:space:]]*}"}
   present=${present%"${present##*[![:space:]]}"}
   if [ -z "$present" ]; then
      if [ "$class" = app ] && [ "${APP_HEADLESS:-0}" != 1 ]; then present=unknown; else present=none; fi
   fi
   if [ "${present,,}" = unknown ]; then present=unknown; fi
   [ -n "$resolution" ] || resolution=$(kv resolution)

   local gpu_busy=null temp_bs=null temp_as=null
   if [ -s "$util" ]; then
      gpu_busy=$(LC_ALL=C awk '
         $0 == "invalid" { bad=1; next }
         { s+=$1; n++ }
         END { if (n && !bad) printf "%.1f", s/n; else print "null" }' "$util")
   fi
   [ -n "$temp_b" ] && temp_bs=$temp_b
   [ -n "$temp_a" ] && temp_as=$temp_a

   local idle=null
   if [ -n "${idle0_tot:-}" ] && [ -n "${idle1_tot:-}" ] && [ "$idle1_tot" -gt "$idle0_tot" ] 2>/dev/null; then
      idle=$(awk -v i0="$idle0_t" -v t0="$idle0_tot" -v i1="$idle1_t" -v t1="$idle1_tot" \
         'BEGIN { printf "%.1f", (i1-i0)*100.0/(t1-t0) }')
   fi

   local valid=true reason=
   if [ $rc -ne 0 ]; then valid=false; reason="exit-$rc"; fi
   if [ "$present" != none ] && [ "$present" != unknown ] && [ "${BENCH_ALLOW_PRESENTED:-0}" != 1 ]; then
      valid=false; reason=${reason:-presentation-path}
   fi

   local displayed=${BENCH_DISPLAYED_FPS:-}
   local icd_now=${VK_DRIVER_FILES:-${VK_ICD_FILENAMES:-default}}

   KV_SCHEMA=mali-bench/1 KV_HOST="$(host_name)" KV_WORKLOAD="$wl" KV_CLASS="$class" \
   KV_REP="$rep" KV_FPS="$render_fps" KV_FRAMES="$frames" KV_WINDOW="$window_s" \
   KV_APP_JSON="${APP_JSON:-}" \
   KV_IDLE="$idle" KV_GBUSY="$gpu_busy" KV_TB="$temp_bs" KV_TA="$temp_as" \
   KV_PANEL="${PANEL_HZ:-}" KV_RES="$resolution" KV_SAMPLES="$samples" \
   KV_DRAWS="$draws" KV_CPUMS="$cpu_ms" KV_BOUND="$bound" KV_DISPLAYED="$displayed" \
   KV_PRESENT="$present" KV_ICD="$icd_now" KV_DRIVER="${BENCH_DRIVER:-unknown}" \
   KV_VALID="$valid" KV_REASON="$reason" KV_CMD="$*" KV_JSON_ONLY="$JSON_ONLY" \
   python3 - "$OUT" <<'PY' || return 1
import json, math, os, sys
from decimal import Decimal, InvalidOperation, localcontext
out = sys.argv[1]
e = os.environ

def num(k, cast=float):
    try:
        value = cast(e.get(k, ""))
    except (ValueError, OverflowError):
        return None
    return value if cast is int or math.isfinite(value) else None

def positive(value):
    return value if value is not None and value > 0 else None

def ratio(numerator, denominator):
    if numerator is None or denominator is None:
        return None
    try:
        result = numerator / denominator
    except OverflowError:
        return None
    return result if math.isfinite(result) else None

def app_report():
    # The runner assigns this path to built-in mdbench only; custom producers
    # continue using the same key=value protocol.
    if e["KV_CLASS"] != "app" or not e["KV_APP_JSON"]:
        return None, None
    try:
        with open(e["KV_APP_JSON"], encoding="utf-8") as f:
            parsed = json.load(f)
        if not isinstance(parsed, dict):
            return None, None
        data = parsed.get("mdbench", parsed)
    except (OSError, ValueError):
        return None, None

    # Legacy data may omit this flag, but never let plausible metrics replace
    # an explicit failed/invalid producer verdict, even when stdout has FPS.
    status = parsed.get("pass", True)
    reason = ("mdbench-reported-failure" if status is False else
              "invalid-mdbench-status" if status is not True else None)
    return (data if isinstance(data, dict) and not e["KV_FPS"] else None), reason

def positive_json_number(value):
    try:
        if type(value) in (int, float) and math.isfinite(value):
            return positive(value)
    except OverflowError:
        pass
    return None

data, producer_reason = app_report()
resolution = e["KV_RES"] or None
loop_duration = window_source = None
if data is not None:
    fps_supplied = "fps" in data
    fps = positive_json_number(data.get("fps"))
    count = data.get("frames_measured")
    frames = positive(count) if type(count) is int else None
    loop_duration = positive_json_number(data.get("duration_s"))
    w, h = data.get("width"), data.get("height")
    if type(w) is int and type(h) is int and w > 0 and h > 0:
        resolution = f"{w}x{h}"
    if "measured_duration_s" in data:
        window = positive_json_number(data["measured_duration_s"])
        window_source = "mdbench-frame-intervals"
    else:
        # Legacy producer: duration_s includes warmup, so it is not the FPS
        # measurement interval. Estimate only from measured frames and FPS.
        window = positive(ratio(frames, fps))
        window_source = "estimated-from-frames-and-fps"
else:
    fps_supplied = bool(e["KV_FPS"])
    fps = positive(num("KV_FPS"))
    frames = positive(num("KV_FRAMES", int))
    window = positive(num("KV_WINDOW"))
    if not e["KV_WINDOW"]:
        inferred = positive(ratio(frames, fps))
        # Preserve the omitted-duration behavior; never replace a supplied bad window.
        window = (round(inferred, 3) or inferred) if inferred is not None else None

numeric_reason = None
if fps is None:
    numeric_reason = "invalid-render-fps" if fps_supplied else "no-render-fps"
elif frames is None:
    numeric_reason = "invalid-frame-count"
elif window is None:
    numeric_reason = "invalid-measurement-window"

def rounding_range(token):
    token = token.strip()
    if not token or len(token) > 128:
        raise ValueError("unusable producer precision")
    value = Decimal(token)
    if not value.is_finite() or value <= 0:
        raise ValueError("unusable producer value")
    last_digit = value.as_tuple().exponent
    if not -512 <= last_digit <= 512:
        raise ValueError("unusable producer precision")
    half_unit = Decimal((0, (5,), last_digit - 1))
    return max(Decimal(0), value - half_unit), value + half_unit

# A custom app can supply both a measured duration and FPS, but these must
# describe the same frame count. Use the original decimal tokens, not float
# display strings, and don't check a duration we inferred from the same FPS.
if numeric_reason is None and e["KV_CLASS"] == "app" and not e["KV_APP_JSON"] and e["KV_WINDOW"]:
    try:
        # A product of two 128-character decimals (and their half-units)
        # fits exactly in this context, with no arbitrary FPS tolerance.
        with localcontext() as ctx:
            ctx.prec = 272
            fps_lo, fps_hi = rounding_range(e["KV_FPS"])
            secs_lo, secs_hi = rounding_range(e["KV_WINDOW"])
            if not fps_lo * secs_lo <= frames <= fps_hi * secs_hi:
                numeric_reason = "frame-rate-window-mismatch"
    except (InvalidOperation, ValueError):
        numeric_reason = "invalid-measurement-precision"

presentation_reason = "unknown-presentation-path" if e["KV_PRESENT"] == "unknown" else None
diagnostic = e.get("KV_REASON") or producer_reason or numeric_reason or presentation_reason
panel = positive(num("KV_PANEL"))
headroom = ratio(fps, panel)
row = {
    "schema": e["KV_SCHEMA"],
    "ts": __import__("datetime").datetime.now().astimezone().isoformat(timespec="seconds"),
    "host": e["KV_HOST"],
    "workload": e["KV_WORKLOAD"],
    "workload_class": e["KV_CLASS"],
    "rep": int(e["KV_REP"]),
    "metric": "render_fps",
    "render_fps": fps,
    "frames": frames,
    "window_s": window,
    "cpu_idle_pct": num("KV_IDLE"),
    "gpu_busy_pct": None if e.get("KV_GBUSY") == "null" else num("KV_GBUSY"),
    "temp_before_c": None if e.get("KV_TB") == "null" else num("KV_TB"),
    "temp_after_c": None if e.get("KV_TA") == "null" else num("KV_TA"),
    "panel_hz": panel,
    "headroom": round(headroom, 3) if headroom is not None else None,
    "resolution": resolution,
    "samples": num("KV_SAMPLES", int),
    "draws_per_frame": num("KV_DRAWS", int),
    "cpu_ms_per_frame": num("KV_CPUMS"),
    "bound": e.get("KV_BOUND") or None,
    "present_path": e["KV_PRESENT"],
    "icd": e["KV_ICD"],
    "driver": e["KV_DRIVER"],
    "valid": e["KV_VALID"] == "true" and diagnostic is None,
    "reason": diagnostic,
    "cmd": e["KV_CMD"],
}
if window_source is not None:
    row["window_source"] = window_source
    row["loop_duration_s"] = loop_duration
# displayed_fps is a separate quantity and is emitted ONLY when a presentation path exists.
if e["KV_PRESENT"] not in ("none", "unknown") and e.get("KV_DISPLAYED"):
    row["displayed_fps"] = num("KV_DISPLAYED")
line = json.dumps(row, separators=(",", ":"), allow_nan=False)
print(line)
if out:
    with open(out, "a") as f:
        f.write(line + "\n")
if e["KV_JSON_ONLY"] != "1":
    def show(key):
        value = row[key]
        return "n/a" if value is None else value

    status = "ok" if row["valid"] else f"INVALID({row['reason']})"
    print(f"render_fps={show('render_fps')} frames={show('frames')} cpu_ms={show('cpu_ms_per_frame')} "
          f"gpu_busy={show('gpu_busy_pct')} temp={show('temp_before_c')}->{show('temp_after_c')} {status}", file=sys.stderr)
if producer_reason or numeric_reason or presentation_reason:
    sys.exit(1)
PY
}

gpu_cmd() {
   local w h s l
   w=${GPU_SIZE:-1920x1080}; w=${w%x*}; h=${GPU_SIZE:-1920x1080}; h=${h#*x}
   printf '%s\n' "$BIN_DIR/t_bench_gpu --seconds $SECS --width $w --height $h --samples ${GPU_SAMPLES:-1} --layers ${GPU_LAYERS:-1} --spv-dir $SPV_DIR"
}

cpu_cmd() {
   printf '%s\n' "$BIN_DIR/t_bench_cpu --seconds $SECS --draws ${CPU_DRAWS:-50000} --spv-dir $SPV_DIR"
}

app_cmd() {
   if [ -n "$APP_CMD" ]; then
      printf '%s\n' "$APP_CMD"
      return
   fi
   local bin=$D/bench/mdbench/out/mdbench-$([ "$(uname -m)" = aarch64 ] && echo aarch64 || echo native)
   printf '%s\n' "$bin --scene cube --layers ${APP_LAYERS:-8} --iters ${APP_ITERS:-64} --wsi headless --size ${APP_SIZE:-1920x1080} --seconds $SECS --json $APP_JSON --label $APP_NAME"
}

suite_rc=0
app_run=0
for wl in ${WORKLOADS//,/ }; do
   case $wl in
      gpu|gpu-heavy) class=gpu;   cmd=$(gpu_cmd) ;;
      cpu|cpu-heavy) class=cpu;   cmd=$(cpu_cmd) ;;
      app|app-heavy|$APP_NAME)
         class=app
         if [ -n "$APP_CMD" ]; then APP_HEADLESS=0; else APP_HEADLESS=1; fi ;;
      *) echo "unknown workload: $wl (gpu, cpu, app)" >&2; exit 2 ;;
   esac
   for rep in $(seq 1 "$REPS"); do
      APP_JSON=
      if [ "$class" = app ]; then
         if [ "$APP_HEADLESS" = 1 ]; then
            # Only the built-in mdbench writes here. A fresh path per call
            # prevents missing output from looking like a prior measurement.
            app_run=$((app_run + 1))
            APP_JSON=$TMP/app-$app_run.json
         fi
         cmd=$(app_cmd)
      fi
      set -- $cmd
      if [ "$class" != app ] || [ -z "$APP_CMD" ]; then
         [ -x "$1" ] || { echo "no benchmark binary: $1 (build it first: vk/build.sh, bench/mdbench/build.sh)" >&2; exit 2; }
      else
         command -v "$1" >/dev/null || [ -x "$1" ] || { echo "no app binary: $1" >&2; exit 2; }
      fi
      run_one "$wl" "$class" "$rep" "$@" || suite_rc=1
   done
done
exit "$suite_rc"
