/* SPDX-License-Identifier: MIT */
#ifndef MALI_PIXEL_HIST_H
#define MALI_PIXEL_HIST_H
#include <stdint.h>
#define MALI_PIXEL_BUCKETS 64
enum mali_pixel_load { MALI_PIXEL_NONE, MALI_PIXEL_LOAD, MALI_PIXEL_CLEAR, MALI_PIXEL_DONTCARE };
struct mali_pixel_bucket {
   uint32_t fw, fh, rw, rh, samples, load;
   uint64_t count, px;
};
struct mali_pixel_hist {
   struct mali_pixel_bucket b[MALI_PIXEL_BUCKETS];
   uint64_t other_count, other_px;
};
static inline void
mali_pixel_hist_add(struct mali_pixel_hist *hist, const struct mali_pixel_bucket *v)
{
   uint32_t h = v->fw * 17u + v->fh * 31u + v->rw * 43u + v->rh * 59u + v->load * 71u + v->samples * 79u;
   for (unsigned n = 0; n < MALI_PIXEL_BUCKETS; n++) {
      struct mali_pixel_bucket *b = &hist->b[(h + n) % MALI_PIXEL_BUCKETS];
      if (!b->count) { *b = *v; return; }
      if (b->fw == v->fw && b->fh == v->fh && b->rw == v->rw && b->rh == v->rh &&
          b->samples == v->samples && b->load == v->load) {
         b->count += v->count; b->px += v->px; return;
      }
   }
   hist->other_count += v->count;
   hist->other_px += v->px;
}
#endif
