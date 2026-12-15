# Following a 3D frame on the X8

Scope: [main at b501aaa](https://github.com/pablogonz12/OpenMali/tree/b501aaa09defddd3889fc3db4ec0fced5ae6e7ab), [the #601 experimental stack](https://github.com/pablogonz12/OpenMali/tree/a1fee333b1440db3b77ed23bb146df3cb43e9082), and the experiments linked below. The G925 target is arch 13. This investigation uses CPU tests and existing device history. No new phone capture was made.

At 120 Hz a new picture is due every 8.33 ms. The CPU can record the next frame as earlier work runs on the GPU. Measure the longest dependency chain and the intervals between different pictures. Adding up overlapping times or converting an isolated driver measurement into FPS overstates the evidence.

## Identify the game path first

The [December 1 X8 pilot](https://github.com/pablogonz12/OpenMali/issues/454) recorded a specific route on build 8df52432. Unity reported D3D11 feature level 10.1 and Zink on mali-own. The launch used [Proton WineD3D](https://github.com/ValveSoftware/Proton#runtime-config-options). [Mesa Zink](https://docs.mesa3d.org/drivers/zink.html) translates OpenGL into Vulkan. That makes the following chain the baseline for reproducing this scene.

```mermaid
flowchart TD
    A["Megabonk via D3D11"] --> B["WineD3D and OpenGL"]
    B --> C["Zink and Vulkan"]
    C --> D["OpenMali and kbase"]
    D --> E["G925 tile rendering"]
    E --> F["Wayland and Android composition"]
```

The game layer recorded 905 updates in 20.1 seconds in a corridor. The vendor comparison was in the menu. These cannot be used to calculate a speedup. The [Steam WebHelper acceleration issue](https://github.com/pablogonz12/OpenMali/issues/450) also has its own failure mode.

The guest exposed GL 3.3 and six post-processing shaders reported unsupported. Mesa lists tessellation among the additional [GL 4.0 requirements](https://docs.mesa3d.org/drivers/zink.html#opengl-4-0). Main does not expose a working tessellation path. Check the actual guest capability profile and the exact missing shader requirements before attributing the six messages to one feature. Keep unimplemented features disabled.

A Linux x86-64 game using Vulkan can reach the ARM64 host via [FEX library forwarding](https://github.com/FEX-Emu/FEX/blob/main/Readme.md). A Windows D3D11 game under Wine can use [DXVK](https://github.com/doitsujin/dxvk/blob/master/README.md) to generate Vulkan calls. CPU instruction translation and graphics API translation have different costs. Check the game binary, active rendering API, loaded driver, bridge mode and actual presenting surface in the same session. A Steam WebHelper trace or a launch argument cannot establish the game's path. See #573 for the route check and #567 for comparing submitted material data.

| Step | OpenMali implementation | What to measure or check |
|---|---|---|
| Pipeline creation | [mali_compile.c](../vk/src/mali_compile.c) converts SPIR-V through Mesa NIR to executable shaders. It records push-byte use, constants and fragment properties. | Separate first compilation from warm play. Correlate shader cache misses with long frames. |
| Draw recording | [mali_cmd.c](../vk/src/mali_cmd.c) tracks bindings, vertex buffers, viewport, scissor and fixed state. The recorder snapshots changed groups. | Count draws and set updates per pass. Check push offsets and skipped indirect draws. |
| Resource binding | [mali_descriptor.c](../vk/src/mali_descriptor.c) and [mali_image.c](../vk/src/mali_image.c) supply shader resources. Compressed BC images have a decoded sampling plane. | Inspect the actual bound view, mip, layer, swizzle, sampler, transfer function and shader input at the wrong pixel. |
| Submission | [mali_cs_emit.c](../vk/src/mali_cs_emit.c) builds resource tables, constant tables, blend and depth/stencil descriptors. On v13 the stream contains RUN_IDVS2 and RUN_FRAGMENT. | Time recording and submission separately. Inspect the emitted addresses and table contents at each draw. |
| GPU | [mali_render.c](../vk/src/mali_render.c) sets up the framebuffer and preload path. The hardware bins geometry into tiles before shading and writing the result. | Measure fragment work, texture traffic, tile loads and stores, and GPU time at two render resolutions. |
| Completion | [mali_backend_kbase.c](../vk/src/mali_backend_kbase.c) waits for sync files and handles visibility of mapped buffers. | Distinguish an unsignaled GPU fence from a thread blocked behind another waiter. |
| Presentation | [mali_wsi.c](../vk/src/mali_wsi.c) has distinct paths for presentation and image acquisition. Android composition and the display add further scheduling. | Log present mode, queue depth, acquire and present intervals, game-layer latches and repeated content. |

The [Khronos profiling guide](https://docs.vulkan.org/guide/latest/profiling.html) covers CPU recording and submission. [Android frame pacing](https://developer.android.com/games/sdk/frame-pacing) describes how queued frames can increase latency even at a high render rate. Neither reference proves which bottleneck dominates on this handset.

## What the experiments isolate

### Simultaneous waits and frame spikes

In #606 a controlled test runs the production kbase backend with a simulated kernel. One thread begins a 20 ms wait on a pending fence. A second thread asks for a 1 ms wait on a separate ready fence. The old implementation serialized both behind the same notification mutex. In a repeat of 15 trials the median ready wait was 20.147 ms. Polling its own sync file under contention reduced that to 0.822 µs. A separate uncontended series measured about 0.62 µs per call on both builds. The committed test checks ordering, imported-memory visibility and error propagation without a speed threshold.

The contention was forced. A 20 ms stall can span multiple refresh intervals, but only affects the display if it occurs on the critical path. For a device check, correlate wait-lock overlap with late frames and compare CPU wakeups, device loss and cache correctness. Reconcile the different approach to wait duration in #140.

### Fragment constants

Vertex position changes can require a fresh vertex constant table while the fragment constants stay identical. #608 reuses the fragment table only when static state is reusable and push changes cannot affect the fragment shader. Dynamic push offsets remain conservative. The stage inputs and blend words must remain valid even across viewport updates or a switch to an indirect draw. See [Vulkan push constant lifetime](https://docs.vulkan.org/guide/latest/push_constants.html).

[First ARM64 run](https://github.com/pablogonz12/OpenMali/actions/runs/49587467234) of #605 compared #601 with the same stack plus the emitter patch. The executable client was identical within the run. The three passes rebind descriptor sets and update vertex constants. Static reuse from #599 is important to this experiment. Each size used 32 alternating pairs on one Neoverse-N2 CPU, five warmup frames per sample and a simulated G925.

| Draws per frame | Frames per sample | CPU recording + submit, median paired change | Faster pairs | Submit alone |
|---:|---:|---:|---:|---:|
| 3,000 | 100 | -1.68% | 32/32 | -2.88% |
| 300 | 500 | -1.04% | 27/32 | -1.84% |
| 30 | 1,000 | -2.87% | 32/32 | -3.73% |

Recording time rose 0.26% and 0.61% at the two larger sizes and fell 0.49% at 30 draws. A separate counter run at 3,000 draws measured 438 versus 390 requested arena bytes per draw, about 144 kB less per frame. This counter measures allocation requests, not DRAM transactions, resident memory or power. Timed runs disable counter file writes. GPU work, fence waits, reset and presentation are outside the timed interval. The test is a synthetic Vulkan workload shaped like DXVK traffic. It does not run DXVK or the game.

### Render passes and G925 visibility

[Vulkan clear semantics](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdClearAttachments.html) require an absent aspect to have no effect. #607 fixes the initial full-area path that could reject the whole command buffer and drop subsequent valid clears. A reduced replay failed 7 of 12 cases before the patch and zero after it. #537 separately addresses selection of a later live colour slot. #358 concerns multiple simultaneous colour outputs. Test each independently before combining them.

[Arm's G925 description](https://developer.arm.com/community/arm-community-blogs/b/mobile-graphics-and-gaming-blog/posts/immortalis-g925-the-fragment-prepass) explains deferred vertex work and a per-tile visibility pre-pass. An incompatible draw can end the optimization for later primitives in that tile. A translucent draw that modifies depth or stencil and a shader that reads and writes the same resource need special care. The driver cannot freely sort application draws across blending, queries or side effects.

The current v13 emitter passes zero for both hidden-surface flags in kb_v13_dcd2. [Prior experiments](../libkbase/V13-NEXT2.md) with different settings rendered the simple probes identically. That leaves performance open. First compare overlapping opaque triangles with and without a single intervening translucent depth-writing draw, using identical geometry and target size. Require equal readback between driver variants for each scene. Inspect GPU work and off-chip traffic, and keep the conservative defaults until the hardware evidence holds.

A second candidate is a colour LOAD immediately overwritten by a full clear. A preload can already occupy the first draw slot, making the clear take the quad path. Count occurrences before attempting an optimization. Require full coverage and no intervening reads or side effects. Preserve borders and untouched samples in subrect, layered, resolve and depth/stencil cases. See [Khronos attachment load and store analysis](https://docs.vulkan.org/samples/latest/samples/performance/render_passes/README.html).

## Material colours and compressed textures

The [Vulkan compatibility table](https://docs.vulkan.org/spec/latest/chapters/formats.html#formats-compatibility) groups the two signedness variants of each BC4, BC5 and BC6H format. The [view rules](https://docs.vulkan.org/refpages/latest/refpages/source/VkImageViewCreateInfo.html#VUID-VkImageViewCreateInfo-image-01761) also require checking the image flags and allowed format list. Changing linear to sRGB can preserve the bytes. Switching signedness can change the decode itself.

Run the [reduced host probe](../tools/megabonk/probe-bc-views.sh) against each source checkout with a C11 compiler and Vulkan headers. The default include directory is third_party/mesa/include. Set VULKAN_INCLUDE to its replacement if needed.

```sh
bash tools/megabonk/probe-bc-views.sh /path/to/checkout
```

The fixture pins the selected sources by hash, extracts the actual view assignment (and second-plane address selection for #610) and compiles the BC layout and decode planner. Each direction uses one 4×4 block and a single layer and mip. Exit 1 indicates detected mismatches. Exit 2 indicates unsupported sources or a fixture failure. This historical diagnostic stays outside automatic pass criteria.

| Source | Same-format controls | Linear/sRGB switches correct | Signedness switches correct |
|---|---:|---:|---:|
| b501aaa | 16/16 | 0/10 | 0/6 |
| #601 including #597 | 16/16 | 10/10 | 0/6 |
| [#610 at 3fb8527](https://github.com/pablogonz12/OpenMali/commit/3fb8527a997dff978b223f706cd3b6feb233c27a) | 16/16 | 10/10 | 6/6 |

For BC4 the bytes `c5 7f b6 6d db b6 6d db` encode endpoints 197 and 127 and selector 6 everywhere. Unsigned interpolation produces 147. With signed endpoints -59 and 127 the same selector chooses the negative extreme, encoded as 128 by [bc4.comp](../vk/shader/bc4.comp). A byte reinterpretation would give -109. The reduced probe found 16 differing bytes per direction on both earlier revisions and zero on #610. For BC5 and BC6H this probe checks mode, descriptor format selection and destination address. The separate t_bc tests use Mesa block decoders. Neither test runs a shader on the phone.

For Megabonk the first check is the material multiplier. The [prior capture analysis](https://github.com/pablogonz12/OpenMali/pull/465) found a blue vector in 11 matching draws. The original issue traces the earlier material work to a CMF capture. On X8 check the four floats at offset 64 of the matching 96-byte block only after confirming the shader layout and current descriptor generation. If they are already blue with two distinct colour selections, investigate upstream material updates and binding history. If the bytes change correctly, check GPU visibility and what the shader actually reads. Never substitute a hardcoded tint.

The BC mechanism could affect that material only if the bad draw actually samples such a view. Compare the same character with two colour choices. Check the submitted material uniform and push bytes, texture views, final shader outputs, blend mask and render target before changing decoding. If the view never switches signedness, deprioritize this mechanism for that defect.

### What the fix costs

[PR #610](https://github.com/pablogonz12/OpenMali/pull/610) combines the shared transfer-function view fix with the allocation-free upload planner. Without the second job on the direct upload path from #584, the alternate plane could be stale even with a passing list-planner test. Both paths now retarget the original job after recording it. Partial copies reuse exactly the same region and compressed source.

The following sizes come from the layout planner for one 2D layer, one mip and no additional allocation padding. They include compressed storage. The second decode is enabled for sampled mutable BC4/5/6H images when the opposite signedness is allowed. A [missing or empty format list](https://docs.vulkan.org/refpages/latest/refpages/source/VkImageFormatListCreateInfo.html) leaves the choice open, so the cost applies even if the application never creates the other view. A list restricted to the base format keeps one shadow.

| Image | One shadow | Two shadows | Extra per image |
|---|---:|---:|---:|
| 4096² BC4 | 24 MiB | 40 MiB | 16 MiB |
| 4096² BC5 | 48 MiB | 80 MiB | 32 MiB |
| 4096² BC6H | 144 MiB | 272 MiB | 128 MiB |
| 8192² BC6H | 576 MiB | 1088 MiB | 512 MiB |

The last row exceeds the [advertised maximum allocation](../vk/src/mali_physical_device.c) of at most 1 GiB. Keep the candidate experimental pending a workload inventory. Count mutable images by format, dimensions, allowed view list and actual view pair, plus updated blocks per frame. Check before/after sampling of both views across uploads and image copies. Separate upload spikes and peak memory from steady-state frame times.

## Device decision

1. Confirm the active rendering path and actual display mode. Use the same app version, route, resolution, quality, power settings and scene for each pair. Keep Steam menu, quiet gameplay and dense combat separate.
2. Alternate baseline and candidate order. Separate cold pipeline creation from warmed play. Record build and binary hashes, thermal state, CPU and GPU timing, and game-layer presentation timestamps. Report p50, p95, p99, the share above 8.33 and 16.67 ms and consecutive misses. Check for repeat frames independently.
3. At a fixed display mode, lower only the internal render resolution. If GPU time falls but visible pacing is unchanged, inspect compositor backpressure, waits and CPU translation. If GPU time tracks resolution, inspect overdraw, texture sampling and load/store traffic. Treat both as hypotheses until timestamps agree.
4. Inspect the same pixel regions in both builds. Reject a speedup with missing draws, stale colours, flicker or device errors. Keep the [historical recorder results](steam-shelf-2026-11-30.md) separate from game or panel FPS. A Steam Deck comparison requires matched game conditions and sustained on-device runs.
