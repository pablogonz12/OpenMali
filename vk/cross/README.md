<!-- SPDX-License-Identifier: MIT -->
# Cross-build prerequisites and failure checks

[`build-cross.sh`](build-cross.sh) configures the cross builds described in the
[Vulkan build instructions](../README.md). These are different build targets:

| Target | Compiler and C library | Intended output |
| --- | --- | --- |
| `glibc` | droidtest C wrapper, Clang C++ wrapper, external Ubuntu arm64 sysroot | Headless guest ICD |
| `glibc-wl` | Same glibc toolchain with Wayland | Wayland guest ICD |
| `glibc-wsi` | Same glibc toolchain with Wayland and X11 | Default guest packaging input, `a64-glibc-wsi` |
| `bionic` | Android NDK r27d, AArch64 API 29, Bionic | Android ICD, `a64-bionic` |
| `all` | Runs `glibc`, `glibc-wsi`, then `bionic` | All three outputs must succeed |

Native AArch64 glibc CI does not exercise the external shipping sysroot or the
NDK Bionic toolchain. The existing [artifact build policy](../../tools/build-artefact.sh),
including its explicit `--allow-branch` option for off-fleet artifacts, still
governs artifact builds. These host fixtures do not qualify an artifact for deployment.

## One glibc sysroot

`MALI_DROIDTEST` selects the droidtest checkout and its C compiler wrapper at
`tools/cc-aarch64-glibc`. Its default remains
`$HOME/Projects/mali-gaming/droidtest`. `BRIDGE_SYSROOT` selects the glibc
sysroot; if unset or empty, it defaults to `$MALI_DROIDTEST/tools/sysroot`.
`build-cross.sh` exports that selected root to the C wrapper and build commands.
The repository's [C++ wrapper](cxx-aarch64-glibc) and
[pkg-config wrapper](pkgconf-a64) apply the same precedence when run directly.

The C++ wrapper stops if it cannot find the sysroot's GCC support directory.
The pkg-config wrapper searches the target's architecture-specific and shared
pkg-config directories. It clears an inherited `PKG_CONFIG_PATH`, which would
otherwise take precedence and allow host package metadata to override the
target metadata.

The generated Meson machine files intentionally point at the main checkout's
repository wrappers when available, so removing a worktree does not invalidate
shared build directories. An off-branch worktree build can therefore still use
the main checkout's wrappers. The tests below invoke the candidate wrappers
directly and do not claim to validate that external toolchain.

## Bionic prerequisites must succeed

The ICD links the archive set in [`mesa-libs.sh`](../mesa-libs.sh). The Bionic
recipe builds that same complete set, then links the current libdrm object
targets supplied by Mesa's wrap. Optional platform and x86 archives remain
selected by [`build.sh`](../build.sh) as before.

The recipe first lets Ninja regenerate `build.ninja`, then uses
[`ninja -t targets all`](https://ninja-build.org/manual.html) to select libdrm
objects from the current graph. It builds those targets directly, avoiding the
PanVK shared-library link that the ICD does not need. Host-tool, configuration,
regeneration, target-query, archive/object build, and ICD build failures are
fatal. Existing archives cannot turn a failed Ninja invocation into success,
and stale libdrm objects absent from the current graph are not linked.

## Host regression fixtures

Run from the repository root with Bash, Python 3, Git, and pkg-config installed:

```sh
timeout -k 5 120 python3 -I -B vk/cross/test_build_cross.py -v
```

The test runs the real cross-build script in a temporary Git repository with
stubbed Ninja, Meson, the build-directory relocation hook, and the final ICD
build. It starts with stale archives, injects failures at individual build
stages, checks the complete prerequisite target set, and verifies that only
current libdrm objects reach the ICD link arguments. Separate tests invoke the
real repository wrappers with a recording C++ executable and real host
pkg-config against synthetic target and host `.pc` files. All roots are
temporary and explicitly configured.

For a before/after comparison, set `CROSS_SOURCE_REF` to a local Git revision.
The tests load the production scripts from that revision; the current archive
helper still supplies the fixture's stale files if the revision predates it.

These checks do not compile Mesa or the ICD, inspect the external droidtest C
wrapper, validate an NDK or sysroot ABI, run a native ARM64 executable, or run
device tests. A real `glibc-wsi` build still requires the external C wrapper,
arm64 sysroot and its Wayland/X11 dependencies, host LLVM tools and matching
Wayland scanner, and the pinned Mesa host tools. A real Bionic build separately
requires the pinned NDK r27d/API 29 toolchain and Mesa's libdrm wrap. No toolchain
download or additional build job is part of these fixtures.
