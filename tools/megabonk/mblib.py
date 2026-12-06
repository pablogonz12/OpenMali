#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Helpers for tools/megabonk/run.sh (pure functions, unit-tested in test_megabonk.py).

  mblib.py evidence <file> [--allow-unknown]   classify driver evidence; print the DRIVER-EVIDENCE line; exit 0 only for kind=ours
  mblib.py stats <pacing.json> <secs>   pacing diagnostics; estimates are not unique presented FPS
  mblib.py errors <log> [n]         first n DXVK/Vulkan device-creation error lines

Evidence file = lines of `key=value` (driver_pref, debug_pref, vkBridge, driverName, icd, env=K=V) plus any raw guest/DXVK log
text; "Found device: NAME (DRIVER VER)" lines from the DXVK log count as driverName evidence. Same classification as MediaDeck's
scripts/quick/driverinfo.py: ours | bridge | panvk | unknown | conflict. Only `ours` may report fps.
"""
import json, math, re, sys

ERR_RE = re.compile(r"(err:|error:|vkCreateDevice|VK_ERROR_|DXVK_MISSING|Failed to create|not supported|missing (required )?feature|"
                    r"Required feature|geometryShader|shaderCullDistance|robustBufferAccess|DEVICE_LOST|Segmentation fault|SIGSEGV)", re.I)


def kind_text(s):
    s = (s or "").lower()
    if not s:
        return None
    if re.search(r"bridge|droidbridge", s):
        return "bridge"
    if re.search(r"panvk|panfrost", s):
        return "panvk"
    if re.search(r"mali[-_]?open|maliopen|mali_icd", s):
        return "ours"
    return None


def parse_evidence(text):
    d = {"driver_pref": None, "debug_pref": None, "vkBridge": None, "icd": None, "driverNames": [], "env": []}
    for raw in text.splitlines():
        line = raw.strip()
        m = re.match(r"(driver_pref|debug_pref|vkBridge|icd)=(.*)$", line)
        if m:
            k, v = m.group(1), m.group(2).strip()
            d[k] = (v.lower() == "true") if k == "vkBridge" and v.lower() in ("true", "false") else (v or None)
            continue
        m = re.match(r"driverName\s*=\s*(.+)$", line)
        if m:
            d["driverNames"].append(m.group(1).strip())
            continue
        m = re.search(r"Found device:\s*(.+)$", line)      # DXVK log: "info:  Vulkan: Found device: <name> (<driver> <version>)"
        if m:
            d["driverNames"].append(m.group(1).strip())
            continue
        m = re.match(r"env=(.+)$", line)
        if m:
            d["env"].append(m.group(1).strip())
        for k in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES", "VK_ADD_DRIVER_FILES"):
            mm = re.search(k + r"=(\S+)", line)
            if mm and not d["icd"]:
                d["icd"] = mm.group(1).split(":")[0]
    return d


def pref_kind(s):
    s = (s or "").strip().lower()
    return {"ours": "ours", "bridge": "bridge", "panvk": "panvk"}.get(s)


def classify(d):
    """The driver pref is only the SELECTION: it can contradict the proof (conflict) but never prove `ours` alone.
    Proof = an OBSERVED driverName (vulkaninfo / DXVK "Found device") naming mali-open."""
    proof = {k for k in [kind_text(n) for n in d["driverNames"]] if k}
    pref = pref_kind(d["driver_pref"])
    cfg = kind_text(d["icd"])        # a CONFIGURED ICD path (env) is intent like the pref: it can contradict the proof, never prove
    votes = proof | ({pref} if pref else set()) | ({cfg} if cfg else set())
    if len(votes) > 1:
        kind = "conflict"
    elif proof:
        kind = proof.pop()
    elif {pref, cfg} & {"bridge", "panvk"}:
        kind = "bridge" if "bridge" in {pref, cfg} else "panvk"
    elif d["vkBridge"] is True and not d["icd"] and pref != "ours":
        kind = "bridge"
    else:
        kind = "unknown"
    if kind == "unknown" and "ours" in (pref, cfg):
        kind = "ours?"               # selected but unproven: the incompatibility guards below still apply
    if kind in ("ours", "ours?", "panvk") and d["vkBridge"] is True:
        kind = "conflict"            # vkBridge=true routes Vulkan through MaliBridge whatever the ICD says
    if kind in ("ours", "ours?") and d["debug_pref"] not in (None, "on", "true"):
        kind = "conflict"            # MediaDeck ignores the driver selection while Debug is off
    if kind == "ours?":
        kind = "unknown"
    return kind


def evidence_line(d, kind):
    return (f"DRIVER-EVIDENCE kind={kind} driver_pref={d['driver_pref']} debug={d['debug_pref']} vkBridge={d['vkBridge']} "
            f"icd={d['icd']} driverName={'; '.join(d['driverNames']) or None}")


def cmd_evidence(path, allow_unknown=False):
    text = open(path, errors="replace").read()
    d = parse_evidence(text)
    kind = classify(d)
    print(evidence_line(d, kind))
    if kind == "unknown" and allow_unknown and d["driver_pref"] == "ours":
        print("pre-launch: selection is ours, proof (driverName / DXVK Found device) comes after the launch")
        return 0
    if kind != "ours":
        print(f"REFUSED: driver evidence says {kind}, not ours; no fps will be reported (a number from MaliBridge/PanVK is not our driver's)")
        return 3
    return 0


def finite_nonnegative(value):
    # JSON booleans and numeric strings are not reported metric fields.
    if type(value) not in (int, float):
        return None
    try:
        value = float(value)
    except OverflowError:
        return None
    return value if math.isfinite(value) and value >= 0 else None


def interval_histogram(raw):
    """Reject the entire histogram rather than converting or dropping invalid buckets."""
    if type(raw) is not dict:
        return None
    h = {}
    total = 0
    for key, count in raw.items():
        if (type(key) is not str or not re.fullmatch(r"0|[1-9][0-9]{0,9}", key)
                or int(key) > 2**31 - 1 or type(count) is not int or count < 0):
            return None
        total += count
        if total > 2**63 - 1:
            return None
        h[int(key)] = count
    return h


def stats(pacing, secs):
    if type(pacing) is not dict or pacing.get("ok") is False:
        return None
    reported = finite_nonnegative(pacing.get("fpsOnScreen"))
    h = interval_histogram(pacing.get("presentToPresentMs", {}))
    histogram_rejected = h is None
    if histogram_rejected:
        h = {}
    n = sum(h.values())
    if not n and not reported:
        return None
    frames = pacing.get("frames")
    has_frames = type(frames) is int and frames > 0
    if histogram_rejected:
        # Keep independent collector cadence, but no derived pacing from a rejected receipt.
        count, basis = None, None
    else:
        count, basis = (frames, "reported frame counter") if has_frames else (n, "histogram interval count")
    count_for_rate = finite_nonnegative(count)
    requested = finite_nonnegative(secs)
    requested_estimate = count_for_rate / requested if count_for_rate and requested else None
    requested_estimate = finite_nonnegative(requested_estimate)
    acc, p99 = 0, None
    for ms in sorted(h):                      # 99th percentile interval (1 ms bins from SurfaceFlinger's histogram)
        acc += h[ms]
        if n and acc >= 0.99 * n:
            p99 = ms
            break
    fast = sum(c for ms, c in h.items() if ms <= 8)
    result = {"layer_fps_reported": reported, "requested_s": requested,
              "diagnostic_count": count, "diagnostic_count_basis": basis,
              "requested_fps_estimate": requested_estimate, "p99_ms": p99,
              "low1_fps": 1000.0 / max(p99, 1) if p99 is not None else None,
              "pct_le_8_3ms": 100.0 * fast / n if n else None}
    if histogram_rejected:
        result["histogram_rejected"] = True
    return result


def cmd_stats(path, secs):
    s = stats(json.load(open(path)), float(secs))
    if not s:
        print("NO-FRAMES: pacing recorded no frames of the game layer")
        return 4
    print("Unique presented FPS: not measured")
    if s["layer_fps_reported"] is not None:
        print(f"Collector-reported layer cadence: {s['layer_fps_reported']:.1f} fps")
    if s["requested_fps_estimate"] is not None:
        print(f"Unverified requested-window estimate: {s['requested_fps_estimate']:.1f} fps "
              f"({s['diagnostic_count']} {s['diagnostic_count_basis']} / {s['requested_s']:g} requested s)")
    if s.get("histogram_rejected"):
        print("Layer interval histogram rejected; no derived pacing metrics")
    if s["p99_ms"] is not None:
        print(f"Layer interval histogram: 1% low estimate {s['low1_fps']:.1f} fps "
              f"(p99 interval {s['p99_ms']} ms) | "
              f"intervals <= 8 ms {s['pct_le_8_3ms']:.1f} % (1 ms bins)")
    return 0


def first_errors(text, n=12):
    out = []
    for l in text.splitlines():
        if ERR_RE.search(l) and l.strip() not in out:
            out.append(l.strip())
        if len(out) >= n:
            break
    return out


def main(a):
    if len(a) >= 2 and a[0] == "evidence":
        return cmd_evidence(a[1], "--allow-unknown" in a[2:])
    if len(a) >= 3 and a[0] == "stats":
        return cmd_stats(a[1], a[2])
    if len(a) >= 2 and a[0] == "errors":
        for l in first_errors(open(a[1], errors="replace").read(), int(a[2]) if len(a) > 2 else 12):
            print("  " + l[:300])
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
