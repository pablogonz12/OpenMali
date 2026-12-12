/* SPDX-License-Identifier: MIT */
#ifndef MALI_META_UPLOAD_H
#define MALI_META_UPLOAD_H

#include <errno.h>
#include <string.h>
#include "mali_backend.h"
#include "mali_meta.h"

/* One upload per compute and preload fragment shader, plus the shared
 * preload vertex shader. These VAs stay live until device teardown. */
#define MALI_META_UPLOADS (MALI_META_NSHADERS + MALI_PRELOAD_FS_SLOTS + 1)

struct mali_meta_uploads {
   struct mali_bo bo[MALI_META_UPLOADS];
   uint32_t size[MALI_META_UPLOADS];
   unsigned count;
};

/* The caller holds the meta cache lock. Rebinding can request a previously
 * uploaded binary even when every slot is occupied. */
static inline int
mali_meta_upload(struct mali_meta_uploads *uploads, const struct mali_backend_ops *be, struct mali_kdev *k,
                 const uint8_t *bin, uint32_t size, uint64_t *va)
{
   for (unsigned i = 0; i < uploads->count; i++) {
      if (uploads->size[i] == size && !memcmp(uploads->bo[i].cpu, bin, size)) {
         *va = uploads->bo[i].gpu_va;
         return 0;
      }
   }
   if (uploads->count >= MALI_META_UPLOADS)
      return -ENOMEM;

   struct mali_bo *bo = &uploads->bo[uploads->count];
   if (be->bo_alloc(k, size, MALI_BO_EXEC, bo))
      return -ENOMEM;
   memcpy(bo->cpu, bin, size);
   *va = bo->gpu_va;
   uploads->size[uploads->count++] = size;
   return 0;
}

static inline void
mali_meta_uploads_finish(struct mali_meta_uploads *uploads, const struct mali_backend_ops *be, struct mali_kdev *k)
{
   for (unsigned i = 0; i < uploads->count; i++)
      be->bo_free(k, &uploads->bo[i]);
   uploads->count = 0;
}

#endif
