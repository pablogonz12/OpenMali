# Allocation write inventory

Offline diagnostic for a converted GFXReconstruct JSONL capture. No capture
data, device identifiers or binaries are bundled.

```sh
python3 tools/trace-analysis/allocation_writes.py /path/to/trace.jsonl --memory-id ID
python3 -m unittest discover -s tools/trace-analysis -v
```

The memory ID is capture-local. Inventory legacy buffer/image bindings to that
allocation, explicit transfer/clear destinations and storage-buffer descriptor
references (ordinary and template updates), plus global GPU operation counts
and captured mapped-fill count. Mixed storage templates conservatively include
all buffer infos. Candidates are not proof that an operation executed or wrote
the bytes. Source-only transfer references are not destinations.

Scope is deliberately limited: no lifetime, subrange, device-address,
shader, render-attachment, view alias, descriptor-copy or command submission
analysis. Unsupported forms are reported when recognized, not exhaustively.
A zero candidate count cannot establish absence of GPU writes, especially
before a trimmed capture starts. Do not use this tool as a conformance oracle.
