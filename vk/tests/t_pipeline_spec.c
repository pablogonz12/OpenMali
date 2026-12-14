/* SPDX-License-Identifier: MIT */
/* The actual pipeline map adapter, without Mesa or a GPU. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mali_pipeline_spec.h"

static unsigned checks, failures;
#define CHECK(c, ...) do { \
   checks++; \
   if (!(c)) { failures++; fprintf(stderr, "FAIL: "); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } \
} while (0)

struct allocation_log {
   unsigned calls, frees, live, fail_at;
   size_t last_size;
};

static void *VKAPI_PTR
allocate(void *user, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   struct allocation_log *log = user;
   log->calls++;
   log->last_size = size;
   CHECK(scope == VK_SYSTEM_ALLOCATION_SCOPE_COMMAND, "temporary allocation scope");
   CHECK(alignment == 8, "temporary allocation alignment");
   if (log->calls == log->fail_at)
      return NULL;
   void *p = malloc(size);
   if (p)
      log->live++;
   return p;
}

static void VKAPI_PTR
release(void *user, void *memory)
{
   struct allocation_log *log = user;
   CHECK(memory != NULL && log->live > 0, "release owns a live allocation");
   log->frees++;
   log->live--;
   free(memory);
}

static VkAllocationCallbacks
callbacks(struct allocation_log *log)
{
   return (VkAllocationCallbacks){.pUserData = log, .pfnAllocation = allocate, .pfnFree = release};
}

/* IDs absent from a shader are legal. Put the real ID at the end so dropping
 * the tail is observable; reverse the map too, since its order is immaterial. */
static void
make_map(VkSpecializationMapEntry *entries, uint8_t *data, unsigned count, int reverse)
{
   for (unsigned i = 0; i < count; i++) {
      const unsigned slot = reverse ? count - 1 - i : i;
      const unsigned size = 1u << (i % 4);
      entries[slot] = (VkSpecializationMapEntry){i + 1 == count ? 7u : 1000u + i, 8u * i, size};
      for (unsigned b = 0; b < size; b++)
         data[8u * i + b] = (uint8_t)(17u * i + 3u * b + 1u);
   }
}

static void
test_maps(void)
{
   const unsigned counts[] = {0, 1, 31, 32, 33, 96, 257};
   VkSpecializationMapEntry entries[257];
   uint8_t data[257 * 8];
   for (unsigned stage = MALI_STAGE_VERTEX; stage <= MALI_STAGE_COMPUTE; stage++) {
      for (unsigned ci = 0; ci < sizeof counts / sizeof counts[0]; ci++) {
         const unsigned count = counts[ci];
         for (int reverse = 0; reverse < 2; reverse++) {
            struct allocation_log log = {0};
            VkAllocationCallbacks alloc = callbacks(&log);
            struct mali_pipeline_spec storage = {0};
            struct mali_compile_opts opts = {.arch = 13, .stage = stage, .subgroup_size = 16, .xfb_pc = 24};
            make_map(entries, data, count, reverse);
            VkSpecializationInfo info = {count, entries, sizeof data, data};
            CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, &info) == VK_SUCCESS,
                  "stage %u count %u reverse %d accepts complete map", stage, count, reverse);
            CHECK(opts.nspec == count, "stage %u count %u reverse %d preserves %u entries (got %u)", stage, count, reverse, count, opts.nspec);
            CHECK(opts.arch == 13 && opts.stage == stage && opts.subgroup_size == 16 && opts.xfb_pc == 24,
                  "stage %u leaves unrelated compile options unchanged", stage);
            CHECK(log.calls == (count > MALI_SPEC_INLINE), "count %u allocates only above inline capacity", count);
            if (count > MALI_SPEC_INLINE)
               CHECK(log.last_size == count * sizeof(struct mali_spec_entry), "count %u allocates complete map", count);
            if (opts.nspec == count) {
               for (unsigned i = 0; i < count; i++) {
                  const struct mali_spec_entry *actual = &opts.spec[i];
                  CHECK(actual->id == entries[i].constantID && actual->offset == entries[i].offset && actual->size == entries[i].size,
                        "stage %u count %u entry %u retains ID, offset and size", stage, count, i);
                  CHECK(!memcmp((const uint8_t *)opts.spec_data + actual->offset, data + entries[i].offset, entries[i].size),
                        "stage %u count %u entry %u retains value bytes", stage, count, i);
               }
            }
            CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, NULL) == VK_SUCCESS && !opts.nspec && !opts.spec && !opts.spec_data,
                  "next unspecialized stage clears all map fields");
            mali_pipeline_spec_finish(&storage, &alloc);
            CHECK(log.live == 0 && log.calls == log.frees, "stage %u count %u frees overflow storage", stage, count);
            mali_pipeline_spec_finish(&storage, &alloc);
            CHECK(log.live == 0 && !storage.heap && !storage.capacity, "finish can follow an empty map or run twice");
         }
      }
   }
}

