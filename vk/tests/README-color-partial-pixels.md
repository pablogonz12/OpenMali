# Offscreen RGBA8 partial renderArea LOAD/STORE oracle

This is a producer-only check for the rectangle hypothesis, not a replay of
Steam, a compositor check, a performance test, or evidence of an X4 fix.

Two 1152×448 single-sample, optimal-tiling RGBA8 images receive the same complete
coordinate-dependent seed. Both render 16 red 32×32 stamps with identical
viewport, scissor, pipeline, ordering, and synchronization. The only test
variable is full-frame versus an offset, five-pixel-padded renderArea.
The stamps cross x=768/1024 and rows 352/384. The padded border must retain the
seed; the entire image, including untouched regions outside all render areas,
is read back and checked byte for byte against an independent rectangle union.
A CPU-only mode verifies healthy input and rejects a bad outside pixel and a
stale rectangle at x=1024, y=384.

Existing #486 is a fake v13 framebuffer-descriptor trace (not pixel evidence).
The D24S8 software check covers a separate depth/stencil MSAA scenario.

Compile on a host with Vulkan development headers and loader:

    cc -std=gnu11 -O2 -Wall -Wextra -Werror vk/tests/t_color_partial_pixels.c -lvulkan -o /tmp/t_color_partial_pixels
    /tmp/t_color_partial_pixels --oracle-selftest

The named Ubuntu CI check runs `bash vk/tests/check-color-partial-lavapipe.sh`.
It verifies the package's lavapipe ICD and creates a single-ICD manifest with
the absolute package library. A clean process environment selects only that
manifest, and the preflight requires exactly one llvmpipe CPU renderer. The
test is bounded and uses the existing shader blobs under `vk/shader`. A
successful software reference demonstrates the oracle and Vulkan test setup,
not behavior on Mali. Do not run this against a physical phone without
separate test authorization.
