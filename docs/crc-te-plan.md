# CRC READ plan — host design only, not approved for deployment

## Mesa reference and important CSF distinction

- `third_party/mesa/src/panfrost/lib/pan_desc.c:137-190` selects one
  eligible RT, preferring valid CRC; an invalid RT is rejected unless the
  framebuffer is fully covered. Tile area below 16x16 is rejected.
- `pan_desc.c:1153-1197,1277-1305`: valid state enables read+write. On v7+,
  invalid state with CPU mapping is zeroed, then read+write enabled and valid
  marked immediately; otherwise a full-coverage pass writes CRC only, forces
  clean-tile write and marks valid. This generic path is not the CSF protocol.
- `pan_desc.c:1200-1240`, `pan_desc.h:387`: CRC Clear Color hashes packed clear
  values of all cleared RTs; bit 62 is set, bit 63 clear and bits 15:0 clear.
  Nonempty CRCs set bit 63; empty CRCs have bit 62 set, so neither can collide
  with zero. ETE read is enabled only for one RT; ETE write follows CRC write.
- CSF PanVK differs: `vulkan/csf/panvk_vX_cmd_draw.c:1473-1514` sets
  read+write when CRC selected, and forces pre-frame INTERSECT to ALWAYS for
  clean-tile or CRC (`lib/pan_desc.h:405`, TSIX-2033). On v10,
  `panvk_vX_cmd_draw.c:1547-1596` patches invalid state to write-only plus
  clean-tile write at execution; `:1599` marks valid after full fragment.
  On v11+, `:1640-1665` patches `crc_init` into clear color at execution:
  read+write stay enabled and a changed init invalidates old CRCs. Do not
  conflate this with the CPU-zeroed generic path.
- Partial coverage: generic selection excludes invalid partial frames, not
  necessarily valid partial frames; CSF's full-frame validity marking is at
  `panvk_vX_cmd_draw.c:1599`. Exact v11 partial-area invariants: **UNVERIFIED**.

## Mesa invalidation

- Generic `crc_state->valid = false`: `lib/pan_desc.h:216` (explicit
  invalidate), `lib/pan_desc.c:1316` (unselected RTs).
- CSF uses GPU header rather than that boolean: `vulkan/csf/
  panvk_vX_cmd_buffer.c:1285` clears v10 valid or increments v11+ init;
  `:1196-1234` covers PREINITIALIZED and unsafe external acquire.
  `panvk_vX_cmd_draw.c:1670-1685` invalidates unselected stored RTs;
  `:3798-3841` handles PREINITIALIZED attachments. Compute buffer-to-image
  and image copies invalidate at `vulkan/panvk_vX_cmd_meta.c:508,712`;
  barriers/events call invalidation at `csf/panvk_vX_cmd_buffer.c:699,740`
  and `csf/panvk_vX_cmd_event.c:110,184,237`. OOM recovery also invalidates
  (`csf/panvk_vX_exception_handler.c:129,318`). Other callers: **UNVERIFIED**.

## Our writes and conservative READ policy

All proposed actions below mean permanently disqualify the image from READ;
alias tracking must propagate disqualification across all images sharing memory.

| Write or discard route | Evidence in `vk/src` | Handling |
|---|---|---|
| CPU map, mapped aliases and host writes | `mali_memory.c:203` | Disqualify on map/bind; persistent/coherent maps and aliases included. |
| Copy image or buffer to image | `mali_meta_vk.c:251,293` | Disqualify destination and aliases. |
| Blit / resolve, including deferred resolve | `mali_meta_vk.c:607,613`; `mali_cmd.c:1578-1586` | Disqualify destination. |
| Clear outside render pass / meta compute | `mali_cmd.c:1810`; `mali_meta_vk.c:625` | Disqualify destination, even RT-based fast clear. |
| Storage image / descriptor writes, any shader stage | `mali_cmd.c:339,994`; `mali_descriptor.c` | Disqualify all potentially writable images; binding-to-image/alias coverage **UNVERIFIED**. |
| UNDEFINED discard and PREINITIALIZED/external transitions | `mali_pipeline.c:723` (barrier currently no-op) | Track barriers and disqualify; external/import/export permanently ineligible. |
| MRT RT1+ / unsupported attachment paths | `mali_cmd.c:1188-1199` | Disqualify all potentially written attachments and aliases. |
| Other mip/layer views | `mali_pipeline.c:844`; `mali_cmd.c:1263` | Disqualify entire image for any other subresource write. |
| Software rasteriser | `mali_queue.c:380-394`; `mali_soft.c:519` | Disqualify all writable targets and storage aliases. |
| Other GPU/meta/WSI/alias writes | `mali_meta_vk.c:136`; `mali_cmd.c:1919` | Disqualify unless proven CRC-maintaining; inventory completeness **UNVERIFIED**. |

Recording is not execution: a later-recorded invalidation can run first on
another queue, or a reused/simultaneous command buffer can run repeatedly.
Never zero a CRC BO at recording time. Simplest prototype: prohibit READ for
any image that can encounter any non-CRC writer, unknown alias or external
access; synchronize eligibility across queues and command-buffer reuse.
Only zero after all prior GPU and CPU access is drained and before future work
is submitted, with required CPU/GPU cache visibility. Whether a complete
disqualification proof is feasible with current tracking is **UNVERIFIED**.

Tests: zero/nonzero and clear-color hashes; v10/v11 descriptor decoding and
partial/INTERSECT/clean-write; all table routes and aliases, subresources,
mapped writes, queue ordering, simultaneous/reused command buffers; fake
backend plus differential hardware images and explicit default-off goldens.
