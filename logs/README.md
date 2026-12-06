# OpenMali test summaries by GPU

Use `logs/<gpu>/YYYY-MM-DD-<scenario>.md`, with an extra run suffix if needed. Name the directory after the GPU reported by the tested driver, not after the phone or SoC. Keep the phone model and GPU variant (e.g. core count) in the entry. Do not copy evidence from one GPU family to another.

| GPU | Reviewed evidence |
| --- | --- |
| Mali-G610 | [2026-12-06 Steam Big Picture smoke](mali-g610/2026-12-06-steam-smoke.md) |
| Mali-G615 | [2026-12-05 Steam Big Picture smoke](mali-g615/2026-12-05-steam-smoke.md) |
| Mali-G925 | [2026-12-05 Steam Big Picture smoke](mali-g925/2026-12-05-steam-smoke.md) |
| Mali-G725 | No verified result in the reviewed runs. |

This public directory records **reviewed summaries**, not raw device, Steam, Android, or desktop logs. Archive raw evidence privately. Keep each run in a separate dated file so later runs don't overwrite evidence.

For each run, record the test ID and timezone, observed GPU model and test device alias, exact tested source and binary SHA-256 if known, driver/backend observed in the test process, scenario and relevant settings, visual verdict, workload and sample windows, measurement type, and restore status. Unknown fields stay unknown. A launch smoke is not a benchmark; layer updates, Steam HUD numbers, panel refresh and unique rendered FPS are separate. Never infer a performance gain without a matched baseline.

Do not publish serials, IP addresses, account identities or tokens, screenshots from personal sessions, raw logs, local filesystem paths, or proprietary data. Use a pull request and review the public files before merging. Do not copy all files from a device or host log directory.
