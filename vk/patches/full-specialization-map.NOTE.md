# Complete pipeline specialization maps

Base: `b501aaa09defddd3889fc3db4ec0fced5ae6e7ab`.

`full-specialization-map.patch` changes the hot file `vk/src/mali_pipeline.c`
and waits for that file's owner. The PR adds the map adapter and regressions as
ordinary files, but does not change the live pipeline entry points until the
owner applies the patch.

## Problem and change

The existing `set_spec` copies at most 32 entries. Vulkan places no such limit
on `VkSpecializationInfo::mapEntryCount`. Entries whose IDs are absent from a
shader are valid and ignored by that shader, so an application can put 32 unused
IDs before a used constant. The old adapter then drops the used override and
the shader keeps its default. This can affect both fragment values and a compute
shader's specialized workgroup size. No particular game's use of this pattern
has been established.

The new `mali_pipeline_spec.h` adapter keeps 32 entries inline and allocates
overflow storage only for larger maps. It removes the count limit while
preserving scalar overrides, their order, offsets, sizes and data pointer.
Allocation failure returns
`VK_ERROR_OUT_OF_HOST_MEMORY` before the stage compiler receives a partial map.
The allocation uses the pipeline creation callbacks when present, otherwise the
device callbacks, with command scope. Existing pipeline batching already stays
on the calling thread when either allocator is application-provided.

The hot-file patch uses one storage object per pipeline creation. The plain XFB
vertex variant reuses the vertex mapping; fragment setup clears or replaces it.
Sufficient overflow storage is reused across stages, and success and failure
paths release it with the same callbacks. Compute creation has the same cleanup.
Feature bits, shader lowering and the default 32-entry fast path are unchanged.

## Tests and evidence

- `vk/tests/build-t_pipeline_spec.sh` compiles the actual production helper
  without Mesa or a GPU. Its 5,801 checks cover counts 0, 1, 31, 32, 33, 96 and
  257, both entry orders, each stage's compile options, 1/2/4/8-byte values,
  unspecialized-stage reset, plain-XFB map lifetime, allocation reuse, growth,
  first-allocation failure, growth failure and balanced callback frees. Optimized
  GCC and ASan/UBSan runs passed. LeakSanitizer was disabled on the traced host.
- A local comparison compiles the unchanged main `set_spec` body and the new
  helper with the same 18 maps: three stage options, counts 32/33/96 and two
  orders. Main fails 12 cases; the candidate fails zero. Six main cases lose the
  used late ID, and six reordered cases retain that ID but still lose map entries.
  This tests adapter behavior, not an entire pipeline build or GPU execution.
- `t_vk_feat --only spec_many` reuses the existing specialization shaders with
  32, 33 and 96 map entries. Unused IDs precede the real fragment overrides, and
  the compute workgroup-size override is last. Hardware checks compare the
  specialized color and buffer results to their defaults and guard words.
  Fake-backend runs explicitly skip readback. The ordinary `spec` test and default
  command-stream sequence are unchanged. The expanded client passes a
  warning-as-error syntax check; its ICD execution has not run locally.
- The applied graphics/compute allocator-selection declarations were also
  compiled with the actual helper and distinct callback contexts: all four
  per-call/device-fallback cases selected and freed through the intended
  allocator. This is a focused selection fixture, not the complete entry points.
- The new standalone helper test is included in the ordinary offline gate.
  Patch applicability, whitespace, private lint, skill lint, the progress check
  and the unchanged compiler guard passed locally.

The local environment lacks the pinned Mesa build. The applied pipeline change
was therefore tested in temporary draft-branch revision
`c4d1270f18c463e7b4ecc30618c5e81643b11812` using the pinned Mesa in GitHub CI.
[Run 49339351149](https://github.com/pablogonz12/OpenMali/actions/runs/49339351149)
passed the complete driver build and `vk/check.sh`, including explicit
`spec_many` runs on fake v10, v11 and v13 with the shader cache disabled.
These runs exercise API calls, compilation and command recording; their pixel
readback is explicitly skipped. The final PR restores the staged patch layout.
The aarch64 build and real-device readback, smoke and daily gates remain pending.

A passing CI run on the final staged tree verifies the helper and ordinary
tree; the named applied revision above supplies the pipeline integration
evidence. Retain both commit identities when reviewing or integrating the fix.

## Integration

From a clean checkout containing this PR:

```sh
git apply --check vk/patches/full-specialization-map.patch
git apply vk/patches/full-specialization-map.patch
vk/tests/build-t_pipeline_spec.sh
vk/build.sh
vk/check.sh
MALI_SAN=1 vk/tests/build-t_pipeline_spec.sh
```

When Vulkan headers are outside the system include path, set `VULKAN_HEADERS`
to their `include` directory for the standalone test.

Run the explicit client on fake v10/v11/v13 with fresh shader caches to exercise
pipeline creation and command recording. For example, from `vk/`:

```sh
MALI_BACKEND=fake MALI_FAKE_GPU=v13 MALI_SHADER_CACHE="" \
  timeout 120 out/native/t_vk_feat --direct out/native/libvulkan_mali.so \
  --spv-dir shader --only spec_many
```

Before merging the applied driver change, build the aarch64 integration artifact,
run `spec_many` with real readback on v10/G610, v11/G615 and v13/G925 as available,
then run the required v13 smoke/daily and v10 smoke gates with the own driver.
Record the exact artifact and commit. This patch makes no frame-rate claim.

No golden update is expected for existing tests. If the full gate disagrees,
inspect the difference before using `--bless`. Once the owner has committed the
applied change and rerun the gates, remove the consumed patch/NOTE pair.

## Interaction with #577

The cache-key PR changes `mali_compile.c`; this patch changes the API adapter.
The compiler already accepts arbitrary `nspec`, and the previously omitted
entries now contribute to the existing key. This does not change code generation
or cached metadata for the same compiler input, so it needs no compiler-version
bump. #577 retains caller order above 32 entries, which can miss cache reuse for
reordered equivalent large maps but does not miscompile them. Check both changes
together when assembling the integration artifact.

An independent host integration check applied this change and its hot-file patch
cleanly onto #577 head `09fbc992c2e69ee9d02a0dec7580de96ac9438a1`. The helper's
5,801 checks, client syntax check and compiler guard passed together. That
combined stack has not received a full Mesa build or a hardware run. After
applying the pipeline patch, update the cache helper's old comment that assumes
the pipeline path is bounded by `MALI_SPEC_MAX`.

## References

- [Khronos specialization map contract](https://docs.vulkan.org/refpages/latest/refpages/source/VkSpecializationInfo.html)
- [Unused specialization IDs and map entries](https://docs.vulkan.org/refpages/latest/refpages/source/VkSpecializationMapEntry.html)
- [Allocation scope and allocator selection](https://docs.vulkan.org/refpages/latest/refpages/source/VkSystemAllocationScope.html)
