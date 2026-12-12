# SPDX-License-Identifier: MIT
"""Require a complete per-pass pixel sequence and a matching test summary."""
import json
import sys
from pathlib import Path

CASES = {"stamp_each", "stamp_last", "stamp_full", "stamp_quadrant", "stamp_spaced"}


def check(name, lines):
    if name not in CASES:
        raise ValueError("unknown case")
    reports = []
    for line in lines:
        if not line.lstrip().startswith("{"):
            continue
        row = json.loads(line)
        if not isinstance(row, dict) or "fail" in row or "skipped" in row:
            raise ValueError("failed or skipped observation")
        if "test" in row or "pass" in row:
            reports.append(row)

    indexes = [15] if name == "stamp_last" else list(range(16))
    expected = [dict(test="stamp_pixels", pass_index=i, bad_pixels=0) for i in indexes]
    expected.append(dict(test="stamp_result", case=name, edge=256 if name == "stamp_spaced" else 64,
                         copies=len(indexes), total_bad=0))
    expected.append({"pass": True})
    # Preserve the type distinction between JSON true and the number 1.
    if json.dumps(reports, sort_keys=True) != json.dumps(expected, sort_keys=True):
        raise ValueError("incorrect or incomplete stamp sequence")


def selftest():
    accepted = rejected = 0
    for name in sorted(CASES):
        indexes = [15] if name == "stamp_last" else list(range(16))
        rows = [json.dumps(dict(test="stamp_pixels", pass_index=i, bad_pixels=0)) for i in indexes]
        rows.append(json.dumps(dict(test="stamp_result", case=name, edge=256 if name == "stamp_spaced" else 64,
                                    copies=len(indexes), total_bad=0)))
        rows.append('{"pass":true}')
        check(name, rows)
        accepted += 1
        corrupt = [json.dumps(dict(test="stamp_pixels", pass_index=indexes[0], bad_pixels=3072))]
        for seq in (rows[-1:], rows[:-1], rows[1:], rows + rows, corrupt + rows[1:],
                    rows + ['{"fail":"bad"}'], rows[:-1] + ['{"pass":false}'],
                    rows[:-1] + ['{"pass":1}'], rows + ['{"skipped":"pixels"}']):
            try:
                check(name, seq)
            except ValueError:
                rejected += 1
            else:
                raise AssertionError(seq)
    print(f"Synthetic receipts accepted={accepted} invalid_rejected={rejected}")


if __name__ == "__main__":
    if sys.argv[1:] == ["--selftest"]:
        selftest()
    else:
        if len(sys.argv) != 3:
            raise SystemExit("usage: check_stamp_receipt.py CASE FILE")
        check(sys.argv[1], Path(sys.argv[2]).read_text().splitlines())
        print("Complete pixel sequence. Verify device identity and original exit status separately.")
