# Measuring the driver: the uncapped protocol

Every performance number this repo publishes is a **render_fps** number from a workload that
has no vsync, no frame limiter and no panel pacing. A capped run measures the screen (or the
compositor's pacing), not the chip: once the producer is faster than the panel, a capped
number sits at `panel_hz` and cannot say how much headroom is left. So a capped sample is
not a slower sample, it is a different quantity and never counts as a result.

Two tests carry the two halves of the load, plus one app-shaped workload:

| workload | binary | what it stresses | default shape |
|---|---|---|---|
| `gpu-heavy` | `vk/tests/t_bench_gpu.c` | fill and ALU: fullscreen triangle, 12-octave value-noise fragment shader (48 `sin`/pixel) | 1920x1080, 1 sample, offscreen |
| `cpu-heavy` | `vk/tests/t_bench_cpu.c` | submission/validation/queue overhead: 50k tiny draws per frame, one dynamic UBO offset each, 64x64 target | 50k draws/frame |
| `app` | `bench/mdbench` (`--wsi headless`) | the app-shaped cube scene at a fixed size, still headless | 1920x1080, cube:8/64 |

Both C tests render into an **offscreen image**, never a surface or swapchain: there is no
presentation path to cap them, and they print `vsync=none` / `present_path=none` so a run
that accidentally grew one is visible. They are normal Vulkan loader clients (`dlopen`
`libvulkan.so.1`), so the ICD is whichever one `VK_DRIVER_FILES` / `VK_ICD_FILENAMES`
selects — the same guest ICD the lanes deploy. No environ or device selection is baked in.

## Protocol

1. Clear the diagnostic env first (`VKBRIDGE_STATS`, `VKBRIDGE_FRAME_TRACE`, `MALIDECK_KEEP_DIAG`);
   it cost 15.5 fps on a device run.
2. Use the lane's ICD and confirm `driverName` in `vulkaninfo --summary`; a vkBridge session
   silently measures the bridge instead of our driver.
3. Run `tools/bench/suite.sh --seconds 15 --reps 3 --panel-hz <hz> --out bench/suite.jsonl`.
   Every run has a fixed `--seconds` window and a frame counter; warmup frames are excluded.
4. Report the median of the reps per workload, keeping the rep count and `panel_hz` next to it.
   Do not clamp a `render_fps` above `panel_hz`; that is the expected uncapped result. (The
   README rule "fps > panel_hz + 2 is an instrument error" applies to `displayed_fps` only.)
5. Reject a run whose JSON has `valid:false` or a `present_path` other than `none`; fix the
   cause, never edit the number. A failed JSONL write makes the suite exit nonzero, even if later repetitions
   save successfully. Stdout can still contain a measurement whose requested file write failed.
6. Watch temperature: the suite records `temp_before_c`, `temp_after_c`, `cpu_idle_pct` and
   `gpu_busy_pct` (Mali sysfs when readable, otherwise `null`). A throttled second half is
   not the chip's steady state.

## The two metrics

* **`render_fps`** = frames the workload completed inside its measured window / wall seconds.
  It is producer-side, independent of any panel, and is the only performance metric here.
* **`displayed_fps`** = what the display actually showed, from SurfaceFlinger present
  timestamps or an on-screen HUD. It exists only when the workload has a presentation path,
  is a **separate field** in the JSON, and is never substituted for `render_fps` (or the
  reverse). The two tests above have no presentation path, so their records omit it.

Headroom is reported as

    headroom = render_fps / panel_hz

so `1.0` means exactly panel-rate with nothing to spare, and `3.0` means three times the supplied
`panel_hz` (for a 120 Hz panel, 360 fps of headroom) — the value is always relative to that rate, never to a
fixed one — and `< 1.0` is the only case where the panel is not the limit.
The suite emits `headroom` only when it was given `--panel-hz` (or `MALI_PANEL_HZ`); without a
panel rate the field is `null`, never guessed.

The CPU test also prints `cpu_ms_per_frame` (record + submit, excludes the fence wait),
`record_ms`, `submit_ms` and `bound` (`cpu` or `gpu`, from frame time vs CPU time). Read
`cpu_ms_per_frame` when judging draw-call overhead; `render_fps` alone can be GPU-limited on a
fast host even at 50k draws, and `bound` says which side won.
Both native probes check recording, submit, fence wait and reset results before emitting FPS.
Only fences with submitted work are drained; an unsuccessful wait or a 60-second timeout
aborts without reporting a throughput measurement.

## JSON line (`schema: mali-bench/1`)

One strict JSON line per run. Field order is fixed; absent or non-finite optional device
data is `null`. Valid measurements require positive finite FPS and elapsed seconds and
a positive integer frame count. A missing duration can still be derived from the frame
count and FPS; a supplied invalid duration is never replaced. Invalid numerical data
remains visible as a diagnostic row with `valid:false`, and the suite exits nonzero.
For custom `--app-cmd` producers reporting an explicit `seconds` value, the
frame count must agree with `render_fps × seconds` within the rounding intervals
set by those two decimal tokens. Keep accurate decimal digits, including trailing
zeros when the precision is known. Precision tokens are bounded to 128 characters
(excluding surrounding whitespace). Omitted windows are still derived and are not
treated as independent validation.

For built-in mdbench, `window_s` is the sum of the selected frame intervals used to calculate
FPS (`window_source: mdbench-frame-intervals`), not GPU completion time. `loop_duration_s` is
the original whole-loop duration, including warmup. Older mdbench binaries report no measured
duration; their suite receipt labels the approximate measured window
`estimated-from-frames-and-fps` instead of silently substituting whole-loop time.
An explicit failed or malformed mdbench `pass` flag remains an invalid diagnostic
receipt and makes the suite return nonzero even if the producer process returned success.

```json
{"schema":"mali-bench/1","ts":"2026-11-20T15:00:00+01:00","host":"cmf","workload":"gpu",
 "workload_class":"gpu","rep":1,"metric":"render_fps","render_fps":412.3,"frames":6184,
 "window_s":15.0,"cpu_idle_pct":8.4,"gpu_busy_pct":96.0,"temp_before_c":38.0,
 "temp_after_c":47.0,"panel_hz":120.0,"headroom":3.436,"resolution":"1920x1080",
 "samples":1,"draws_per_frame":null,"cpu_ms_per_frame":0.09,"bound":null,
 "present_path":"none","icd":"/usr/local/share/vulkan/icd.d/mali_icd.json",
 "driver":"mali-own","valid":true,"reason":null,"cmd":"...t_bench_gpu --seconds 15 ..."}
```

Custom `--app-cmd` producers must report `present_path=none` for offscreen measurements or
name the actual presentation path. Missing or unknown paths produce an invalid receipt and
a nonzero exit, even with `BENCH_ALLOW_PRESENTED=1`. `displayed_fps` is added only when a
presentation path is known and used. The optional sensor fields require one complete
decimal value in the source's known units. Auto-detected `gpu_busy_percent` is percent;
standard Linux thermal-zone temperatures are millidegrees Celsius. Set
`MALI_UTIL_UNIT=percent|permille` for `MALI_UTIL` or an otherwise ambiguous vendor counter,
and `MALI_TEMP_UNIT=celsius|millicelsius` for `MALI_TEMP_ZONE`. Missing, malformed,
out-of-range or unknown-unit samples are `null`; an incomplete utilization sampling
series is also `null`. These optional sensors do not determine FPS validity.
Utilization covers the process lifecycle, not GPU-active time alone.

## Building and where the numbers hold

`vk/build.sh` builds both tests for every target (`out/<target>/t_bench_gpu`, `t_bench_cpu`);
the `.spv` shaders are committed under `vk/shader/`. On a host without a Mali device they run
against the host ICD (RADV/lavapipe) to prove the workload, the schema and the harness; those
numbers describe the host GPU, not a phone.

Only a device run can confirm the real thing: GPU busy counters and DVFS/throttling from kbase,
the `/sys/class/misc/mali0` layout that actually exists on that ROM, per-draw cost through the
guest ICD (our real `mali_cmd`/`mali_cs_emit` path), and whether the two workloads really split
the chip's limits instead of both hitting the same wall. Treat host numbers as a smoke test,
never as a phone result.
