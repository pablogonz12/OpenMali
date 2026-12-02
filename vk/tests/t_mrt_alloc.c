/* SPDX-License-Identifier: MIT */
/* Descriptor-only regression for #365: v13 MRT colour allocation uses the effective tile.
 * No GPU, fake backend, or rendered-pixel claim is involved. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "mali_cs_emit.h"
#include "kbase_fb.h"

static int failures;

static void
expect(const char *name, const char *field, unsigned actual, unsigned expected)
{
   if (actual != expected) {
      fprintf(stderr, "FAIL %s %s: got %u expected %u\n", name, field, actual, expected);
      failures++;
   }
}

static uint32_t
word(const uint8_t *data, unsigned i)
{
   uint32_t w;
   memcpy(&w, data + 4 * i, sizeof w);
   return w;
}

static void
check(const char *name, unsigned arch, unsigned nrt, unsigned samples,
      unsigned tile_log2, const VkFormat *formats, unsigned want_tile,
      unsigned want_kib, const unsigned *offsets)
{
   const struct mali_env env = {.arch = arch, .tile_log2 = 12};
   struct mali_frame f = {
      .width = 64, .height = 64, .area = {0, 0, 64, 64},
      .has_colour = true, .ncolour = nrt, .samples = samples,
      .tile_log2 = tile_log2,
   };
   for (unsigned i = 0; i < nrt; i++) {
      struct mali_att *a = i ? &f.colour_x[i - 1] : &f.colour;
      bool supported = false;
      a->rt = mali_rtfmt_lookup(formats[i], &supported);
      if (!supported) {
         fprintf(stderr, "FAIL %s unsupported test format %u\n", name, (unsigned)formats[i]);
         failures++;
         return;
      }
      a->va = 0x100000 + i * 0x100000;
      a->row_stride = 1024;
      a->surface_stride = 65536;
      a->store = true;
   }
   _Alignas(64) uint8_t fbd[KB_FB_DESC_SIZE_MAX] = {0};
   const int rc = mali_render_pack_fbd(&env, &f, fbd, 0, 0x900000);
   if (!want_kib) {
      if (rc != -EINVAL) {
         fprintf(stderr, "FAIL %s: expected -EINVAL, got %d\n", name, rc);
         failures++;
      } else {
         printf("ok %s: unrepresentable layout rejected\n", name);
      }
      return;
   }
   if (rc) {
      fprintf(stderr, "FAIL %s pack_fbd refused fixture\n", name);
      failures++;
      return;
   }
   int before = failures;
   const uint32_t header = word(fbd, 11);
   expect(name, "tile_log2", (header >> 9) & 15, want_tile);
   expect(name, "allocation KiB", header >> 24, want_kib);
   expect(name, "target count", ((header >> 19) & 15) + 1, nrt);
   for (unsigned i = 0; i < nrt; i++) {
      const uint8_t *rt = fbd + KB_FB_FBD_SIZE + i * KB_FB_RTD_SIZE;
      expect(name, "internal offset", ((word(rt, 0) >> 4) & 0xfff) * 16, offsets[i]);
      expect(name, "write enable", word(rt, 1) & 1, 1);
   }
   if (failures == before)
      printf("ok %s: tile=%u allocation=%u KiB\n", name, want_tile, want_kib);
}

int
main(void)
{
   const VkFormat rgba32[4] = {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT,
                               VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
   const VkFormat rgba8[3] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
   const unsigned normal[4] = {0, 16384, 32768, 49152}, forced[4] = {0, 1024, 2048, 3072};
   const unsigned odd[3] = {0, 4096, 8192}, tiny[2] = {0, 64}, single[1] = {0}, fallback[2] = {0, 16384};
   check("v13 4xRGBA32 normal", 13, 4, 1, 10, rgba32, 10, 64, normal);
   check("v13 4xRGBA32 forced", 13, 4, 1, 6, rgba32, 6, 4, forced);
   check("v13 3xRGBA8 exact KiB", 13, 3, 1, 10, rgba8, 10, 12, odd);
   check("v13 2xRGBA8 sub-KiB", 13, 2, 1, 4, rgba8, 4, 1, tiny);
   check("v13 2xRGBA8 default tile", 13, 2, 1, 0, rgba8, 12, 32, fallback);
   check("v13 single RT", 13, 1, 1, 0, rgba8, 12, 16, single);
   check("v13 single RT MSAA", 13, 1, 4, 0, rgba8, 10, 16, single);
   check("v13 offset overflow", 13, 2, 1, 0, rgba32, 0, 0, NULL);
   check("v13 allocation overflow", 13, 4, 1, 0, rgba32, 0, 0, NULL);
   const unsigned legacy[2] = {0, 1024};
   check("v10 MRT control", 10, 2, 1, 8, rgba8, 8, 2, legacy);
   check("v11 MRT control", 11, 2, 1, 8, rgba8, 8, 2, legacy);
   return failures ? 1 : 0;
}
