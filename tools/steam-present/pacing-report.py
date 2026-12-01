#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate retained DroidDeck SurfaceFlinger layer-update evidence."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import re

MAX_SECONDS = 3600
MAX_HZ = 1000
MAX_FRAMES = MAX_SECONDS * MAX_HZ
MAX_BINS = 4096
MAX_FILE_BYTES = 1024 * 1024
# AOSP TimeStatsHelper::Histogram::insert lower_bound-buckets integer ms.
# The collector's vendor implementation must be checked before using this model.
# Source revision: frameworks/native cc71acd1976b58ae68eb38f32bd0716f49044d44.
BUCKETS_MS = (tuple(range(35)) + tuple(range(36, 51, 2))
              + tuple(range(54, 151, 4)) + tuple(range(200, 1001, 50)))
BUCKET_BOUNDS = {value: (0 if i == 0 else BUCKETS_MS[i - 1] + 1, value + 1)
                 for i, value in enumerate(BUCKETS_MS[:-1])}
MIN_POSSIBLE_COVERAGE = 0.99
MAX_POSSIBLE_COVERAGE = 1.01
FIELDS = ("seconds", "frames", "fpsOnScreen", "presentToPresentMs", "layers",
          "refreshRates")


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate key")
        result[key] = value
    return result


def read_object(directory, filename, reasons):
    try:
        with (directory / filename).open("rb") as stream:
            data = stream.read(MAX_FILE_BYTES + 1)
        if len(data) > MAX_FILE_BYTES:
            raise ValueError("oversized file")
        if filename == "pacing.json" and data.startswith(b"Resolved ADB serial:"):
            _, _, data = data.partition(b"\n")
        result = json.loads(data, object_pairs_hook=unique_object)
        if not isinstance(result, dict):
            raise ValueError("expected object")
        return result
    except (OSError, ValueError, RecursionError):
        reasons.append(f"unreadable_or_invalid:{filename}")
        return {}


def number(value, lower, upper):
    # Check bounds before isfinite, which converts large integers to floats.
    return type(value) in (int, float) and lower <= value <= upper


def raw_number(value):
    if type(value) is float and not math.isfinite(value):
        return str(value)
    return value if type(value) in (int, float, bool) else None


def raw_histogram(value):
    if not isinstance(value, dict):
        return raw_number(value)
    return {key: raw_number(count) for key, count in value.items()
            if re.fullmatch(r"-?[0-9]{1,9}(?:\.[0-9]{1,9})?", key)}


def histogram_stats(histogram, seconds, frames, reasons):
    if not isinstance(histogram, dict) or not 1 <= len(histogram) <= MAX_BINS:
        reasons.append("invalid_histogram")
        return {}
    count = weighted = lower = upper = 0
    for label, amount in histogram.items():
        if (not re.fullmatch(r"(?:0|[1-9][0-9]{0,6})", label)
                or int(label) not in BUCKET_BOUNDS
                or type(amount) is not int or not 1 <= amount <= MAX_FRAMES):
            reasons.append("invalid_histogram_bin")
            return {}
        count += amount
        weighted += int(label) * amount
        lo, hi = BUCKET_BOUNDS[int(label)]
        lower += lo * amount
        upper += hi * amount
    if count > MAX_FRAMES:
        reasons.append("too_many_histogram_intervals")
        return {}

    stats = {
        "histogram_interval_count": count,
        "histogram_weighted_seconds": weighted / 1000,
        "histogram_duration_bounds_seconds": [lower / 1000, upper / 1000],
    }
    if frames is not None and count not in (frames - 1, frames):
        reasons.append("histogram_frame_count_mismatch")
    if seconds is not None:
        window = seconds * 1000
        stats["weighted_coverage"] = weighted / window
        stats["coverage_bounds"] = [lower / window, upper / window]
        if upper < MIN_POSSIBLE_COVERAGE * window:
            reasons.append("insufficient_time_coverage")
        if lower > MAX_POSSIBLE_COVERAGE * window:
            reasons.append("histogram_exceeds_interval")
    return stats


def provenance(run, hold, serial, reasons):
    def token(value, pattern):
        if isinstance(value, str) and value != serial and re.fullmatch(pattern, value):
            return value
        return None

    phone = token(run.get("phone"), r"[a-z][a-z0-9_-]{0,23}")
    build = token(run.get("build_sha12"), r"[0-9a-f]{7,12}")
    stack = token(run.get("stack"), r"[a-z][a-z0-9_-]{0,23}")
    app = token(run.get("app"), r"(?=.{1,128}$)[A-Za-z][A-Za-z0-9_-]*(?:\.[A-Za-z][A-Za-z0-9_-]*)*")
    if not (phone and build and stack) or "app" not in run:
        reasons.append("missing_or_invalid_run_provenance")
    if phone is None or hold.get("phone") != phone:
        reasons.append("run_hold_phone_mismatch")

    scroll = run.get("scroll")
    legs_ok = scroll.get("legs_ok") if isinstance(scroll, dict) else None
    legs_planned = scroll.get("legs_planned") if isinstance(scroll, dict) else None
    return {
        "phone": phone,
        "build_sha12": build,
        "driver_commit": token(run.get("driver_commit"), r"[0-9a-f]{7,40}"),
        "scenario": {
            "stack": stack, "app": app,
            "scroll_legs_ok": raw_number(legs_ok),
            "scroll_legs_planned": raw_number(legs_planned),
        },
    }


