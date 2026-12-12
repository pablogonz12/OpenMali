#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Snapshot of the smoke-gpuclk output parser; the live harness is external."""
import re


def parse_output(text, exit_code):
    result = {"min_mhz": None, "median_mhz": None, "p90_mhz": None, "max_mhz": None,
              "idle_share": None, "count": None, "exit_code": exit_code, "error": None}
    match = re.search(r"^# summary count=(\d+) min_mhz=([\d.]+) median_mhz=([\d.]+) "
                      r"p90_mhz=([\d.]+) max_mhz=([\d.]+) idle_share=([\d.]+)$", text, re.M)
    if match:
        result.update(count=int(match[1]), min_mhz=float(match[2]), median_mhz=float(match[3]),
                      p90_mhz=float(match[4]), max_mhz=float(match[5]), idle_share=float(match[6]))
    if exit_code != 0:
        result["error"] = "sampler exit %s: %s" % (exit_code, text[-500:].strip())
    elif not match or not result["count"]:
        result["error"] = "sampler returned no valid intervals or summary"
    return result
