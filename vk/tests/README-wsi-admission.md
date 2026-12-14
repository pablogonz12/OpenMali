# Optional hosted software-XCB WSI admission (draft)

Based on OpenMali main `d7dc12dc5b52111937c2396c36058de43aa5c384`:
`.github/workflows/ci.yml:60–79` already uses Ubuntu 24.04, read-only checkout,
Vulkan headers and `mesa-vulkan-drivers`. This **separate manual diagnostic**
adds Xvfb/Xauth/XCB development headers, without changing required CI or
branch protection. Dispatch is available after this separate workflow is on
the default branch. The v2 feature gate source is
`vk/tests/wsi_admission.c` (sha256
`cf70d6e8b62abb9cab80431636e5b150bfa2ca7bd731b193de7f5d60050e317c`).
The draft assumes upstream distribution packaged llvmpipe, never the
candidate OpenMali ICD. The merged admission-only [hosted control](https://github.com/pablogonz12/OpenMali/actions/runs/47596089910)
observed acquired indices `0 → 1 → 2 → 3 → 0` and reported `FEATURE_READY`.
That run did not exercise the history arm or inspect pixels.

Ubuntu Noble amd64 pins: [Mesa Lavapipe Noble Updates archive index](https://azure.archive.ubuntu.com/ubuntu/dists/noble-updates/main/binary-amd64/Packages.xz)
`25.2.8-0ubuntu0.24.04.5`, [Vulkan development headers](https://packages.ubuntu.com/noble/libvulkan-dev)
`1.3.275.0-1build1`. The job verifies installed versions and the absolute,
package-owned ICD before use. If the archive drops either version, setup
fails until deliberate repinning; archive errors are not an UNSUPPORTED
runtime verdict. The mandatory CI remains unchanged.

The ephemeral job prepares a fresh absolute, package-checked Lavapipe
manifest, compiles the actual gate, and passes only Xvfb's new display and
private auth, a clean home, a single ICD, and no layers to the probe.
No Android, GUI desktop session, Steam, cloud display, or user profile.
Both startup and the process have bounded timeouts. Nothing is published or
uploaded. Package version/library SHA and capability/ordinal values support
repeatability. The upstream XCB fixture remains unchanged.

Read the advisory Job Summary, not the check icon alone:
- `FEATURE_READY`: exactly one CPU llvmpipe device, required usage / actual
  graphics-present queue and format, safe present-resource fences, and
  observed same-generation image reacquisition after a distinct queued present.
  This does **not** assert physical presentation, pixel preservation, driver
  behavior or real device outcomes.
- `UNSUPPORTED`: one allowlisted exit 77 sentinel; capture the reason,
  do not call it a pass. Older Lavapipe may not expose the maintenance
  extensions needed for provably safe teardown. A runner choosing the
  same index every time can also be honestly unsupported after 16 attempts.
  Keep this optional job out of required checks until a known-good reference
  actually reports `FEATURE_READY`.
- `HARNESS_FAILURE`: bad setup, wrong/multiple drivers, timeout, malformed
  or contradictory status, or unexpected runtime result is a red advisory
  run. Early package or compile errors fail loudly too.

The next separate fixture compares true acquired-image bytes with a full
redraw before presentation. This is only its run admission, and software
reference coverage does not explain the exact-main X4 clipping.

## Separate opt-in history byte prototype

The advisory workflow still defaults to `mode: admission`. The explicit manual
choice `mode: history` uses separate fresh private Xvfb instances for its
positive and negative controls. The `--history-pixels` arm compares
GPU-to-host RGBA bytes *before* each present and emit the distinct terminal
`PRE_PRESENT_PIXELS_READY SOFTWARE_HISTORY_BYTES_ONLY` only after a real
same-generation older image is reacquired. Additional prerequisites are
TRANSFER_DST for the selected 8-bit swapchain format/usage and coherent host
readback; absence is unsupported, not ready. Index ordering is observed, not
assumed or forced.

The target image is fully seeded only on its first acquire. Present pattern A;
on the first different image B, add E across x=1024; then reacquire older A and
update E plus disjoint F without reseeding. The separate `--history-negative`
arm intentionally omits E only at that deciding visit and must fail its full
readback before queuing that image. A valid future negative receipt includes
first mismatch scene 2, x=1009, y=18, channel 0, and a nonzero terminal error.
An unsupported schedule, mismatch on any earlier image, or mere nonzero exit
cannot satisfy the negative. The job reports `BYTE_HISTORY_READY` only when
the positive and exact negative both qualify. `UNSUPPORTED` supplies no
history evidence, even if the other arm passed. The admission-only mode
continues to report its original feature-only verdicts.

This is single-queue swapchain-byte preservation with partial **transfer**
updates, not #504's renderArea LOAD/STORE, a damage-hint test, consumer
presentation, a physical panel or a Mali/Steam result. Acquire fences gate
image reuse; transfer-to-host visibility and the submit fence gate the bytes;
present resource fences gate teardown. No reference driver/runtime execution
has been performed for this prototype. Keep it separate from green feature
admission and do not add it to required CI without a verified hosted canary.