def report(directory, hz=None, bucket_model=None):
    reasons = []
    pacing = read_object(directory, "pacing.json", reasons)
    run = read_object(directory, "run.json", reasons)
    hold = read_object(directory, "hold.json", reasons)

    layers = pacing.get("layers")
    layer_id = None
    if (isinstance(layers, list) and len(layers) == 1
            and isinstance(layers[0], str) and layers[0].strip()
            and len(layers[0]) <= 1024
            and all(c.isprintable() for c in layers[0])):
        layer_id = hashlib.sha256(layers[0].encode("utf-8")).hexdigest()
    else:
        reasons.append("expected_one_explicit_layer")

    for name, metadata in (("run", run), ("hold", hold)):
        snapshot = metadata.get("pacing")
        if not isinstance(snapshot, dict):
            reasons.append(f"missing_pacing_snapshot:{name}")
            continue
        # JSON spelling preserves the distinction between true and 1, even in bins.
        for key in FIELDS:
            if key not in snapshot or key not in pacing:
                reasons.append(f"missing_pacing_field:{name}:{key}")
                continue
            try:
                matches = (json.dumps(snapshot[key], sort_keys=True)
                           == json.dumps(pacing[key], sort_keys=True))
            except RecursionError:
                matches = False
            if not matches:
                reasons.append(f"pacing_snapshot_mismatch:{name}:{key}")

    if pacing.get("ok") is not True:
        reasons.append("capture_not_successful")
    seconds = pacing.get("seconds")
    frames = pacing.get("frames")
    reported = pacing.get("fpsOnScreen")
    histogram = pacing.get("presentToPresentMs")
    refresh = pacing.get("refreshRates")
    result = {
        "metric": "surfaceflinger_layer_update_proxy",
        "requires_visual_review": True,
        "layer_sha256": layer_id,
        **provenance(run, hold, pacing.get("deviceSerial"), reasons),
        "seconds": raw_number(seconds),
        "frames": raw_number(frames),
        "fpsOnScreen": raw_number(reported),
        "presentToPresentMs": raw_histogram(histogram),
        "recorded_refresh_rates_hz": (
            [raw_number(value) for value in refresh] if isinstance(refresh, list)
            else raw_number(refresh)
        ),
        "caller_panel_hz": raw_number(hz),
        "candidate_layer_updates_per_second": None,
        "histogram_interval_count": None,
        "histogram_weighted_seconds": None,
        "histogram_duration_bounds_seconds": None,
        "weighted_coverage": None,
        "coverage_bounds": None,
        "bucket_model": bucket_model,
        "coverage_interpretation": "compatible with the selected bucket model, not proof of complete capture",
        "render_verdict": run.get("verdict") if run.get("verdict") in ("SHELF_OK", "LIVE", "BLACK", "SHELF_BLACK", "GPU_FELL_BACK") else None,
        "restored": run.get("restored") is True,
    }
    if not number(seconds, 30, MAX_SECONDS):
        reasons.append("invalid_sampling_interval")
        seconds = None
    if type(frames) is not int or not 2 <= frames <= MAX_FRAMES:
        reasons.append("invalid_frame_count")
        frames = None
    if not number(reported, 0, MAX_HZ) or reported == 0:
        reasons.append("invalid_reported_fps")
        reported = None
    if (not isinstance(refresh, list) or not refresh
            or any(not number(value, 1, MAX_HZ) for value in refresh)):
        reasons.append("invalid_recorded_refresh_rates")
    if hz is not None and not number(hz, 1, MAX_HZ):
        reasons.append("invalid_caller_panel_hz")
        hz = None

    if run.get("verdict") not in ("SHELF_OK", "LIVE"):
        reasons.append("run_not_rendering_successfully")
    if run.get("restored") is not True:
        reasons.append("run_not_restored")
    if bucket_model != "aosp-ceil-ms":
        reasons.append("explicit_bucket_model_required")
    result.update(histogram_stats(histogram, seconds, frames, reasons))
    if seconds is not None and frames is not None:
        # Allow one boundary update and rounding of the 0.1 s / 0.1 fps fields.
        min_rate = (frames - 1) / (seconds + 0.05)
        max_rate = (frames + 1) / (seconds - 0.05)
        if reported is not None and not min_rate - 0.05 <= reported <= max_rate + 0.05:
            reasons.append("reported_fps_frame_count_mismatch")
        if hz is not None and min_rate > hz:
            reasons.append("frame_rate_exceeds_caller_panel_hz")
        if not reasons:
            result["candidate_layer_updates_per_second"] = frames / seconds
    result["valid"] = not reasons
    result["rejection_reasons"] = reasons
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hz", type=float, help="independently measured panel Hz for every input run")
    parser.add_argument("--bucket-model", choices=["aosp-ceil-ms"],
                        help="explicitly assume AOSP integer-ms ceiling histogram buckets")
    parser.add_argument("run_directory", type=Path, nargs="+")
    args = parser.parse_args()
    reports = [{"input_index": index, **report(directory, args.hz, args.bucket_model)}
               for index, directory in enumerate(args.run_directory, 1)]
    print(json.dumps(reports, allow_nan=False, indent=2))
    return 0 if all(item["valid"] for item in reports) else 1


if __name__ == "__main__":
    raise SystemExit(main())
