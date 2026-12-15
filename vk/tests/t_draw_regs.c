/* SPDX-License-Identifier: MIT */
/* Offline draw register diagnostic, invoked by bench_draw_regs.py.
 * Include the emitter to exercise its internal register shadow and packing
 * path. Section GC drops unrelated ICD functions. No allocation is timed
 * after the warm-up. No RUN_* jobs are issued. */
#include "mali_cs_emit.c"

#define DRAWS 512
#define BATCHES 2048

enum workload { SCISSOR, REBIND, OFFSETS };

static uint64_t stamp(void)
{
   struct timespec t;
   if (clock_gettime(CLOCK_MONOTONIC, &t))
      abort();
   return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void batch(struct cs *c, const struct mali_env *env, enum workload mode)
{
   struct mali_frame f = {.has_colour = true, .has_zs = true};
   struct mali_compiled vs = {.generic_size_B = 16, .vs_secondary_enable = 1};
   struct mali_compiled fs = {.fs_can_fpk = 1, .fs_writes_colour = 1};
   struct mali_draw d = {
      .gfx = {.vs = &vs, .fs = &fs, .samples = 1, .prim = 8, .depth_test = true},
      .fx = {.set = true, .wmask = 15, .depth_clip = true},
      .vp = {0, 0, 1920, 1080, 0, 1}, .sc = {0, 0, 160, 90}, .sc_set = true,
      .nsets = 2, .ndyn = mode == OFFSETS, .indexed = true, .index_size = 2,
      .index_va = 0x100000, .index_bytes = DRAWS * 12, .count = 6, .instance_count = 1,
   };
   struct ddesc o = {.spd_p = 0x200000, .spd_v = 0x200040, .spd_f = 0x200080,
                     .vst = 0x300000, .fst = 0x300000, .bl = 0x400000, .zsd = 0x400040};
   memset(c->sv, 0, sizeof c->sv);
   c->buf.count = 0;
   for (unsigned i = 0; i < DRAWS; i++) {
      o.static_same = i && mode != REBIND;
      o.dyn_same = i && mode == SCISSOR;
      if (mode != OFFSETS) {
         d.first_index = i * 6;
         d.sc[0] = i % 32 * 54;
         d.sc[1] = i / 32 * 60;
      }
      if (!o.dyn_same)
         o.vst = o.fst = 0x300000 + i * 256;
      if (mode == REBIND) {
         d.fx.blend_en = i & 1;
         d.fx.front_ccw = !!(i & 2);
         d.vp[4] = i % 8 * 0.0625f;
         d.vp[5] = 1 - d.vp[4];
         d.gfx.sample_mask_set = true;
         d.gfx.sample_mask = (uint16_t)~i;
         o.bl = 0x400000 + i * 128;
         o.zsd = o.bl + 64;
      }
      /* Offsets alone reuse every register except SRT pointers after draw 0. */
      emit_draw_regs(c, env, &f, &d, &o, 0x500000, 0x500100, i && mode == OFFSETS);
   }
   if (c->err || c->buf.count < DRAWS)
      abort();
}

int main(void)
{
   struct cs c = {0};
   static const char *names[] = {"scissor", "rebind", "offsets"};
   for (int arch = 11; arch <= 13; arch += 2) {
      struct mali_env env = {.arch = arch, .tf_or = arch == 13 ? 0x40000 : 0};
      for (int mode = SCISSOR; mode <= OFFSETS; mode++) {
         for (int i = 0; i < 32; i++)
            batch(&c, &env, mode);
         uint64_t t = stamp();
         for (int i = 0; i < BATCHES; i++)
            batch(&c, &env, mode);
         uint64_t dt = stamp() - t;
         if (fwrite(c.buf.words, sizeof *c.buf.words, c.buf.count, stdout) != c.buf.count)
            abort();
         fprintf(stderr, "v%d/%s %u %.3f\n", arch, names[mode], c.buf.count, (double)dt / (DRAWS * BATCHES));
      }
   }
   free(c.buf.words);
   return fflush(stdout) != 0;
}
