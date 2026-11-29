# kb-gpucnt (experimental)

Not yet validated on Mali-G615. Do not use its
clock-shaped output as GPU frequency: it currently uses GPU active cycles.
Percent of wall time cannot be obtained from cycles and wall time alone without
an independent GPU frequency measurement. Sampler output semantics, precise
counter mapping and reader contention require verification before deployment.
Counters are GPU-global and can include activity from other processes; opening
a counter reader can interfere with other profilers or be refused while busy.
Cycle counter percentages are ratios to GPU active cycles, not wall-time
utilisation; parallel blocks can exceed 100%.

libGPUCounters is MIT licensed; vendored at commit
438edc2d42aa1d96e81c4a91875aa7d109544a0e; see third_party/libGPUCounters/LICENSE.md.
