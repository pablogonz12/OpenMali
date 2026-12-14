/* SPDX-License-Identifier: MIT */
/* Production map/unmap/cache functions with recording-only backend callbacks.
 * Mesa object/device infrastructure is a seam. No cache instruction or ioctl runs. */
#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "mali_backend.h"

struct vk_device_memory {
   VkDeviceSize size;
   VkExternalMemoryHandleTypeFlags import_handle_type, export_handle_types;
};
struct mali_mem_binding;
#include "memory_layout.inc"

struct event { const struct mali_bo *bo; uint64_t off, len; bool invalidate; };
struct mali_kdev {
   struct event events[64];
   unsigned count, dirty, touches, unmaps;
   const struct mali_bo *last_dirty;
   bool fail_touch, require_dirty;
};
struct vk_device { bool lost; };
struct mali_physical_device { const struct mali_backend_ops *backend; };
struct mali_device { struct vk_device vk; struct mali_physical_device *pdev; struct mali_kdev *kdev; };
static unsigned checks, failures, traces;
#define CHECK(c, ...) do { checks++; if (!(c)) { if (failures++ < 8) { \
   fprintf(stderr, "FAIL: "); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (void *)(uintptr_t)(handle)

static struct mali_physical_device *mali_device_pdev(struct mali_device *dev) { return dev->pdev; }
static VkResult vk_error(struct mali_device *dev, VkResult result) { return result; }
static VkResult vk_device_set_lost(struct vk_device *dev, const char *why)
{
   dev->lost = true;
   return VK_ERROR_DEVICE_LOST;
}
/* Allocation-size resolver seam. Its current-mapping ignorance is intentional:
 * the pinned Mesa helper has this contract, and the production fix must not use
 * it to interpret VkMappedMemoryRange::VK_WHOLE_SIZE. */
static uint64_t vk_device_memory_range(const struct vk_device_memory *mem, uint64_t off, uint64_t size)
{
   assert(off <= mem->size);
   uint64_t available = mem->size - off;
   assert(size == VK_WHOLE_SIZE || size <= available);
   return size < available ? size : available;
}

#include "memory_path.inc"

