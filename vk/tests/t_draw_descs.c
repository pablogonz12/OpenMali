/* SPDX-License-Identifier: MIT */
/* Offline draw descriptor diagnostic for bench_draw_regs.py. Use a dirty
 * CPU arena to compare the complete output of build_draw_descs across
 * packer revisions. Section GC drops unrelated ICD functions. */
#include "mali_cs_emit.c"

#define DRAWS 256
#define BATCHES 1024
enum workload { REBIND, PUSH, IMMEDIATES };
static _Alignas(64) uint8_t bytes[2048 * DRAWS];

static void *alloc_nz(void *u, size_t n, size_t al, uint64_t *va)
{
   size_t *off = u, start = (*off + al - 1) & ~(al - 1);
   if (n > sizeof bytes || start > sizeof bytes - n)
      abort();
   *off = start + n;
   *va = 0x123400000ull + start;
   return bytes + start;
}

static void *alloc_zero(void *u, size_t n, size_t al, uint64_t *va)
{
   return memset(alloc_nz(u, n, al, va), 0, n);
}

static size_t batch(unsigned arch, enum workload mode)
{
   size_t off = 0;
   struct mali_hw hw = {.env.arch = arch, .alloc = alloc_zero, .alloc_nz = alloc_nz, .user = &off};
   struct mali_frame f = {.has_colour = true};
   struct mali_imm imm[] = {{16, 0xdeadbeef}, {18, 123}, {23, 42}, {30, 0x12345678}};
   struct mali_compiled vs = {.bin_size = 512, .preload = 0x9876000000000000ull, .work_reg_count = 32,
                              .vs_secondary_offset = 256, .vs_secondary_work_reg_count = 33,
                              .fau_count = 32, .push_const_bytes = 16};
   struct mali_compiled fs = {.bin_size = 128, .work_reg_count = 36, .fau_count = 32, .push_const_bytes = 8};
   if (mode == IMMEDIATES) {
      vs.imm = fs.imm = imm;
      vs.nimm = fs.nimm = 4;
   }
   struct mali_draw d = {
      .gfx = {.vs = &vs, .fs = &fs, .vs_va = 0x100002000ull, .fs_va = 0x200002000ull, .nattr = 2,
              .push_base = {40, 0}, .attr = {{.pixfmt = KB_PIXFMT_RGBA32F, .stride = 16},
                                             {.pixfmt = KB_PIXFMT_RGBA8, .stride = 4, .binding = 1}}},
      .vb_va = {0x400000, 0x500000}, .vb_size = {2048, 1024}, .nsets = 1, .set_bytes = {64},
      .vp = {0, 0, 1920, 1080, 0, 1},
   };
   struct ddesc out[2];
   for (unsigned i = 0; i < DRAWS; i++) {
      d.dirty = MALI_D_PUSH | (mode == PUSH ? 0 : MALI_D_BIND);
      d.set_va[0] = 0x600000 + (mode == PUSH ? 0 : i * 64);
      d.push[0][0] = i;
      d.push[1][7] = 255 - i;
      struct ddesc *cur = &out[i & 1];
      memset(cur, 0, sizeof *cur);
      if (build_draw_descs(&hw, &f, &d, cur, i ? &d : NULL, i ? &out[1 - (i & 1)] : NULL))
         abort();
   }
   return off;
}

static uint64_t stamp(void)
{
   struct timespec t;
   if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t))
      abort();
   return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int main(void)
{
   const char *names[] = {"rebind", "push", "immediates"};
   for (unsigned arch = 11; arch <= 13; arch += 2)
      for (int mode = REBIND; mode <= IMMEDIATES; mode++) {
         memset(bytes, 0xaa, sizeof bytes);
         size_t size = batch(arch, mode);
         uint64_t t = stamp();
         for (unsigned i = 0; i < BATCHES; i++)
            if (batch(arch, mode) != size)
               abort();
         uint64_t elapsed = stamp() - t;
         if (size % 8 || fwrite(bytes, 1, size, stdout) != size)
            abort();
         fprintf(stderr, "v%u/%s %zu %.3f\n", arch, names[mode], size / 8, (double)elapsed / (DRAWS * BATCHES));
      }
   return fflush(stdout) != 0;
}
