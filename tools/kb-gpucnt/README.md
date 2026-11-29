# kb-gpucnt (experimental)

Validated on a Mali-G615 phone: exit 0 and 289 samples per 58 s run.
GPU active, fragment, tiler, non-fragment, MCU, any-active, queue utilisations,
IRQ, pixels, tiles, fragment jobs, primitives and bus-byte counters were present.
Non-fragment, binning and main queue active counters were missing.
New raster, ZS, FPK, shader-thread, transaction-elimination and bus-stall
counters are queried where supported and reported in `CNT_MISSING` otherwise;
their availability and values have not yet been checked on the phone.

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
