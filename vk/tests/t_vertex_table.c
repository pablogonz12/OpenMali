/* SPDX-License-Identifier: MIT */
/* Include the real emitter to observe the vertex table before submission.
 * Two different arena fill patterns must give the same complete table. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *table;
static size_t table_size;
static unsigned long long table_clear_bytes;
static void *track_clear(void *dst, int value, size_t size)
{
   if (dst == table && !value && size == table_size)
      table_clear_bytes += size;
   return memset(dst, value, size);
}

#define memset track_clear
#include "mali_cs_emit.c"
#undef memset

static _Alignas(64) uint8_t arena[4096];
static size_t used;

static void *reserve(void *u, size_t size, size_t alignment, uint64_t *va)
{
   size_t start = (used + alignment - 1) & ~(alignment - 1);
   if (start > sizeof arena || size > sizeof arena - start)
      abort();
   used = start + size;
   *va = 0x100000000ull + start;
   if (size == table_size)
      table = arena + start;
   return arena + start;
}

static void *zero(void *u, size_t size, size_t alignment, uint64_t *va)
{
   return memset(reserve(u, size, alignment, va), 0, size);
}

static int check_table(unsigned arch, unsigned count, unsigned highest, unsigned flags)
{
   struct mali_hw hw = {.env.arch = arch, .alloc = zero, .alloc_nz = reserve};
   struct mali_frame f = {.has_colour = true};
   struct mali_compiled shader = {.bin_size = 128, .work_reg_count = 32, .fau_count = 32};
   struct mali_draw d = {
      .gfx = {.vs = &shader, .fs = &shader, .vs_va = 0x200000, .fs_va = 0x300000,
              .nattr = count, .dyn_stride = flags & 1},
      .first_instance = 3, .ind_va = (flags & 2) ? 0x400000 : 0,
      .vp = {0, 0, 640, 480, 0, 1},
   };
   for (unsigned i = 0; i < count; i++) {
      d.gfx.attr[i] = (struct mali_attr){
         .pixfmt = KB_PIXFMT_RGBA32F, .binding = i ? i % (highest + 1) : highest,
         .stride = 16, .offset = i * 4, .instance = !!(flags & 4),
         .zero_div = !!(flags & 8), .divisor = 3,
      };
   }
   for (unsigned i = 0; i < MALI_MAX_VB; i++) {
      d.vb_va[i] = 0x100000000ull + 4096 * i;
      d.vb_size[i] = 2048 - i;
      d.vb_stride[i] = 8 * (i + 1);
   }
   uint8_t reference[(KB_VS_ATTRS + 1 + MALI_MAX_VB) * KB_DESC_SET_STRIDE];
   size_t size = (KB_VS_ATTRS + 1 + (count ? highest + 1 : 1)) * KB_DESC_SET_STRIDE;
   for (unsigned i = 0; i < 2; i++) {
      memset(arena, i ? 0xa5 : 0, sizeof arena);
      used = 0;
      table = NULL;
      table_size = size;
      struct ddesc out = {0};
      if (build_draw_descs(&hw, &f, &d, &out, NULL, NULL) || !out.vsset || out.vsset != table)
         return 1;
      if (!i)
         memcpy(reference, out.vsset, size);
      else if (memcmp(reference, out.vsset, size))
         return 1;
      for (size_t j = MALI_DUMMY_SAMPLER_IDX * KB_DESC_SET_STRIDE;
           j < (MALI_DUMMY_SAMPLER_IDX + (count ? 1 : 2)) * KB_DESC_SET_STRIDE; j++)
         if (out.vsset[j])
            return 1;
   }
   return 0;
}

int main(int argc, char **argv)
{
   unsigned cases = 0;
   for (unsigned arch = 10; arch <= 13; arch++) {
      if (arch == 12) continue;
      for (unsigned count = 0; count <= KB_VS_ATTRS; count++)
         for (unsigned last = 0; last < (count ? MALI_MAX_VB : 1); last++)
            for (unsigned flags = 0; flags < 16; flags++) {
               if (check_table(arch, count, last, flags)) {
                  fprintf(stderr, "vertex table mismatch v%u attrs=%u last=%u flags=%u\n", arch, count, last, flags);
                  return 1;
               }
               cases++;
            }
   }
   printf("vertex table cases=%u bulk clear bytes=%llu\n", cases, table_clear_bytes);
   return table_clear_bytes && !(argc == 2 && !strcmp(argv[1], "--allow-preclear"));
}
