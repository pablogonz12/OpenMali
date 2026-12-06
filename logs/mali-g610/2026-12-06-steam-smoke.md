# Mali-G610 Steam Big Picture smoke — 2026-12-06

| Field | Observation |
| --- | --- |
| Run ID | `x4-1206-004813`, CET (UTC+01:00) |
| GPU | Mali-G610 MC6 |
| Test device | POCO X4, stock DroidDeck 0.7.11 |
| Tested build | `1702a75612` reported by the loaded OpenMali driver; exact full commit and binary SHA-256 were not recorded |
| Scenario | Steam Big Picture menu; no game launched; 47-second hold |
| GPU evidence | Gamescope selected Mali-G610 MC6 (`mali-own`). Steam's launch arguments included `-cef-disable-gpu-compositing`; hardware acceleration of Steam WebHelper was not verified. |
| Visual result | The inspected screenshot showed the Big Picture shelf with Megabonk selected and visible cover tiles. It was not a same-scene comparison to the earlier clipping run. |
| Measurement | No pacing trace, video, or matched FPS baseline. An on-screen HUD reading was visible but is not a valid FPS sample. |
| Verdict | `SHELF_OK` for opening the menu only, not a game compatibility or performance pass |
| Restore | Runner recorded restoration to idle, MaliBridge off, with no pending environment overrides |

For a performance claim, compare pinned builds in the same scene with the same Steam configuration, verify which backend WebHelper actually uses, inspect the captures, and record three matched 30-second samples. Do not count this smoke as testing current main.