static void record_cache(struct mali_kdev *k, const struct mali_bo *bo, size_t off, size_t len, bool invalidate)
{
   CHECK(k->count < 64, "cache callback bound");
   if (k->count < 64) k->events[k->count++] = (struct event){bo, off, len, invalidate};
   if (!invalidate && k->require_dirty) CHECK(k->last_dirty == bo, "dirty mark precedes its cache span");
}
static void record_dirty(struct mali_kdev *k, struct mali_bo *bo) { k->dirty++; k->last_dirty = bo; }
static int record_touch(struct mali_kdev *k, struct mali_bo *bo) { k->touches++; return k->fail_touch ? -1 : 0; }
static void record_unmap(struct mali_kdev *k, struct mali_bo *bo) { k->unmaps++; }
static struct mali_backend_ops backend = {
   .bo_cache = record_cache, .bo_host_dirty = record_dirty,
   .bo_host_touch = record_touch, .bo_host_unmap = record_unmap,
};
static struct mali_kdev k;
static struct mali_physical_device physical = {&backend};
static struct mali_device device = {.pdev = &physical, .kdev = &k};
static _Alignas(4096) unsigned char storage[3][65536];
struct fixture { struct mali_memory mem; uint64_t begin, end; };
static VkDevice dev_handle(void) { return (VkDevice)(uintptr_t)&device; }
static VkDeviceMemory mem_handle(struct fixture *f) { return (VkDeviceMemory)(uintptr_t)&f->mem; }
static void reset_trace(void)
{
   k.count = k.dirty = 0;
   k.last_dirty = NULL;
   k.require_dirty = backend.bo_host_dirty != NULL;
}
static void init(struct fixture *f, unsigned id, uint64_t size, uint32_t flags)
{
   memset(f, 0, sizeof *f);
   f->mem.vk.size = size;
   f->mem.bo = (struct mali_bo){.gpu_va = id, .cpu = storage[id], .size = (size + 4095) & ~UINT64_C(4095),
                               .flags = flags, .dmabuf_fd = -1};
}
static void map(struct fixture *f, uint64_t off, uint64_t size)
{
   /* Nonzero offsets stay within the real small backing array. Large arithmetic
    * fixtures map at offset zero, then only record numeric cache ranges. */
   assert(off < sizeof storage[0]);
   void *p = NULL;
   unsigned touches = k.touches;
   VkResult result = mali_MapMemory(dev_handle(), mem_handle(f), off, size, 0, &p);
   CHECK(result == VK_SUCCESS && p == (char *)f->mem.bo.cpu + off && f->mem.mapped,
         "map at %" PRIu64 " size %" PRIu64, off, size);
   CHECK(k.touches == touches + 1, "map touches backend once");
   f->begin = off;
   f->end = size == VK_WHOLE_SIZE ? f->mem.vk.size : off + size;
}
static void unmap(struct fixture *f)
{
   unsigned unmaps = k.unmaps;
   mali_UnmapMemory(dev_handle(), mem_handle(f));
   CHECK(!f->mem.mapped && k.unmaps == unmaps + 1, "unmap resets state and notifies backend once");
}
static VkMappedMemoryRange range(struct fixture *f, uint64_t off, uint64_t size)
{
   return (VkMappedMemoryRange){.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                               .memory = mem_handle(f), .offset = off, .size = size};
}
static void run(const VkMappedMemoryRange *r, unsigned n, bool invalidate)
{
   reset_trace();
   traces++;
   VkResult result = invalidate ? mali_InvalidateMappedMemoryRanges(dev_handle(), n, r) :
                                 mali_FlushMappedMemoryRanges(dev_handle(), n, r);
   CHECK(result == VK_SUCCESS, "cache call succeeds");
   CHECK(k.dirty == ((!invalidate && backend.bo_host_dirty) ? k.count : 0), "dirty callbacks match flush spans");
   for (unsigned i = 0; i < k.count; i++) CHECK(k.events[i].invalidate == invalidate, "cache direction");
}
static void expect_span(unsigned i, struct fixture *f, uint64_t off, uint64_t len)
{
   CHECK(i < k.count, "missing span %u", i);
   if (i < k.count) CHECK(k.events[i].bo == &f->mem.bo && k.events[i].off == off && k.events[i].len == len,
                        "span %u: got off=%" PRIu64 " len=%" PRIu64 ", want off=%" PRIu64 " len=%" PRIu64,
                        i, k.events[i].off, k.events[i].len, off, len);
}
static void one_range(struct fixture *f, uint64_t off, uint64_t size, uint64_t length)
{
   VkMappedMemoryRange r = range(f, off, size);
   for (unsigned inv = 0; inv < 2; inv++) {
      run(&r, 1, inv);
      CHECK(k.count == 1, "one range emits one span");
      expect_span(0, f, off, length);
   }
}
static void bounds(void)
{
   struct fixture f;
   init(&f, 0, 65536, MALI_BO_CACHED);
   map(&f, 4096, 4096);
   one_range(&f, 4096, VK_WHOLE_SIZE, 4096);
   one_range(&f, 4160, VK_WHOLE_SIZE, 4032);
   one_range(&f, 4160, 64, 64);
   one_range(&f, 4160, 0, 0);
   unmap(&f);
   map(&f, 8192, 128);
   one_range(&f, 8192, VK_WHOLE_SIZE, 128);
   unmap(&f);
   map(&f, 0, 64);
   one_range(&f, 0, VK_WHOLE_SIZE, 64);
   unmap(&f);
   map(&f, 65472, VK_WHOLE_SIZE);
   one_range(&f, 65472, VK_WHOLE_SIZE, 64);
   unmap(&f);
   map(&f, 17, 239); /* Mapping starts need not be atom-aligned; the cache range must be. */
   one_range(&f, 64, VK_WHOLE_SIZE, 192);
   unmap(&f);
   init(&f, 0, 4033, MALI_BO_CACHED);
   map(&f, 3968, VK_WHOLE_SIZE);
   one_range(&f, 4032, VK_WHOLE_SIZE, 64); /* allocation tail includes its final cache line */
   unmap(&f);
   init(&f, 0, UINT64_C(6) << 30, MALI_BO_CACHED);
   map(&f, 0, (UINT64_C(4) << 30) + 128);
   one_range(&f, UINT64_C(4) << 30, VK_WHOLE_SIZE, 128);
   unmap(&f);
   init(&f, 0, 4096, MALI_BO_CACHED);
   k.fail_touch = true;
   void *p = NULL;
   CHECK(mali_MapMemory(dev_handle(), mem_handle(&f), 64, 128, 0, &p) == VK_ERROR_DEVICE_LOST &&
         !p && !f.mem.mapped && device.vk.lost, "failed backend map does not publish mapping");
   k.fail_touch = false;
   device.vk.lost = false; /* following fixtures use a fresh mocked device state */
}
static void coalescing(void)
{
   struct fixture f[2];
   init(&f[0], 0, 4096, MALI_BO_CACHED);
   init(&f[1], 1, 4096, MALI_BO_CACHED);
   map(&f[0], 0, VK_WHOLE_SIZE);
   map(&f[1], 0, VK_WHOLE_SIZE);
   VkMappedMemoryRange r[32];
   for (unsigned inv = 0; inv < 2; inv++) {
      for (unsigned shape = 0; shape < 3; shape++) {
         for (unsigned i = 0; i < 32; i++) r[i] = range(&f[0], shape == 0 ? i * 64 : shape == 1 ? 128 : (31 - i) * 64, 64);
         run(r, 32, inv);
         CHECK(k.count == 1, "32 adjacent/repeated/reverse ranges coalesce to one span (got %u)", k.count);
         expect_span(0, &f[0], shape == 1 ? 128 : 0, shape == 1 ? 64 : 2048);
      }
      r[0] = range(&f[0], 0, 64); r[1] = range(&f[0], 128, 64); r[2] = range(&f[0], 64, 64);
      run(r, 3, inv);
      CHECK(k.count == 2, "gap emits preceding span without sweeping missing lines");
      expect_span(0, &f[0], 0, 64); expect_span(1, &f[0], 64, 128);
      r[0] = range(&f[0], 0, 64); r[1] = range(&f[0], 64, 64);
      r[2] = range(&f[1], 0, 64); r[3] = range(&f[0], 128, 64);
      run(r, 4, inv);
      CHECK(k.count == 3, "allocation boundary preserves callback order");
      expect_span(0, &f[0], 0, 128); expect_span(1, &f[1], 0, 64); expect_span(2, &f[0], 128, 64);
      for (unsigned external = 0; external < 4; external++) {
         f[0].mem.bo.flags = MALI_BO_CACHED | (external == 0 ? MALI_BO_EXPORT : 0);
         f[0].mem.bo.dmabuf_fd = external == 1 ? 37 : -1;
         f[0].mem.vk.import_handle_type = external == 2 ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT : 0;
         f[0].mem.vk.export_handle_types = external == 3 ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT : 0;
         for (unsigned i = 0; i < 32; i++) r[i] = range(&f[0], i * 64, 64);
         run(r, 32, inv);
         CHECK(k.count == 32, "external memory keeps all range operations");
         for (unsigned i = 0; i < 32; i++) expect_span(i, &f[0], i * 64, 64);
      }
      f[0].mem.bo.flags = 0;
      f[0].mem.bo.dmabuf_fd = -1;
      f[0].mem.vk.import_handle_type = f[0].mem.vk.export_handle_types = 0;
      run(r, 32, inv);
      CHECK(!k.count && !k.dirty, "uncached ranges preserve no-op path");
      f[0].mem.bo.flags = MALI_BO_CACHED;
   }
   backend.bo_host_dirty = NULL;
   run(r, 32, false);
   CHECK(k.count == 1 && !k.dirty, "optional dirty hook may be absent");
   backend.bo_host_dirty = record_dirty;
   unmap(&f[0]); unmap(&f[1]);
}
static uint32_t random_state = 0x587abc42;
static unsigned random_u32(void) { random_state = random_state * 1664525u + 1013904223u; return random_state; }
static void coverage(void)
{
   for (unsigned trial = 0; trial < 2048; trial++) {
      struct fixture f[3];
      bool expected[3][1024] = {{0}};
      VkMappedMemoryRange ranges[24];
      for (unsigned i = 0; i < 3; i++) {
         init(&f[i], i, 65536, (trial + i) % 7 ? MALI_BO_CACHED : 0);
         if ((trial + i) % 5 == 0) f[i].mem.bo.flags |= MALI_BO_EXPORT;
         map(&f[i], (random_u32() % 16) * 64, (1 + random_u32() % 32) * 64);
      }
      unsigned count = 1 + random_u32() % 24;
      for (unsigned i = 0; i < count; i++) {
         unsigned id = random_u32() % 3;
         uint64_t lines = (f[id].end - f[id].begin) / 64;
         uint64_t first = random_u32() % lines;
         uint64_t off = f[id].begin + first * 64;
         uint64_t size = random_u32() % 3 ? (1 + random_u32() % (lines - first)) * 64 : VK_WHOLE_SIZE;
         ranges[i] = range(&f[id], off, size);
         if (!(f[id].mem.bo.flags & MALI_BO_CACHED)) continue;
         uint64_t stop = size == VK_WHOLE_SIZE ? f[id].end : off + size;
         for (uint64_t line = off / 64; line < stop / 64; line++) expected[id][line] = true;
      }
      for (unsigned inv = 0; inv < 2; inv++) {
         run(ranges, count, inv);
         bool actual[3][1024] = {{0}}, within = true;
         for (unsigned i = 0; i < k.count; i++) {
            const struct event *e = &k.events[i];
            unsigned id = (unsigned)e->bo->gpu_va;
            CHECK(id < 3 && e->off % 64 == 0 && e->len % 64 == 0 && e->off + e->len <= 65536, "recorded span geometry");
            if (id >= 3 || e->off + e->len > 65536) continue;
            within &= e->off >= f[id].begin && e->off + e->len <= f[id].end;
            for (uint64_t line = e->off / 64; line < (e->off + e->len) / 64; line++) actual[id][line] = true;
         }
         CHECK(within, "trial %u cache operations remain in mapped intervals", trial);
         CHECK(!memcmp(expected, actual, sizeof expected), "trial %u exact requested cache-line union", trial);
      }
      for (unsigned i = 0; i < 3; i++) unmap(&f[i]);
   }
}
int main(int argc, char **argv)
{
   bool only_bounds = argc == 3 && !strcmp(argv[1], "--only") && !strcmp(argv[2], "bounds");
   bool only_coalescing = argc == 3 && !strcmp(argv[1], "--only") && !strcmp(argv[2], "coalescing");
   if (argc != 1 && !only_bounds && !only_coalescing) return 2;
   CHECK(MALI_LINE == 64, "cache atom fixture matches advertised size");
   if (!only_coalescing) { bounds(); coverage(); }
   if (!only_bounds) coalescing();
   printf("{\"mapped_ranges\":{\"checks\":%u,\"traces\":%u,\"failures\":%u},\"pass\":%s}\n",
          checks, traces, failures, failures ? "false" : "true");
   return failures != 0;
}
