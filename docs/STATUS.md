# OpenMali status snapshot

Source audit: 4 December 2026, public `main` commit
[`00e27c6efc334330d62597f54fca74dbbdf66864`][snapshot].
This page distinguishes source facts from retained hardware observations.
It does not certify a newly built ICD or rerun the device gates.

## Source facts at this revision

| Area | Source fact | Evidence |
|---|---|---|
| API version | Reports Vulkan 1.3, with the patch level taken from the build's Vulkan headers. Advertisement alone is not conformance. | `MALI_DEVICE_API_VERSION` in [mali_private.h][private] |
| Host coverage | The offline gate has fake-backend paths for v10, v11 and v13. | [vk/check.sh][check] |
| Push constants and descriptor sets | `maxPushConstantsSize = 256` bytes and `maxBoundDescriptorSets = 8`. | `mali_get_properties` in [mali_physical_device.c][properties] |
| DXVK-style capability test | The checked-in baseline expects three missing features: geometry shaders, cull distance and the full descriptor-indexing feature. This is the repository's test inventory, not a proof that every DXVK release can create a device. | `DXVK_MISSING=3` in [vk/check.sh][check], [t_dxvk_caps.c][caps], and the [feature table][properties] |
| Colour attachments | The advertised limit is four. Dynamic rendering uses the first non-null colour attachment, drops additional outputs with nonfatal degradation, and accepts unused null slots. This is not complete MRT support. | `maxColorAttachments` in [mali_physical_device.c][properties]; `mali_CmdBeginRendering` in [mali_cmd.c][command] |
| MSAA | The executable `mali_experimental_msaa()` predicate returns true when the variable is absent; a value beginning with `0` disables it. The helper's header comment and older README prose still describe it as opt-in. The source predicate determines the default at this snapshot. | [mali_msaa.h][msaa] |
| Transform feedback | `mali_experimental_tf()` is enabled by default, with the documented opt-out also changing the advertised UBO counts. | [mali_tf.h][tf] and [mali_physical_device.c][properties] |
| Shader-cache version | Both the compiler and its guard record contain version **48**. | [mali_compile.c][compile] and [compile-guard.txt][guard-record] |

The MSAA documentation mismatch above is recorded for follow-up. This documentation
change does not alter that default or establish that 4x rendering is correct on a phone.
Switch defaults and their hardware effects are covered in [SWITCHES.md](SWITCHES.md).

## Retained hardware observations

The committed [30 November Steam shelf evidence](steam-shelf-2026-11-30.md)
records shelves on X8, CMF and X4 with the bridge disabled, with build identity,
binary hash, run labels and measurement limitations. Those observations belong
to the recorded build and scenarios. They are not a new verification of this
snapshot. The report explicitly leaves physical, glitch-free 120 fps unproven.

Older throughput and dEQP measurements remain in the
[README's historical benchmark results](../README.md#historical-benchmark-results)
and committed result files. Their dates, revisions, test subsets and measurement
methods must travel with any comparison. A source change, a fake-backend pass
and a rendered still are different kinds of evidence.

## Compiler version decisions

The durable policy is the first section of [SWITCHES.md](SWITCHES.md). It
requires a new version for default binary or cached metadata changes and
permits the existing version for changes that cannot affect either. A stacked
PR has no blanket exemption.

The earlier revision of this page used a private temporary numbering plan and
marked #131 and #146 as acceptable solely because they were stacked. Those
approvals and the fixed reservation table are withdrawn. Each PR must be
evaluated against the integration tree and the committed policy; a historical
version number or an unchanged source hash record is not an approval.

[compile-guard.sh][guard] compares the current source hash and version with the
record in the same tree. Re-blessing can record a new hash at an unchanged
version. The guard therefore detects an unrecorded source change; review of
cache compatibility determines whether a version bump is required.

## Scope of the historical compatibility notes

[DXVK-GAP.md](../vk/DXVK-GAP.md) retains the dated research notes and separately
identifies the pinned DXVK checks verified during this refresh. Its old device
status and workload estimates must not be read as today's implementation state.
No open-PR count, reserved merge order or unverified local-note measurement
is presented here as a current result.

[snapshot]: https://github.com/pablogonz12/OpenMali/commit/00e27c6efc334330d62597f54fca74dbbdf66864
[private]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_private.h
[check]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/check.sh
[properties]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_physical_device.c
[caps]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/tests/t_dxvk_caps.c
[command]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_cmd.c
[msaa]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_msaa.h
[tf]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_tf.h
[compile]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/src/mali_compile.c
[guard-record]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/tests/compile-guard.txt
[guard]: https://github.com/pablogonz12/OpenMali/blob/00e27c6efc334330d62597f54fca74dbbdf66864/vk/tests/compile-guard.sh
