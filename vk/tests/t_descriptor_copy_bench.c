/* SPDX-License-Identifier: MIT */
/* Compiled by test_descriptor_copy.py with the selected production fields.
 * Both copy implementations are separate, unsanitized translation units.
 * Hot-cache helper timing only: no Vulkan entrypoint, GPU or frame timing. */
#include <time.h>

typedef void (*copy_fn)(struct mali_dset *, const VkCopyDescriptorSet *, struct mali_dset *);
void baseline_copy(struct mali_dset *, const VkCopyDescriptorSet *, struct mali_dset *);
void candidate_copy(struct mali_dset *, const VkCopyDescriptorSet *, struct mali_dset *);

struct fixture {
   struct mali_lbinding sb[9], db[9];
   struct mali_dsl sl, dl;
   struct mali_hw_desc in[128], out[128];
   struct mali_dyn_buf din[64], dout[64];
   struct mali_dset src, dst;
   VkCopyDescriptorSet copy;
};

static void
init_fixture(struct fixture *f, uint32_t type, uint32_t count, bool sparse)
{
   const uint32_t stride = mali_desc_stride(type);
   const uint32_t scount[] = {11, 7, 17, 15}, dcount[] = {4, 13, 5, 28};
   const uint32_t sbind[] = {0, 2, 5, 7}, dbind[] = {0, 3, 4, 8};
   memset(f, 0, sizeof(*f));
   for (unsigned k = 0; k < 9; k++) f->sb[k].type = f->db[k].type = MALI_DT_NONE;
   for (unsigned k = 0, si = 0, di = 0; k < (sparse ? 4u : 1u); k++) {
      f->sb[sbind[k]] = (struct mali_lbinding){ .type = type, .count = sparse ? scount[k] : 50,
         .slot = (si + 2 * k + 1) * stride, .stride = stride, .dyn_idx = si + 2 * k + 1, .imm_off = MALI_NO_IMM_SAMPLER };
      f->db[dbind[k]] = (struct mali_lbinding){ .type = type, .count = sparse ? dcount[k] : 50,
         .slot = (di + 2 * k + 1) * stride, .stride = stride, .dyn_idx = di + 2 * k + 1, .imm_off = MALI_NO_IMM_SAMPLER };
      si += scount[k]; di += dcount[k];
   }
   f->sl = (struct mali_dsl){ .nbindings = 9, .b = f->sb };
   f->dl = (struct mali_dsl){ .nbindings = 9, .b = f->db };
   for (unsigned k = 0; k < 128; k++) memset(&f->in[k], k + 1, sizeof(f->in[k]));
   for (unsigned k = 0; k < 64; k++) f->din[k] = (struct mali_dyn_buf){0x1000 + k * 256, 96 + k};
   f->src = (struct mali_dset){ .layout = &f->sl, .cpu = (uint8_t *)f->in, .dyn = f->din, .wrote_full = true,
      .wrote = {(struct mali_memory *)(void *)&f->src}, .nwrote = 1 };
   f->dst = (struct mali_dset){ .layout = &f->dl, .cpu = (uint8_t *)f->out, .dyn = f->dout,
      .wrote = {(struct mali_memory *)(void *)&f->dst}, .nwrote = 1 };
   f->copy = (VkCopyDescriptorSet){ .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, .srcArrayElement = 2,
      .dstArrayElement = 3, .descriptorCount = count };
}

static uint64_t
checksum(const struct fixture *f)
{
   uint64_t sum = 0;
   for (unsigned k = 0; k < 128; k++)
      for (unsigned w = 0; w < 8; w++) sum = sum * 33 + f->out[k].w[w];
   for (unsigned k = 0; k < 64; k++) sum = sum * 33 + f->dout[k].va + f->dout[k].size;
   return sum;
}

static double
measure(copy_fn copy, struct fixture *f)
{
   const unsigned iterations = 500000;
   struct timespec start, stop;
   clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &start);
   for (unsigned i = 0; i < iterations; i++) copy(&f->dst, &f->copy, &f->src);
   clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &stop);
   return ((stop.tv_sec - start.tv_sec) * 1e9 + stop.tv_nsec - start.tv_nsec) / iterations;
}

int
main(void)
{
   static const struct { const char *name; uint32_t type, count; bool sparse; } cases[] = {
      {"sampled sparse 32", MALI_DT_SAMPLED_IMAGE, 32, true},
      {"combined sparse 32", MALI_DT_COMBINED_IMAGE_SAMPLER, 32, true},
      {"dynamic sparse 32", MALI_DT_UNIFORM_BUFFER_DYNAMIC, 32, true},
      {"storage sparse 32", MALI_DT_STORAGE_BUFFER, 32, true},
      {"sampled array 16", MALI_DT_SAMPLED_IMAGE, 16, false},
      {"combined array 16", MALI_DT_COMBINED_IMAGE_SAMPLER, 16, false},
      {"dynamic array 16", MALI_DT_UNIFORM_BUFFER_DYNAMIC, 16, false},
      {"storage array 16", MALI_DT_STORAGE_BUFFER, 16, false},
      {"sampled single", MALI_DT_SAMPLED_IMAGE, 1, false},
      {"combined single", MALI_DT_COMBINED_IMAGE_SAMPLER, 1, false},
      {"dynamic single", MALI_DT_UNIFORM_BUFFER_DYNAMIC, 1, false},
      {"storage single", MALI_DT_STORAGE_BUFFER, 1, false},
   };
   for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
      /* Give both implementations identical cache-line offsets. */
      _Alignas(64) struct fixture old, next;
      init_fixture(&old, cases[c].type, cases[c].count, cases[c].sparse);
      init_fixture(&next, cases[c].type, cases[c].count, cases[c].sparse);
      for (unsigned k = 0; k < 20000; k++) {
         baseline_copy(&old.dst, &old.copy, &old.src);
         candidate_copy(&next.dst, &next.copy, &next.src);
      }
      for (unsigned r = 0; r < 7; r++) {
         double base, candidate;
         if (r & 1) { candidate = measure(candidate_copy, &next); base = measure(baseline_copy, &old); }
         else { base = measure(baseline_copy, &old); candidate = measure(candidate_copy, &next); }
         if (memcmp(old.out, next.out, sizeof(old.out)) || memcmp(old.dout, next.dout, sizeof(old.dout))) {
            fprintf(stderr, "FAIL: %s bytes differ\n", cases[c].name);
            return 1;
         }
         printf("{\"case\":\"%s\",\"pair\":%u,\"iterations\":500000,\"baseline_ns\":%.3f,"
                "\"candidate_ns\":%.3f,\"checksum\":%llu}\n", cases[c].name, r, base, candidate,
                (unsigned long long)checksum(&next));
      }
   }
   return 0;
}
