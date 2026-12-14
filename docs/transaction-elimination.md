# Transaction elimination (opt-in)

`MALI_CRC=1` enables per-image hardware tile checksums. Matching checksums
allow the GPU to omit writes of unchanged tiles. Unset is the default; the
former `MALI_CRC=write` experiment is not an enabling mode. `MALI_PROF=1`
reports `PROF/crc` pass/read/write and `dead_by_*` counters.

## Eligibility and invariant

`vk/src/mali_image.c:610` admits v10/v11 2D RGBA8/BGRA8 UNORM or SRGB,
single-sample, single-layer, single-mip optimal colour attachments; excludes
storage/host-transfer usage, alias/sparse/extended-usage flags,
PREINITIALIZED, WSI, imports, exports, external handles and tracked overlapping
bindings. The checksum BO is initially zero. Frame eligibility additionally
requires a full render area, colour store, no multisampling, resolve or
INTERSECT (`vk/src/mali_render.c:320`).

The invariant is: each retained checksum describes its tile's bytes in memory,
or is zero. A non-CRC writer permanently kills the image's CRC state; the
per-image mutex serializes the kill with descriptor packing. The next frame
has neither CRC read nor write. Overlapping memory bindings are tracked by
range, including buffers bound before or after the image.

## Permanent disqualifications

| Route | Implementation |
|---|---|
| Partial area, INTERSECT, or other ineligible frame with a CRC image | `vk/src/mali_cs_emit.c:1286` |
| Additional MRT attachment | `vk/src/mali_cmd.c:1202` |
| Other mip/layer or subresource view | `vk/src/mali_pipeline.c:867` |
| Image copy or buffer-to-image copy destination | `vk/src/mali_meta_vk.c:256,300` |
| Blit destination | `vk/src/mali_meta_vk.c:599` |
| Resolve attachment, inline MSAA resolve, or explicit resolve | `vk/src/mali_cmd.c:1313,1354`; `vk/src/mali_meta_vk.c:621` |
| Out-of-pass image clear | `vk/src/mali_cmd.c:1833`; `vk/src/mali_pipeline.c:899`; `vk/src/mali_meta_vk.c:663` |
| Software rasterizer target | `vk/src/mali_cmd.c:1284` |
| Overlapping binding, before or after image binding | `vk/src/mali_image.c:30,598` |
| Device/group fault | `vk/src/mali_backend_kbase.c:658,805,855,889,895,1066`; `vk/src/mali_crc_fault.c:7` |

Storage, host-transfer and external writers are excluded at eligibility rather
than relying on a later kill. The frame builder uses `other` for any remaining
ineligible case, including a device fault (`vk/src/mali_cs_emit.c:1289`).
`MALI_PRELOAD_INTERSECT=1` and CRC read/write cannot coexist on a pass
(TSIX-2033): INTERSECT kills the image before descriptor packing.

Layout barriers do not write image memory in this driver
(`vk/src/mali_pipeline.c:724`). Even UNDEFINED transitions leave the bytes
and stored checksums unchanged; PREINITIALIZED, externally shared and linear
host-written images are ineligible, while aliases are tracked separately.
An in-pass ClearAttachments uses the rendering path.

## Tiler OOM and faults

For ARM kbase r48p0, `mali_kbase_csf.c` `handle_oom_event:1894-1943`
uses incremental rendering only when the CSI exception handler flag is set;
our group creation leaves `csi_handlers` zero (`libkbase/src/queue.c:47`).
On `-EBUSY` firmware waits for fragments; otherwise
`kbase_queue_oom_event:2056-2071` terminates the group and reports the fatal
OOM (`:1950-1964`). The failed fragment job did not write pixels or CRCs,
and the terminated group executes no later jobs. This driver creates its
group once and does not recreate it. **Re-check on other kbase releases.**
The process-wide atomic fault switch disables future CRC packing on any
observed group error or device loss. By design, it also disables CRC for
other and future devices in the process. Each frame build snapshots its CRC
decision once under the image lock and uses it for both the FBD and its
pointer; a fault after that snapshot affects the next build. Already-packed
work on a terminated group cannot execute. The standalone fatal OOM
classification is PR #430.

## Hardware differential

Build `vk/tests/build-hw_crc_diff.sh aarch64`. Stage `crc_diff`, the driver
and an ICD JSON in the guest as in `vk/tests/m2guest.sh`; run with both
`VK_DRIVER_FILES` and `VK_ICD_FILENAMES` set to that JSON. Capture stdout
and leave stderr visible. Compare the complete step/hash lists for CRC
unset, `MALI_CRC=1`, INTERSECT alone, both, and unset again. Require
`crc_diff done ... errors=0` and identical lists.

The Mali-G615 run reported 347 steps, 19 groups, zero errors, identical lists
across those five runs and CRC reads on 286/357 passes. The old unsafe probe
driver differed on 46 lines in 11 groups (negative control). This validates
the tested configuration, not all devices: v11 Mali-G615 is the only GPU
verified; v10 packing follows Mesa genxml but is unverified on hardware;
v13 is disabled. The feature remains opt-in.
