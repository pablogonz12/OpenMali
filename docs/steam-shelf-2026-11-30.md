# Steam shelf evidence — 30 November 2026

Actual Steam shelves were observed on X8, CMF and X4 with stock DroidDeck,
our driver and MaliBridge off. Still images are not proof of no flicker;
physical, glitch-free 120 fps is not established on any device.

## Matched recorder trials

![Twelve recorder packet rates, by trial](steam-shelf-recorder.svg)

The [CSV](steam-shelf-recorder.csv) contains each trial and its run label,
packet count and observed presentation timestamp (PTS) span. Regenerate the
SVG with `python3 docs/steam-shelf-chart.py`; no plotting package is needed.
Rates are `(packets - 1) / (last PTS - first PTS)`, shown to three decimals.
They count recorder packets, potentially including HUD-only updates; they
are **not** content animation, SurfaceFlinger layer presentation, or
physical panel fps. Recorder rate is not known to be uncapped at high refresh.

ON means `MALI_ASYNC_EXT_WAIT=1`; OFF means the variable was absent, not set
to zero. Trials were interleaved ON/OFF three times per device. CMF ON is
**unstable**: 34.434, 43.145 and 45.373; the first differs by over 20% of
the median, so no median is reported for that arm. The X4 has no matched
series here; do not infer one from its separate diagnostic below.

All 12 runs returned `SHELF_OK` and `restored=true`. Common effective session
environment: `DD_STEAM_SOFT_COMPOSITING=0`, `DD_STEAM_GPU_COMPOSITING=1`,
`DD_CLIENT_CPUS=4-7`, `MALI_PRELOAD_INTERSECT=1`, and a dev ICD selecting
the build below. X8 additionally reported `DD_DRM_STANDIN=/dev/mali0`.
The harness normalized the soft-compositing variable. Offline Steam and
bridge-off preferences were checked. Shelf screenshots showed art, text and
controls, but do not rule out temporal or localized defects.

The `restored=true` field reports the harness's teardown result; it is not an
independent observation of the phone's post-run state. For future runs,
verify restoration separately by comparing the before and after state:
the test session has ended, the original driver and bridge settings match,
no run-specific overrides remain queued, and any tracked temporary changes
are accounted for. If the receipt is not literal `true`, or that check is
missing or disagrees, record restoration as unverified. This distinction
does not change the recorded images or packet counts.

The integration build identifies as `013bb1c1e4`; its tree equals public
main commit `fd2d156e` at measurement time. Binary SHA-256:
`39e8e3d0345951344b164fb6d3dc35577426d64092d8e24970f9980565c45370`.
Run JSON `driver_commit` was empty for this dev-ICD route; the build identity
and tree equivalence are separate provenance, not a populated run field.
Each run used `--no-launch --hold 60 --sweep 1 --shots 30,55 --record 30`;
trials 2 and 3 in both arms also used `--pacing 30`, unlike trial 1.
The sweep's actual last input was 16.6–19.9 s, not a full 30 s of continuous
motion. This is a small, scenario-specific measurement, not a game benchmark.

## Separate SurfaceFlinger coverage diagnostic

![Coverage of the SurfaceFlinger samples; both X4 samples are rejected](steam-shelf-coverage.svg)

The [coverage CSV](steam-shelf-coverage.csv) and the same chart script
reproduce this figure.

These are ON-only motion pilots, not the matched recorder trials above.
`--hold 45 --scroll 33 --pacing 30 --shots 36,43 --record 30`, same
build and common environment, plus `MALI_ASYNC_EXT_WAIT=1`. Input calls
overlapped; their success does not prove continuous physical motion.
The target layer was `droiddeck_wayland_game`. Histogram duration is
`sum(interval_ms × count) / 1000`; coverage is that duration divided by
the reported elapsed sample. Requested duration was 30 s in every case.

| Phone | Run | Histogram duration | Requested / elapsed | Coverage of elapsed | Interpretation |
|---|---|---:|---:|---:|---|
| X8 | x8-1130-133908 | 28.936 s | 30 / 30.0 s | 96.5% | Diagnostic only |
| CMF | cmf-1130-134146 | 29.787 s | 30 / 30.1 s | 99.0% | Diagnostic only |
| X4 | x4-1130-133255 | 11.381 s | 30 / 30.0 s | 37.9% | **Reject** layer rate: incomplete span |
| X4 follow-up | x4-1130-135337 | 13.305 s | 30 / 30.1 s | 44.2% | **Reject** layer rate: incomplete span |

The X4 follow-up used `--hold 52 --scroll 36 --scroll-leg 4 --pacing 30
--shots 39,47 --gpu-proc 43 --record 49`, not the pilot's exact scenario.
It also returned `SHELF_OK`; one pilot still showed a transient black circle
of unknown cause. The follow-up's sampled stills did not show it. None of
these results establishes a glitch-free physical display. Histogram coverage
is a data-quality check, not a physical display measurement, and cannot be
compared to the recorder packet rates.
