/* SPDX-License-Identifier: MIT */
/* Compare each descriptor reuse decision with a full, independent rebuild.
 * Include the emitter to exercise build_draw_descs like t_draw_descs.c. */
#include "mali_cs_emit.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define BASE 0x121300000000ull
static _Alignas(64) uint8_t arena[8192];

static void *alloc_nz(void *u, size_t n, size_t al, uint64_t *va)
{
   size_t *off = u, start = (*off + al - 1) & ~(al - 1);
   if (start > sizeof arena || n > sizeof arena - start)
      abort();
   *off = start + n;
   *va = BASE + start;
   return arena + start;
}

static void *alloc_zero(void *u, size_t n, size_t al, uint64_t *va)
{
   return memset(alloc_nz(u, n, al, va), 0, n);
}

static uint64_t address(const uint32_t *r)
{
   return ((uint64_t)(r[1] & 0xffffff) << 32) | r[0];
}

enum change { SAME, SET, PUSH_SET, DYNAMIC, ADD_DYNAMIC, VERTEX, PIPE, FIXED, INSTANCE, INDIRECT, AFTER_INDIRECT };
static const struct {
   unsigned dirty;
   bool reuse_static, reuse_table, reuse_fau;
} cases[] = {
   [SAME]           = {0,                         true,  true,  true},
   [SET]            = {MALI_D_SETS,               true,  false, true},
   [PUSH_SET]       = {MALI_D_SETS | MALI_D_PUSH, true,  false, false},
   [DYNAMIC]        = {MALI_D_DYNBUF,             true,  false, true},
   [ADD_DYNAMIC]    = {MALI_D_SETS | MALI_D_DYNBUF, true, false, true},
   [VERTEX]         = {MALI_D_SETS | MALI_D_VB,   false, false, false},
   [PIPE]           = {MALI_D_SETS | MALI_D_PIPE, false, false, false},
   [FIXED]          = {MALI_D_SETS | MALI_D_FX,   false, false, false},
   [INSTANCE]       = {MALI_D_SETS,               false, false, false},
   [INDIRECT]       = {MALI_D_SETS,               false, false, false},
   [AFTER_INDIRECT] = {MALI_D_SETS,               false, false, false},
};

