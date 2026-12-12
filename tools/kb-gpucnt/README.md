# kb-gpucnt (experimental)

Validated on one Mali-G615 phone using binary SHA-256 prefix `f225d59d2bfe`:
exit 0 and 289 samples in 58 s.
GPU active, fragment, tiler, non-fragment, MCU, any-active, queue utilisations,
IRQ, pixels, tiles, fragment jobs, primitives and bus-byte counters were present.
Non-fragment, binning and main queue active counters were missing.
The new counters all returned plausible values on that device: raster fine
quads 223 M/s, FPK-killed quads 2.1 M/s, early/late ZS ~25–57 k/s, fragment
threads 867 M/s, unchanged tiles killed 104 k/s of 813 k tiles/s; bus read/write
stall 15 M/325 M cycles/s, bus read/write 3.49 G/2.73 G bytes/s. Missing
counters are listed in `CNT_MISSING`. The newer summary and counter-width guard
have not yet been phone-validated.

32-bit counter backends are rejected: no maximum increment rate is available
to prove an acquisition interval cannot overflow. Other devices are unverified.
`test-smoke-parser.py` tests a versioned parser snapshot, not the external live
smoke harness.

Do not use its clock-shaped output as GPU frequency: it uses GPU active cycles.
Percent of wall time cannot be obtained from cycles and wall time alone without
an independent GPU frequency measurement. Sampler output semantics, precise
counter mapping and reader contention require verification before deployment.
Counters are GPU-global and can include activity from other processes; opening
a counter reader can interfere with other profilers or be refused while busy.
Cycle counter percentages are ratios to GPU active cycles, not wall-time
utilisation; parallel blocks can exceed 100%.

libGPUCounters is MIT licensed; vendored at commit
438edc2d42aa1d96e81c4a91875aa7d109544a0e; see third_party/libGPUCounters/LICENSE.md.
