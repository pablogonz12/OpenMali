# Mali-G925 MC11: Steam Big Picture menu smoke

- Date: 2026-12-06.
- Workload: offline Steam Big Picture in stock DroidDeck, using the installed driver; no game launched.
- Backend: session logs reported Mali-G925 MC11 (mali-own). Steam WebHelper was launched with GPU compositing disabled. The exact OpenMali source revision and full binary SHA-256 were not verified.
- Visual check: the menu reached the library shelf. Cover art and labels were intact in the checked capture.
- Overlay: 9.4 FPS in one settled-menu capture. This is a spot reading.
- Display layer: 10.0 updates/s over one 30-second sample; the sample began as the menu settled. Panel refresh was 120 Hz.
- Unique rendered Steam FPS: not measured. This run does not establish hardware-accelerated Steam performance or a driver speedup.
- Restore: session stopped and the phone returned to idle.
