# SPDX-License-Identifier: MIT
"""Exercise the actual queue profiling emitter on the fake backend, never a phone."""

import os
from pathlib import Path
import re
import subprocess
import sys


ROW = re.compile(
    r"PROF/submit_wait calls=(\d+) kbase_fence_wait=\d+\.\d{2} "
    r"kb_fence_wait=\d+\.\d{2} kb_ms=\d+\.\d{3} memsync_ms=\d+\.\d{3} "
    r"wait_lock_ms=\d+\.\d{3} src=([0-9a-f]{16}):(\d+) mono_ns=(\d+)"
)


def run(out: Path, enabled: bool) -> str:
    env = dict(os.environ, MALI_BACKEND="fake", MALI_FAKE_GPU="v11", MALI_PRESENT_FENCE="0")
    env.pop("MALI_ASYNC_EXT_WAIT", None)
    env.pop("MALI_PROF", None)
    if enabled:
        env["MALI_PROF"] = "1"
    result = subprocess.run(
        [out / "t_queue", "--direct", out / "libvulkan_mali.so", "--only", "binary"],
        env=env, capture_output=True, text=True, timeout=30,
    )
    if result.returncode or '"test":"binary","chains":200,"ok":true' not in result.stdout:
        raise SystemExit(f"binary queue fixture failed (profiling={enabled}):\n{result.stdout}\n{result.stderr}")
    return result.stderr


def read_source(stderr: str) -> str:
    rows = []
    for line in stderr.splitlines():
        if line.startswith("PROF/submit_wait"):
            match = ROW.fullmatch(line)
            if not match:
                raise SystemExit(f"Malformed submit-wait sample: {line}")
            calls, nonce, ordinal, mono_ns = match.groups()
            rows.append((int(calls), nonce, int(ordinal), int(mono_ns)))
    if [row[0] for row in rows] != [200, 400]:
        raise SystemExit(f"Expected two cumulative submit-wait samples at 200 and 400, got {rows!r}")
    _, nonce, ordinal, t0 = rows[0]
    if int(nonce, 16) == 0 or ordinal != 1 or rows[1][1:3] != (nonce, ordinal):
        raise SystemExit("Invalid or changing source within a submit thread")
    if not 0 < t0 < rows[1][3]:
        raise SystemExit("Missing or non-increasing guest monotonic timestamp")
    return nonce


SUBMIT = re.compile(
    r"PROF/submit\(avg ms of (\d+)\): waits (\d+\.\d{3}) cmd_submit (\d+\.\d{3}) "
    r"host_sync (\d+\.\d{3}) cmd_build (\d+\.\d{3}) signal\+import (\d+\.\d{3})"
)


def check_totals(stderr: str, *, empty: bool = True) -> None:
    # Each binary chain submits three times. The draw fixture runs 200 frames.
    expected = (200, 400, 600) if empty else (200,)
    rows = [line for line in stderr.splitlines() if line.startswith("PROF/submit(")]
    matches = [SUBMIT.fullmatch(line) for line in rows]
    if len(matches) != len(expected) or not all(matches):
        raise SystemExit(f"Expected complete submit timing samples at {expected}, got {rows!r}")
    for count, match in zip(expected, matches):
        n, _, total, sync, build, _ = match.groups()
        if empty and (total, sync, build) != ("0.000", "0.000", "0.000"):
            raise SystemExit(f"Timing recorded for absent command stages: {match.group()}")
        # The three fields are printed independently to the nearest microsecond.
        if int(n) != count or abs(float(total) - float(sync) - float(build)) > 0.00101:
            raise SystemExit(f"Inconsistent submit timing: {match.group()}")


def check_draw(out: Path) -> None:
    env = dict(os.environ, MALI_BACKEND="fake", MALI_FAKE_GPU="v11", MALI_PROF="1")
    env.pop("MALI_SKIP_CASES", None)
    result = subprocess.run(
        [out / "t_vk_draw", "--direct", out / "libvulkan_mali.so", "--only", "triangle", "--loop", "200",
         "--spv-dir", Path(__file__).resolve().parents[1] / "shader"],
        env=env, capture_output=True, text=True, timeout=30,
    )
    if result.returncode or '"test":"triangle_loop","n":200,' not in result.stdout:
        raise SystemExit(f"Draw fixture failed: {result!r}")
    check_totals(result.stderr, empty=False)
    if "PROF/hw_submit submit_cs avg" not in result.stderr:
        raise SystemExit("Missing hardware-submit timing for the draw fixture")


if __name__ == "__main__":
    out = Path(sys.argv[1])
    quiet = run(out, False)
    if any(tag in quiet for tag in ("PROF/submit", "PROF/cmd_build", "PROF/hw_submit", "PROF/syncwait", "PROF/pixels")):
        raise SystemExit("Queue profiling emitted a sample with MALI_PROF unset")
    first = run(out, True)
    second = run(out, True)
    for result in (first, second):
        check_totals(result)
    if read_source(first) == read_source(second):
        raise SystemExit("Two independent profiling processes emitted the same source nonce")
    check_draw(out)
    print("ok    submit timing split, wait source cadence, process separation and opt-out")
