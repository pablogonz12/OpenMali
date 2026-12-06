# Mali-G925 MC11 Steam Big Picture smoke — 2026-12-05

| Field | Observation |
| --- | --- |
| GPU | Mali-G925 MC11, as reported by Vulkan and selected by gamescope |
| Test software | Stock DroidDeck 0.7.11 |
| Tested source | `c622a925cd9940ff2cce4f1f9bed28e1f932883c` |
| Session driver | `mali-own`; staged artifact SHA-256 `7258416a241e94421a17309fe1e579bfb4ed141e93c761fa585b1cac1a774328` (local artifact matched receipt prefix) |
| Workload | Steam Big Picture menu; 105-second hold; no game launched |
| Visual result | The inspected screenshot showed the Big Picture shelf with cover tiles visible. Not a full-run artifact check. |
| Measurement | Menu smoke, not a benchmark. No matched unique rendered FPS samples; HUD is not a result. |
| Restore | Runner recorded idle, MaliBridge off, and no pending environment overrides. |

This is historical evidence for the tested build, not a claim about current main, gameplay compatibility, or driver speed.