static int test(unsigned arch, unsigned i)
{
   size_t off = 0;
   memset(arena, 0xab, sizeof arena);
   struct mali_hw hw = {.env.arch = arch, .alloc = alloc_zero, .alloc_nz = alloc_nz, .user = &off};
   struct mali_frame f = {.has_colour = true};
   struct mali_compiled vs = {.bin_size = 128, .fau_count = 16, .push_const_bytes = 16}, fs = vs;
   struct mali_draw a = {
      .gfx = {.vs = &vs, .fs = &fs, .push_base = {40, 0}, .dyn_stride = true, .nattr = 1,
              .attr = {{.pixfmt = KB_PIXFMT_RGBA8, .instance = true, .divisor = 3}}},
      .vb_va = {0x400000}, .vb_size = {2048}, .vb_stride = {16}, .vp = {0, 0, 960, 720, 0, 1},
      .nsets = 1, .set_va = {0x600000}, .set_bytes = {64}, .ndyn = i == DYNAMIC,
      .ind_va = i == AFTER_INDIRECT ? 0x800000 : 0,
   };
   struct mali_draw b = a;
   b.dirty = cases[i].dirty;
   if (b.dirty & MALI_D_SETS) { b.set_va[0] += 64; b.set_bytes[0] = 128; }
   if (i == PUSH_SET) b.push[0][0] = 5;
   if (i == DYNAMIC || i == ADD_DYNAMIC) { b.ndyn = 1; b.dyn_desc[0][0] = 123; }
   if (i == VERTEX) b.vb_stride[0] = 32;
   if (i == PIPE) b.gfx.attr[0].offset = 8;
   if (i == FIXED) b.fx.front_ccw = true;
   if (i == INSTANCE) b.first_instance = 7;
   b.ind_va = i == INDIRECT ? 0x900000 : 0;

   struct ddesc first = {0}, out = {0}, full = {0};
   CHECK(!build_draw_descs(&hw, &f, &a, &first, NULL, NULL));
   CHECK(!build_draw_descs(&hw, &f, &b, &out, &a, &first));
   CHECK(!build_draw_descs(&hw, &f, &b, &full, NULL, NULL));
   CHECK(out.static_same == cases[i].reuse_static && out.dyn_same == cases[i].reuse_table);
   CHECK((out.vsset == first.vsset) == cases[i].reuse_static);
   CHECK((out.vst == first.vst) == cases[i].reuse_table);
   CHECK((out.vfau_va == first.vfau_va) == cases[i].reuse_fau);
   CHECK(!memcmp(out.vsset, full.vsset, (KB_VS_ATTRS + 2) * KB_DESC_SET_STRIDE));
   CHECK(!memcmp(arena + (out.vfau_va - BASE), arena + (full.vfau_va - BASE), 64));
   const uint32_t *srt = (const uint32_t *)(arena + (out.vst - BASE));
   CHECK(address(srt) == out.vsset_va && out.vsset == arena + (out.vsset_va - BASE));
   CHECK(address(srt + 4) == b.set_va[0] && srt[6] == b.set_bytes[0]);
   if (b.ndyn) {
      uint64_t va = address(srt + 4 * MALI_DYN_TABLE);
      CHECK(va >= BASE && va - BASE <= sizeof arena - KB_DESC_SET_STRIDE);
      CHECK(!memcmp(arena + (va - BASE), b.dyn_desc[0], KB_DESC_SET_STRIDE));
   }

   /* On a set switch, reissue both stage pointers even on the short register path.
    * The shadow should suppress precisely the same words on the full path. */
   if (i == SET || i == PUSH_SET) {
      struct dwp prev;
      dwp_of(&prev, &a);
      CHECK(same_draw_words(&prev, &b));
      struct cs fast = {0}, slow = {0};
      emit_draw_regs(&fast, &hw.env, &f, &a, &first, 0x500000, 0x500100, false);
      emit_draw_regs(&slow, &hw.env, &f, &a, &first, 0x500000, 0x500100, false);
      unsigned n = fast.n;
      emit_draw_regs(&fast, &hw.env, &f, &b, &out, 0x500000, 0x500100, true);
      emit_draw_regs(&slow, &hw.env, &f, &b, &out, 0x500000, 0x500100, false);
      CHECK(!fast.err && !slow.err && fast.n == n + 2 && fast.n == slow.n);
      CHECK(!memcmp(fast.v, slow.v, fast.n * sizeof *fast.v));
      uint64_t ptr = kb_draw_srt_ptr(out.vst, 1 + b.nsets);
      unsigned vs_reg = arch == 13 ? KB13_IDVS_VERTEX_SRT : KB_IDVS_VERTEX_SRT;
      unsigned fs_reg = arch == 13 ? KB13_IDVS_FRAGMENT_SRT : KB_IDVS_FRAGMENT_SRT;
      CHECK(fast.v[n] == kb_cs_move48(vs_reg, ptr) && fast.v[n + 1] == kb_cs_move48(fs_reg, ptr));
      free(fast.v);
      free(slow.v);
      b.index_va += 64;
      CHECK(!same_draw_words(&prev, &b));
      b.index_va = a.index_va;
      b.dirty |= MALI_D_SC;
      CHECK(!same_draw_words(&prev, &b));
   }
   return 0;
}

int main(void)
{
   const unsigned arch[] = {10, 11, 13};
   for (unsigned a = 0; a < 3; a++) {
      kb_v10 = arch[a] == 10;
      for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++)
         if (test(arch[a], i)) {
            fprintf(stderr, "set reuse failed v%u case %u\n", arch[a], i);
            return 1;
         }
   }
   puts("set reuse: PASS");
   return 0;
}
