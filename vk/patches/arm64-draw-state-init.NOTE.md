<!-- SPDX-License-Identifier: MIT -->

# Native ARM64 draw-state initialization

## Pending owner application

`arm64-draw-state-init.patch` changes one declaration in the hot file
`vk/src/mali_cs_emit.c`. It is based on main
`b501aaa09defddd3889fc3db4ec0fced5ae6e7ab` and must be applied and committed by
the hot-file owner. This PR leaves the source unchanged. The workflow never
applies this patch automatically.

## Observed warning and corrected gate

The [first native ARM64 run](https://github.com/pablogonz12/OpenMali/actions/runs/49404537163)
built the ICD, verified its AArch64 ELF/glibc identity, and passed the bounded
fake-backend smoke. It nevertheless emitted two `-Wmaybe-uninitialized`
warnings from `same_draw_words`, inlined into `mali_frame_build`, for
`dwp_prev.index_va` and `dwp_prev.ind_va`. The compiler was native GCC 13.3.0
(`Ubuntu 13.3.0-6ubuntu2~24.04.1`) with the release build's `-O3`.

The inherited Mesa flags include `-Wno-error=maybe-uninitialized`, so the
frontend's `-Werror` did not reject these warnings. The original log matcher
also required whitespace immediately before `warning:`, which missed Mesa's
ANSI-colored diagnostics. That initial green run is not warning-free evidence.
The corrected workflow matches the warning token itself and rejects the
observed diagnostics without changing or suppressing compiler warning flags.
The native ARM64 job is expected to fail on the unpatched source until the
owner applies this companion patch.

## Why initialize the previous state

The patch explicitly zero-initializes `dwp_prev`. `have_dwp` remains false
until `dwp_of` fills all twelve scalar fields, the current state is copied to
the previous state, and `have_dwp` becomes true. The first comparison receives
NULL and returns before reading a previous field. Subsequent comparisons see
the populated snapshot. The current draw starts zeroed, its index and indirect
fields are assigned on every expansion, and polygon-mode rewriting copies the
full draw before changing it. Error paths exit the frame before reuse.

Review found no uninitialized read or escaping state reference in that control
flow. Defining the initial value removes reliance on the compiler tracking the
guard relationship. It does not change first-draw reuse, later register values,
advertised capabilities, or allocation lifetimes.

## Validation and follow-up

`git apply --check` passes against the stated main commit. The warning matcher
was checked against both actual colored diagnostics: the original expression
misses them and the corrected matcher detects both. A clean-log control passes.

After applying, the owner must run the full unchanged x86 Mesa-backed CI and
the corrected native ARM64 workflow on the exact candidate commit. The full
`vk/check.sh` includes the `share_idx` v11/v13 register-reuse regression and
the unchanged command-stream goldens. The ARM workflow must reject any
remaining visible compiler warning and retain the actual
build commands, source provenance, binaries, hashes, ELF data, and smoke logs.
Applied-candidate CI is still a prerequisite. The patch-only PR does not claim
that it has passed these applied-source gates. Do not refresh command-stream
goldens unless an actual behavior difference is investigated and approved.

The maintainer must also run the existing shipping glibc/NDK build gates and
required v10/v13 hardware draw and product smoke before merging the applied
driver change. Native glibc and fake-backend results do not prove that work.
Remove the patch and this note after the owner lands the tested source change.
