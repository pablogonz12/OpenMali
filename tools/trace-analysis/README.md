# Mapped vec4 inspection (Fox material diagnostic)

Run on an existing converted GFXReconstruct JSONL capture and its local
binary sidecars; this tool never contacts a device or modifies the capture.

```sh
python3 tools/trace-analysis/mapped_vec4.py /path/to/trace.jsonl \
  --buffer-id BUFFER --image-id IMAGE --index-count INDEX_COUNT
python3 -m unittest discover -s tools/trace-analysis -v
```

The IDs are capture-local, not reusable across captures. Find the target
draw and its corresponding buffer/image in each capture separately.
This is intentionally a narrow diagnostic for the Fox trace dialect:
graphics set 1 binding 9 element 3, explicit UBO range, vec4 at byte 64,
graphics set 2 binding 128 element 0 and either indexed draw or indexed
multi-draw. It handles legacy and core/KHR BindBufferMemory2 and QueueSubmit2,
ordinary descriptor writes and homogeneous uniform-buffer or combined-image-
sampler update templates (core and KHR forms),
command-buffer allocation, re-recording, end, reset/free and command-pool
reset/destruction, initial buffer bytes and subsequent
mapped-memory fills, then resolves descriptor values at queue submission.
Only the selected buffer's initial snapshot extent is tracked.
Each result includes the last captured descriptor update event and the
newest mapped snapshot/fill event for each of the 16 vec4 bytes (newest
first). Partial overwrites can attribute different bytes to different
events. A capture event is not an individual application CPU store; it
may represent a whole dirty page or an initial trimmed snapshot.
No game capture, shaders, assets, or device identifiers are distributed.

Add `--include-peers` to include other image IDs with the same selected
buffer, slots and index count. The additional fields are `image`, `target`
and `image_descriptor_event`. A successful command still requires at least
one target. Check shader, layout, range and scene separately before treating
any other image as a control. Ignore partial output on any failure.

With captured descriptor allocation metadata, a successful free, pool reset,
pool destruction or reallocation retires the old values. An earlier recording
that uses a retired set fails inspection. Dynamic offsets on a bind touching
the selected sets and stage-specific binds are rejected conservatively.
The tool does not infer a dynamic offset from a layout.

Limitations include incomplete lifetime metadata, image/buffer handle reuse,
mixed templates, descriptor copies, secondary command buffers, push
descriptors, spill into other bindings and GPU writes.
The diagnostic rejects missing or unsupported template types and inconsistent
converted template array counts rather than keeping stale descriptor values.
For command buffers with captured allocation/lifetime metadata, submission
requires a completed recording; successful reset/free invalidates the old
recording. Legacy synthetic inputs without allocation metadata retain the
limited begin/reset behavior. The tool does not validate general Vulkan
object lifetimes, pending execution or synchronization,
or establish that an update between recording and submission is legal.
The synthetic test exercises event attribution, not Vulkan conformance.
The observed bytes are capture-layer mapped data, not proof of actual GPU
memory or the identity of the original writer. A matched correct reference
capture and upstream writer analysis are still required.
