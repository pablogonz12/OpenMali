/* SPDX-License-Identifier: MIT */
/* Standalone host test. Link mali_cs_emit.c with -ffunction-sections
 * -Wl,--gc-sections,--wrap=realloc,--wrap=free -pthread. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "mali_cs_emit.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static unsigned growths, frees;
static bool fail_growth;
void *__real_realloc(void *, size_t);
void __real_free(void *);

void *__wrap_realloc(void *ptr, size_t size)
{
   growths++;
   return fail_growth ? NULL : __real_realloc(ptr, size);
}

void __wrap_free(void *ptr)
{
   if (ptr)
      frees++;
   __real_free(ptr);
}

static void verify(const struct mali_frame *f, unsigned n, unsigned tag)
{
   CHECK(f->ndraws == n && f->cap >= n);
   for (unsigned i = 0; i < n; i++) {
      const struct mali_rec *r = &f->draws[i];
      CHECK(r->draw_id == i && r->first_instance == tag && r->occ_mode == (i & 1));
   }
}

static void record(struct mali_frame *f, unsigned n, unsigned tag)
{
   for (unsigned i = f->ndraws; i < n; i++) {
      struct mali_rec r = {.draw_id = i, .first_instance = tag, .occ_mode = i & 1};
      CHECK(mali_frame_add_rec(f, &r) == 0);
   }
   verify(f, n, tag);
}

static void finish(struct mali_frame *f, bool released)
{
   unsigned before = frees;
   mali_frame_finish(f);
   CHECK(frees == before + released);
   CHECK(!f->draws && !f->cap && !f->ndraws);
}

int main(void)
{
   struct mali_frame small = {0};
   record(&small, 128, 42);
   struct mali_rec *old = small.draws;
   fail_growth = true;
   CHECK(mali_frame_add_rec(&small, &(struct mali_rec){0}) == -ENOMEM);
   CHECK(small.draws == old && small.cap == 128);
   verify(&small, 128, 42);
   fail_growth = false;
   finish(&small, true);
   record(&small, 2049, 43);
   finish(&small, true);

   /* Keep all three passes live until the end of each recording. */
   const unsigned draws[] = {1800, 900, 300}, caps[] = {2048, 1024, 512};
   struct mali_frame pass[3] = {0};
   for (unsigned run = 0; run < 8; run++) {
      growths = 0;
      for (unsigned p = 0; p < 3; p++) {
         record(&pass[p], draws[p], run * 3 + p);
         CHECK(pass[p].cap == caps[p]);
         for (unsigned j = 0; j < p; j++)
            CHECK(pass[p].draws != pass[j].draws);
      }
      CHECK(growths == (run ? 15 : 24));
      for (unsigned p = 0; p < 3; p++)
         verify(&pass[p], draws[p], run * 3 + p);
      if (run != 7)
         for (unsigned p = 0; p < 3; p++)
            finish(&pass[p], false);
   }

   /* With the last recording still live the FIFO is empty. Fill exactly
    * 4096 records in two slots, then reject a third, smaller list. */
   struct mali_frame extra[5] = {0};
   for (unsigned i = 0; i < 3; i++)
      record(&extra[i], i < 2 ? 1800 : 129, i);
   for (unsigned i = 0; i < 3; i++)
      finish(&extra[i], i == 2);

   /* At 128 records no list is consumed. At 129 both large lists
    * must still be available, with no realloc beyond the small prefix. */
   struct mali_frame held[2] = {0};
   for (unsigned i = 0; i < 2; i++) {
      record(&held[i], 128, i);
      CHECK(held[i].cap == 128);
      fail_growth = true;
      record(&held[i], 129, i);
      fail_growth = false;
      CHECK(held[i].cap == 2048);
   }

   /* Four slots are the other bound, even with ample records left. */
   for (unsigned i = 0; i < 5; i++)
      record(&extra[i], 129, i);
   for (unsigned i = 0; i < 5; i++)
      finish(&extra[i], i == 4);
   for (unsigned i = 0; i < 2; i++)
      finish(&held[i], true);
   for (unsigned i = 0; i < 3; i++)
      finish(&pass[i], true);
   puts("draw recycle: 3000 draws, 24 cold / 15 warm realloc calls, OOM and bounds OK");
   return 0;
}
