/* SPDX-License-Identifier: MIT */
/* Compare each stage with a full rebuild from the same draw. */
#include "mali_cs_emit.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define BASE 0x121300000000ull
static _Alignas(64) uint8_t arena[8192];
static size_t off, limit;

static void *alloc_zero(void *user, size_t n, size_t al, uint64_t *va)
{
   size_t start = (off + al - 1) & ~(al - 1);
   if (start > limit || n > limit - start)
      return NULL;
   *va = BASE + start;
   off = start + n;
   return memset(arena + start, 0, n);
}

static uint8_t *block(uint64_t ptr)
{
   uint64_t offset = (ptr & 0x00ffffffffffffffull) - BASE;
   if (offset > sizeof arena - 128 || (offset & 63))
      abort();
   return arena + offset;
}

enum change { SAME, VIEWPORT, BASE_VERTEX, DRAW_ID, PUSH, BOTH, FIXED, PIPE, INSTANCE, INDIRECT, AFTER_INDIRECT };

static int run(unsigned arch, unsigned n, enum change change, bool blend)
{
   off = 0;
   limit = sizeof arena;
   memset(arena, 0xab, limit);
   struct mali_hw hw = {.env.arch = arch, .alloc = alloc_zero};
   struct mali_frame f = {.has_colour = true};
   struct mali_imm imm = {31, 0xbaad2345};
   struct mali_compiled vs = {.bin_size = 128, .fau_count = 32, .push_const_bytes = 16};
   struct mali_compiled fs = {.bin_size = 128, .fau_count = 32, .push_const_bytes = n, .imm = &imm, .nimm = 1};
   struct mali_draw a = {
      .gfx = {.vs = &vs, .fs = &fs, .push_base = {40, 24}, .blend_va = blend ? 0x123400 : 0},
      .fx = {.set = true, .blend_en = blend, .bconst = {1, 2, 3, 4}, .wmask = 15},
      .vp = {0, 0, 960, 720, 0, 1}, .ind_va = change == AFTER_INDIRECT ? 0x800000 : 0,
   };
   struct mali_draw b = a;
   b.ind_va = 0;
   switch (change) {
   case SAME: break;
   case VIEWPORT: b.dirty = MALI_D_VP; b.vp[1] = 4; break;
   case BASE_VERTEX: b.first_vertex = 42; break;
   case DRAW_ID: b.draw_id = 9; break;
   case BOTH: b.push[1][0] = 77; /* fall through */
   case PUSH: b.dirty = MALI_D_PUSH; b.push[0][0] = 123; break;
   case FIXED: b.dirty = MALI_D_FX; b.fx.bconst[0] = 5; break;
   case PIPE: b.dirty = MALI_D_PIPE; b.gfx.fs_va += 64; break;
   case INSTANCE: b.first_instance++; break;
   case INDIRECT: b.ind_va = 0x900000; break;
   case AFTER_INDIRECT: break;
   }
   struct ddesc first = {0}, out = {0}, full = {0};
   CHECK(!build_draw_descs(&hw, &f, &a, &first, NULL, NULL));
   size_t start = off;
   uint8_t saved[128];
   memcpy(saved, block(first.ffau), sizeof saved);
   CHECK(!build_draw_descs(&hw, &f, &b, &out, &a, &first));
   bool reuse = change <= DRAW_ID || (!n && (change == PUSH || change == BOTH));
   CHECK((out.ffau == first.ffau) == reuse);
   CHECK((out.vfau == first.vfau) == (change == SAME));
   CHECK(!memcmp(saved, block(first.ffau), sizeof saved));
   if (reuse)
      CHECK(off - start == (change == SAME ? 0 : 128));
   CHECK(!build_draw_descs(&hw, &f, &b, &full, NULL, NULL));
   CHECK(!memcmp(block(out.vfau), block(full.vfau), 128));
   CHECK(!memcmp(block(out.ffau), block(full.ffau), 128));
   CHECK(!memcmp(block(out.ffau) + 124, &imm.value, 4));
   if (n && change == BOTH)
      CHECK(block(out.ffau)[24] == 77);
   if (change == BOTH) {
      off = start;
      limit = start + 127;
      CHECK(build_draw_descs(&hw, &f, &b, &out, &a, &first) == -ENOMEM);
      off = start;
      limit = start + 128;
      CHECK(build_draw_descs(&hw, &f, &b, &out, &a, &first) == (n ? -ENOMEM : 0));
   }
   return 0;
}

int main(void)
{
   unsigned count = 0;
   for (unsigned arch = 10; arch <= 13; arch++) {
      if (arch == 12) continue;
      kb_v10 = arch == 10;
      for (unsigned n = 0; n <= 16; n += 16)
         for (unsigned b = 0; b < 2; b++)
            for (unsigned i = 0; i <= AFTER_INDIRECT; i++) {
               if (run(arch, n, i, b)) {
                  fprintf(stderr, "v%u push=%u blend=%u case=%u\n", arch, n, b, i);
                  return 1;
               }
               count++;
            }
   }
   printf("fragment FAU: %u cases passed\n", count);
   return 0;
}
