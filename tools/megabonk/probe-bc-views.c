/* SPDX-License-Identifier: MIT */
/* Reduced CPU-only view and upload probe. No VkDevice, shader or GPU execution. */
#include "mali_bc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "fixture failed: %s\n", #x); exit(2); } } while (0)

struct image { struct mali_bc_layout bc_lay; };
struct image_view { struct { VkFormat format; } vd; };

static VkFormat
selected_shadow(struct image *img, VkFormat requested)
{
   struct image_view obj = { .vd.format = requested };
   struct image_view *v = &obj;
#include "select.inc"
   return v->vd.format;
}

/* BC4 endpoints 197 and 127, selector 6 in all 16 texels, little endian.
 * UNORM selects (2*197 + 5*127)/7 = 147 exactly. SNORM compares -59 <= 127
 * and selects the negative extreme, encoded as 0x80 by vk/shader/bc4.comp.
 * Reinterpreting 147 (0x93) as signed would yield -109, also incorrect. */
static const uint8_t block[8] = {197, 127, 0xb6, 0x6d, 0xdb, 0xb6, 0x6d, 0xdb};

static void
decode_vector(const struct mali_bc_fmt *f, const uint8_t *input, uint8_t *out)
{
   REQUIRE(!memcmp(input, block, sizeof block));
   REQUIRE(f->vk == VK_FORMAT_BC4_UNORM_BLOCK || f->vk == VK_FORMAT_BC4_SNORM_BLOCK);
   bool snorm = (f->mode & 1u) != 0;
   int a = snorm ? input[0] - 256 : input[0], b = input[1];
   uint64_t codes = 0;
   for (unsigned j = 0; j < 6; j++)
      codes |= (uint64_t)input[j + 2] << (8 * j);
   for (unsigned j = 0; j < 16; j++) {
      REQUIRE(((codes >> (3 * j)) & 7) == 6);
      out[j] = a > b ? (2 * a + 5 * b) / 7 : (snorm ? 128 : 0);
   }
}

int main(void)
{
   /* Each row is a separate Vulkan format compatibility class. */
   const VkFormat pairs[][2] = {
      { VK_FORMAT_BC1_RGB_UNORM_BLOCK, VK_FORMAT_BC1_RGB_SRGB_BLOCK },
      { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK },
      { VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC2_SRGB_BLOCK },
      { VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK },
      { VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC4_SNORM_BLOCK },
      { VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_BC5_SNORM_BLOCK },
      { VK_FORMAT_BC6H_UFLOAT_BLOCK, VK_FORMAT_BC6H_SFLOAT_BLOCK },
      { VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK },
   };
   unsigned same = 0, twin = 0, wrong = 0;
   for (unsigned i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
      for (unsigned dir = 0; dir < 2; dir++) {
         VkFormat f = pairs[i][dir], g = pairs[i][1 - dir];
         const struct mali_bc_fmt *base = mali_bc_format(f), *alt = mali_bc_format(g);
         REQUIRE(base && alt && base->sh == alt->sh);
         REQUIRE(mali_bc_image_supported(f, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                  VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, 1) == VK_SUCCESS);
         struct image img;
         REQUIRE(!mali_bc_layout_init(f, VK_IMAGE_TYPE_2D, (VkExtent3D){4,4,1}, 1, 1, &img.bc_lay));
         uint8_t *data = calloc(1, img.bc_lay.size);
         REQUIRE(data);
         struct mali_bc_list jobs = {0};
         REQUIRE(!mali_bc_plan_decode_all(&jobs, &img.bc_lay, (uintptr_t)data));
         REQUIRE(jobs.n == 1 && jobs.j[0].fmt == base);
         uint32_t mode = jobs.j[0].push[9];
         REQUIRE(selected_shadow(&img, f) == base->shadow && mode == base->mode);
         same++;
         VkFormat shadow = selected_shadow(&img, g);
         bool ok = shadow == alt->shadow && mode == alt->mode;
         if (f == VK_FORMAT_BC4_UNORM_BLOCK || f == VK_FORMAT_BC4_SNORM_BLOCK) {
            memcpy(data + img.bc_lay.comp.base, block, sizeof block);
            mali_bc_ref_run(&jobs.j[0], decode_vector);
            unsigned expected = g == VK_FORMAT_BC4_UNORM_BLOCK ? 147 : 128;
            const uint8_t *plane = data + img.bc_lay.shadow.base;
            REQUIRE(plane[0] == (f == VK_FORMAT_BC4_UNORM_BLOCK ? 147 : 128));
            unsigned different = 0;
            for (unsigned y = 0; y < 4; y++)
               for (unsigned x = 0; x < 4; x++)
                  different += plane[y * img.bc_lay.shadow.lv[0].row + x] != expected;
            printf("BC4 host reference: base byte %u, twin needs %u, different %u/16\n",
                   plane[0], expected, different);
            ok = ok && different == 0;
         }
         printf("%s -> %s  shadow %u/%u  mode %u/%u  %s\n",
                base->name, alt->name, shadow, alt->shadow, mode, alt->mode, ok ? "ok" : "mismatch");
         if (ok) twin++; else wrong++;
         mali_bc_list_free(&jobs);
         free(data);
      }
   }
   printf("same-format controls %u, compatible twins passed %u, mismatches %u\n", same, twin, wrong);
   return wrong != 0;
}
