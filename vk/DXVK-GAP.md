# DXVK / VKD3D-Proton compatibility notes

## Pinned checks refreshed on 4 December 2026

The following checks were read from DXVK commit
[`25ca63f17f34bdc05a39873ee63907d3cbbfa030`][dxvk-pin].
They describe that source revision, not every DXVK 3.x release:

- `DxvkVulkanApiVersion` is `VK_API_VERSION_1_3` in
  [dxvk_instance.h][dxvk-instance]. `checkDeviceCompatibility()` compares the
  device version with that constant. This revision's version check does not
  require Vulkan 1.4.
- `checkDeviceCompatibility()` in [dxvk_device_info.cpp][dxvk-info] requires
  at least `MaxTotalPushDataSize` bytes of push constants **when descriptor
  heaps are disabled**. The constant is 256 in [dxvk_limits.h][dxvk-limits].
  An enabled `extDescriptorHeap.descriptorHeap` skips this particular size
  check; it does not skip the other device checks.
- `getFeatureList()` in [dxvk_device_info.cpp][dxvk-info] marks Vulkan 1.2
  `descriptorIndexing` as required.

The function names and immutable source links above replace line references
that pointed to different revisions. OpenMali's audited source advertises
256-byte push constants; see the separately dated [status snapshot](../docs/STATUS.md).
Passing a version or size check alone is not evidence that DXVK creates a
device or renders a game.

## Historical research snapshot: 18 November 2026

The remaining requirements, implementation states, timing estimates and device
observations were recorded on that date. They have not been revalidated by
this documentation refresh and must not be used as current support claims.
Use the [status snapshot](../docs/STATUS.md), exact source revision and current
test receipts when deciding what remains to be implemented.

(a) = the project refuses to create a device without it, (b) = common game paths, (c) = optional. Effort S/M/L. "HW" = does Mali + kbase already do it
(PanVK on the same GPU is the oracle). Source of truth for what is advertised: `t_dxvk_caps` + `mali_physical_device.c`.

**Sources named in the historical notes** (doitsujin/dxvk `src/dxvk/dxvk_device_info.cpp` master, v2.7.1, v2.0 `dxvk_adapter.cpp`; vkd3d-proton `libs/vkd3d/device.c`):

- DXVK 2.x AND 3.x list these core features as REQUIRED (`ENABLE_FEATURE(..., true)`): depthBiasClamp, depthClamp, dualSrcBlend, fillModeNonSolid, fragmentStoresAndAtomics,
  fullDrawIndexUint32, **geometryShader**, imageCubeArray, independentBlend, multiDrawIndirect, multiViewport, occlusionQueryPrecise, **robustBufferAccess**,
  **sampleRateShading**, samplerAnisotropy, shaderClipDistance, **shaderCullDistance**, shaderImageGatherExtended, shaderInt16, shaderInt64,
  shaderSampledImageArrayDynamicIndexing, textureCompressionBC. tessellationShader, logicOp, depthBounds, shaderFloat64, wideLines are optional.
  Required extensions/features: KHR_swapchain, EXT_depth_clip_enable, KHR_load_store_op_none, KHR_maintenance5/6, EXT_robustness2 (**robustBufferAccess2** + nullDescriptor; robustImageAccess2 is not required by DXVK).
- EXT_transform_feedback is OPTIONAL in the code (`ENABLE_EXT_FEATURE(extTransformFeedback, transformFeedback, false)`, master and 2.7.1), although the DXVK 3.x wiki lists it as required. Without it D3D11 stream-out is unavailable.
- VKD3D-Proton does NOT require geometryShader or tessellationShader (device.c only traces them); it requires robustBufferAccess2 + robustImageAccess2, nullDescriptor,
  samplerMirrorClampToEdge, shaderDrawParameters, **VK_KHR_push_descriptor**, maintenance5 + maintenance6, descriptor indexing (1,000,000 update-after-bind, all types but UBO). image_view_min_lod is recommended.
- Consequence: the hard blockers for DXVK are geometryShader, robustBufferAccess(2), sampleRateShading, shaderCullDistance; for VKD3D-Proton robustBufferAccess2/robustImageAccess2, push_descriptor and full descriptor indexing.

