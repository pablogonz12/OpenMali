# OpenMali test summaries by GPU

**Publish reviewed summaries, not raw logs.** This is the public log of GPU test results. Build each entry from an allowlist of technical fields, check it for personal or identifying data, and publish it by PR. Keep raw captures and any summary that cannot be safely anonymized off GitHub, including out of public branches, issues, and Actions artifacts.

Use `logs/<gpu>/YYYY-MM-DD-<scenario>.md`, with an extra run suffix if needed. Name the directory after the GPU reported by the tested driver, not after the phone or SoC. Keep the GPU variant (e.g. core count) in the entry. Record test-device details only in the private evidence. Do not copy evidence from one GPU family to another.

| GPU | Reviewed evidence |
| --- | --- |
| Mali-G610 | [2026-12-06 Steam Big Picture smoke](mali-g610/2026-12-06-steam-smoke.md) |
| Mali-G615 | [2026-12-05 Steam Big Picture smoke](mali-g615/2026-12-05-steam-smoke.md) |
| Mali-G925 | [2026-12-06 Steam Big Picture smoke](mali-g925/2026-12-06-steam-menu.md), [2026-12-05 Steam Big Picture smoke](mali-g925/2026-12-05-steam-smoke.md) |
| Mali-G725 | No verified result in the reviewed runs. |

This public directory records **reviewed summaries**, not raw device, Steam, Android, or desktop logs. Keep original evidence in the private workspace. Keep each public summary in a separate dated file so later runs don't overwrite evidence. Do not copy entire logs, log directories, or screenshot collections into this tree.

For each run, record the observed GPU model, exact tested source and binary SHA-256 if known, driver/backend observed in the test process, scenario and relevant settings, visual verdict, workload and sample windows, measurement type, and restore status. Unknown fields stay unknown. A launch smoke is not a benchmark; layer updates, Steam HUD numbers, panel refresh and unique rendered FPS are separate. Never infer a performance gain without a matched baseline.

Do not publish device identifiers or handset aliases, exact run times or timezones, hostnames, IP or MAC addresses, account names or IDs, tokens, personal library or usage details, screenshots from personal sessions, raw logs, local filesystem paths, or proprietary data. Keep private run IDs only in the local archive. Publish a date at day granularity and use a neutral public suffix when multiple runs need separate files. Use a pull request and review the public files before merging. Do not copy all files from a device or host log directory.
