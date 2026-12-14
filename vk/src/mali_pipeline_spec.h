/* SPDX-License-Identifier: MIT */
/* Pipeline specialization storage. The inline capacity is an allocation
 * optimization, not a limit on VkSpecializationInfo::mapEntryCount. */
#pragma once

#include <stdint.h>
#include <vulkan/vulkan_core.h>

#include "mali_compile.h"

#define MALI_SPEC_INLINE 32u

struct mali_pipeline_spec {
   struct mali_spec_entry local[MALI_SPEC_INLINE];
   struct mali_spec_entry *heap;
   uint32_t capacity;
};

static inline void
mali_pipeline_spec_finish(struct mali_pipeline_spec *storage, const VkAllocationCallbacks *alloc)
{
   if (storage->heap)
      alloc->pfnFree(alloc->pUserData, storage->heap);
   storage->heap = NULL;
   storage->capacity = 0;
}

/* Reuse storage between synchronous stage compilations. On allocation failure
 * leave any previous heap owned by storage, but give the caller no partial map.
 * Pass the pipeline creation allocator, or the device allocator when absent. */
static inline VkResult
mali_pipeline_spec_set(struct mali_pipeline_spec *storage, const VkAllocationCallbacks *alloc,
                       struct mali_compile_opts *opts, const VkSpecializationInfo *info)
{
   opts->nspec = 0;
   opts->spec = NULL;
   opts->spec_data = NULL;
   if (!info || !info->mapEntryCount || !info->pData)
      return VK_SUCCESS;

   const size_t count = info->mapEntryCount;
   if (count > MALI_SPEC_INLINE && count > storage->capacity) {
      if (count > SIZE_MAX / sizeof(struct mali_spec_entry))
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      struct mali_spec_entry *heap = alloc->pfnAllocation(alloc->pUserData,
         count * sizeof(*heap), 8, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
      if (!heap)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      if (storage->heap)
         alloc->pfnFree(alloc->pUserData, storage->heap);
      storage->heap = heap;
      storage->capacity = info->mapEntryCount;
   }

   struct mali_spec_entry *entries = count > MALI_SPEC_INLINE ? storage->heap : storage->local;
   for (uint32_t i = 0; i < info->mapEntryCount; i++) {
      const VkSpecializationMapEntry *e = &info->pMapEntries[i];
      /* Retain the old helper's handling of invalid ranges without overflowing
       * the offset + size check. Valid scalar specializations fit uint32_t. */
      if (!e->size || e->offset >= info->dataSize || e->size > info->dataSize - e->offset || e->size > UINT32_MAX)
         continue;
      entries[opts->nspec++] = (struct mali_spec_entry){e->constantID, e->offset, (uint32_t)e->size};
   }
   opts->spec = opts->nspec ? entries : NULL;
   opts->spec_data = info->pData;
   return VK_SUCCESS;
}