static void
test_stage_reuse(void)
{
   struct allocation_log log = {0};
   VkAllocationCallbacks alloc = callbacks(&log);
   struct mali_pipeline_spec storage = {0};
   struct mali_compile_opts opts = {.stage = MALI_STAGE_VERTEX};
   VkSpecializationMapEntry entries[96];
   uint8_t data[96 * 8];
   make_map(entries, data, 96, 0);
   VkSpecializationInfo info = {96, entries, sizeof data, data};
   CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, &info) == VK_SUCCESS && opts.nspec == 96, "large vertex map");
   const struct mali_spec_entry *saved = opts.spec;
   opts.xfb = MALI_XFB_PLAIN;
   CHECK(opts.spec == saved && opts.nspec == 96 && opts.spec[95].id == 7, "plain XFB variant retains vertex specialization");

   opts.stage = MALI_STAGE_FRAGMENT;
   CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, NULL) == VK_SUCCESS && !opts.spec && !opts.nspec, "absent fragment map resets vertex state");
   make_map(entries, data, 33, 1);
   info.mapEntryCount = 33;
   CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, &info) == VK_SUCCESS && opts.nspec == 33, "smaller fragment map is complete");
   CHECK(opts.spec == saved && log.calls == 1, "fragment map reuses sufficient overflow storage");
   CHECK(opts.spec && opts.spec[0].id == 7 && opts.spec[32].id == 1000, "fragment map replaces both ends of previous stage map");

   info.mapEntryCount = 1;
   CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, &info) == VK_SUCCESS && opts.nspec == 1 && opts.spec == storage.local,
         "small fragment map returns to inline storage");
   CHECK(log.calls == 1, "small fragment map needs no further allocation");
   mali_pipeline_spec_finish(&storage, &alloc);
   CHECK(log.calls == 1 && log.frees == 1 && !log.live, "shared stage storage released once");
}

static void
test_allocation_failure(void)
{
   struct allocation_log log = {.fail_at = 1};
   VkAllocationCallbacks alloc = callbacks(&log);
   struct mali_pipeline_spec storage = {0};
   struct mali_compile_opts opts = {0};
   VkSpecializationMapEntry entries[96];
   uint8_t data[96 * 8];
   make_map(entries, data, 96, 0);
   VkSpecializationInfo info = {33, entries, sizeof data, data};
   CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, &info) == VK_ERROR_OUT_OF_HOST_MEMORY, "first overflow allocation returns OOM");
   CHECK(!opts.nspec && !opts.spec && !opts.spec_data && !storage.heap && !log.live, "failed allocation exposes no partial map");

   log.fail_at = 0;
   CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, &info) == VK_SUCCESS && opts.nspec == 33, "overflow allocation can retry");
   struct mali_spec_entry *old = storage.heap;
   log.fail_at = log.calls + 1;
   info.mapEntryCount = 96;
   CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, &info) == VK_ERROR_OUT_OF_HOST_MEMORY, "growing stage allocation returns OOM");
   CHECK(!opts.nspec && !opts.spec && !opts.spec_data && storage.heap == old && storage.capacity == 33 && log.live == 1,
         "failed growth keeps owned memory for cleanup and exposes no partial map");
   mali_pipeline_spec_finish(&storage, &alloc);
   CHECK(!log.live && log.frees == 1, "failed pipeline stage releases prior overflow allocation");

   log.fail_at = 0;
   info.mapEntryCount = 33;
   CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, &info) == VK_SUCCESS, "fresh overflow map after cleanup");
   info.mapEntryCount = 96;
   CHECK(mali_pipeline_spec_set(&storage, &alloc, &opts, &info) == VK_SUCCESS && opts.nspec == 96 && storage.capacity == 96,
         "successful growth preserves complete map");
   CHECK(log.live == 1 && log.frees == 2, "successful growth releases the previous allocation");
   mali_pipeline_spec_finish(&storage, &alloc);
   CHECK(!log.live && log.frees == 3, "successful growth balances all allocations");
}

int
main(void)
{
   test_maps();
   test_stage_reuse();
   test_allocation_failure();
   printf("t_pipeline_spec: %u checks, %u failures\n", checks, failures);
   return failures != 0;
}
