/* SPDX-License-Identifier: MIT */
#include "mali_fprof.h"

#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
   if (!(condition)) { \
      fprintf(stderr, "frameprof WSI: line %d: %s\n", __LINE__, #condition); \
      return EXIT_FAILURE; \
   } \
} while (0)

int
main(void)
{
   FILE *log = tmpfile();
   CHECK(log);
   struct mali_fprof p = {.on = true, .out = log};
   uint64_t first_image_ns = 8000;
   uint64_t second_image_ns = 12000;
   uint64_t other_chain_image_ns = 4000;

   /* Both images are acquired before presenting either. Their present order can differ from acquire order. */
   mali_fprof_wsi_begin(&p);
   mali_fprof_wsi_take_acquire(&p, &second_image_ns);
   mali_fprof_wsi(&p, MALI_FPROF_WSI_CALL, 2000);
   CHECK(p.last_wsi_ns[MALI_FPROF_WSI_ACQUIRE] == 12000);
   CHECK(second_image_ns == 0 && first_image_ns == 8000);

   /* The profiler must report zero if a present has no new sample for its image. */
   mali_fprof_wsi_begin(&p);
   mali_fprof_wsi_take_acquire(&p, &second_image_ns);
   CHECK(p.last_wsi_ns[MALI_FPROF_WSI_ACQUIRE] == 0);
   CHECK(p.last_wsi_ns[MALI_FPROF_WSI_CALL] == 0);
   CHECK(first_image_ns == 8000);

   /* A single present can include acquired images from multiple swapchains. */
   mali_fprof_wsi_begin(&p);
   mali_fprof_wsi_take_acquire(&p, &first_image_ns);
   mali_fprof_wsi_take_acquire(&p, &other_chain_image_ns);
   CHECK(p.last_wsi_ns[MALI_FPROF_WSI_ACQUIRE] == 12000);
   CHECK(first_image_ns == 0 && other_chain_image_ns == 0);

   mali_fprof_finish(&p);
   rewind(log);
   char line[256];
   CHECK(fgets(line, sizeof line, log));
   CHECK(strstr(line, " wsi_avg_us=8.0/0.0/0.0/0.0/0.0/0.7\n"));
   fclose(log);
   puts("ok: frameprof WSI acquire sample ownership and summary");
   return EXIT_SUCCESS;
}