| item | class | effort | HW / state |
|---|---|---|---|
| VK_KHR_swapchain, VK_EXT_robustness2 (nullDescriptor) | a | - | done |
| VK_EXT_depth_clip_enable | a | S | done: ZSD clip bit was already driven by the runtime state; test `t_vk_draw fx_dclip_*` (pixels, hardware) |
| VK_KHR_load_store_op_none | a | S | done: NONE load is a discard like DONT_CARE (no preload draw); only LOAD preloads (per attachment, colour/depth/stencil); colour is always stored |
| VK_KHR_maintenance6 | a | S | done: BindDescriptorSets2/PushConstants2 forward to 1.0 paths; no descriptor-buffer parts |
| VK_KHR_maintenance5 | a | M | HW yes. Needs module-less stages (mali_pipeline.c:80), CmdBindIndexBuffer2, vkGetRenderingAreaGranularity, vkGetDeviceImageSubresourceLayout, VK_FORMAT_A1B5G5R5/A8_UNORM, default point size |
| depth/stencil loadOp LOAD (core, not an extension) | a+ | L | done on v11 hardware (Mali-G615, `t_vk_draw load_depth load_depth16 load_stencil`, farm 20261117-182858-25ecccaf); v13 pixels untested. Preload draw (`mali_meta_preload`, `shader/preload_zs.frag`) writes gl_FragDepth / stencil export, as PanVK does. D32_SFLOAT and D16_UNORM depth, stencil, single-sampled. Still rejected: MSAA depth/stencil LOAD, D24 depth LOAD (`mali_cmd.c` "depth loadOp LOAD ..."). What was wrong: `mali_compile.c` never recorded FRAG_RESULT_DEPTH/STENCIL in `outputs_written` before `pan_nir_lower_fs_outputs`, so `fs.writes_depth/stencil` were 0 for every shader: no ZSD depth source = Shader, no stencil-from-shader, no force-late ZS (`mali_cs_emit.c`). Same bug made any application gl_FragDepth shader wrong. Also needed: Z/S-only FS has no render target in the DCD (rt mask, write mask, blend count 0), otherwise the GPU hangs |
| VK_EXT_vertex_attribute_divisor | a | M | done for zero divisor; divisor > 1 stays off (hardware divides firstInstance + i) |
| VK_EXT_custom_border_color | a | M | done (`t_vk_feat cbc`) |
| VK_KHR_calibrated_timestamps | a | S | done: backend `gpu_timestamp` (GET_CPU_GPU_TIMEINFO) + runtime `vk_common_GetCalibratedTimestampsKHR`; `t_dxvk_caps` |
| VK_EXT_memory_budget | a | S | done: usage = live vkAllocateMemory bytes, budget = heap; `t_dxvk_caps` alloc/free check |
| VK_EXT_extended_dynamic_state3 | c | M | runtime tracks the state; each dynamic state must be honoured in mali_cmd.c snapshot (sample mask, blend, polygon mode, ...) |
| VK_KHR_pipeline_library + VK_EXT_graphics_pipeline_library | a (3.x) | L | needs pipeline split compile + link; optional in DXVK 2.7 |
| core: robustBufferAccess, sampleRateShading (env flag only), shaderCullDistance | a | M each | HW/compiler can; robustBufferAccess needs bounds-checked lowering |
| core: dualSrcBlend | a | M | done (blend shader, attachment 0; `t_vk_draw fx_dual_*`) |
| core: geometryShader | a (DXVK) | L | REQUIRED by DXVK 2.x/3.x (verified); not by VKD3D-Proton. Valhall has no GS hardware and PanVK does not offer it; needs compiler-side emulation (compute pass) |
| core: descriptorIndexing (full) | a | L | needs update-after-bind for all types (only sampled images/samplers today) |
| Sample-count 2/8, shaderStorageImageMultisample, tessellation | b/c | L | not planned |

| VK_EXT_transform_feedback | c (code) / required (3.x wiki) | L | no XFB hardware on Valhall; needs NIR lowering of VS outputs to buffer writes |
| VK_KHR_push_descriptor | a (VKD3D-Proton) | M | see worktree feat/push-descriptor |
| VK_EXT_image_view_min_lod | c (VKD3D-Proton recommended) | S/M | per-view LOD clamp in the image descriptor |

[dxvk-pin]: https://github.com/doitsujin/dxvk/commit/25ca63f17f34bdc05a39873ee63907d3cbbfa030
[dxvk-instance]: https://github.com/doitsujin/dxvk/blob/25ca63f17f34bdc05a39873ee63907d3cbbfa030/src/dxvk/dxvk_instance.h
[dxvk-info]: https://github.com/doitsujin/dxvk/blob/25ca63f17f34bdc05a39873ee63907d3cbbfa030/src/dxvk/dxvk_device_info.cpp
[dxvk-limits]: https://github.com/doitsujin/dxvk/blob/25ca63f17f34bdc05a39873ee63907d3cbbfa030/src/dxvk/dxvk_limits.h
