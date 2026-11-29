/* SPDX-License-Identifier: MIT */
#ifndef MALI_CRC_H
#define MALI_CRC_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

bool mali_crc_on(void);

/* PERF PROBE ONLY: unsafe, lane-only, never merge; stale tiles are possible. */
static inline bool mali_crc_read_unsafe(void)
{
   const char *e = getenv("MALI_CRC");
   return e && strcmp(e, "read-unsafe") == 0;
}

static inline bool mali_crc_read_enabled(void)
{
   const char *e = getenv("MALI_CRC");
   return e && (!strcmp(e, "1") || !strcmp(e, "read-unsafe"));
}

struct mali_crc_snapshot {
   pthread_mutex_t lock;
   atomic_bool dead;
   const uint8_t *payload;
   uint8_t *snapshot;
   size_t size;
   uint32_t width, height, stride;
   bool have_snap, profile;
};

enum mali_crc_dead_reason {
   CRC_DEAD_INTERSECT, CRC_DEAD_PARTIAL, CRC_DEAD_MRT, CRC_DEAD_SUBRESOURCE,
   CRC_DEAD_META, CRC_DEAD_COPY, CRC_DEAD_BLIT, CRC_DEAD_RESOLVE,
   CRC_DEAD_CLEAR, CRC_DEAD_STORAGE, CRC_DEAD_SOFT, CRC_DEAD_OTHER, CRC_DEAD_ALIAS, CRC_DEAD_COUNT
};
void mali_crc_kill(struct mali_crc_snapshot *s, enum mali_crc_dead_reason reason);
void mali_crc_kill_locked(struct mali_crc_snapshot *s, enum mali_crc_dead_reason reason);
void mali_crc_dead_print(void);
void mali_crc_barriers(const VkDependencyInfo *info);

/* No runtime users: image ownership and external-memory provenance must be
 * established before this predicate can be used to enable CRC. */
struct mali_crc_candidate {
   VkFormat format;
   uint32_t width, height, framebuffer_width, framebuffer_height;
   uint32_t samples, layers, mip, view_layers, rt_index, rt_count;
   bool colour, external, imported, exported, wsi;
};

static inline bool
mali_crc_eligible(const struct mali_crc_candidate *c)
{
   bool format = c->format == VK_FORMAT_R8G8B8A8_UNORM ||
                 c->format == VK_FORMAT_R8G8B8A8_SRGB ||
                 c->format == VK_FORMAT_B8G8R8A8_UNORM ||
                 c->format == VK_FORMAT_B8G8R8A8_SRGB;
   return format && c->width && c->height && c->colour && c->samples == 1 &&
          c->layers == 1 && c->view_layers == 1 && c->mip == 0 &&
          c->rt_index == 0 && c->rt_count == 1 &&
          c->framebuffer_width == c->width && c->framebuffer_height == c->height &&
          !c->external && !c->imported && !c->exported && !c->wsi;
}

/* Mesa pan_layout.c: 64-byte header, eight bytes per 16x16 tile,
 * prefetched in 32x32 regions (64x64 on v12+); stride aligned to 64. */
static inline bool
mali_crc_layout(unsigned arch, uint32_t width, uint32_t height,
                uint32_t *stride, uint64_t *size)
{
   if ((arch != 10 && arch != 11 && arch != 13) || !width || !height)
      return false;
   uint64_t region = arch >= 12 ? 64 : 32;
   uint64_t x = ((uint64_t)width + region - 1) / region * (region / 16);
   uint64_t y = ((uint64_t)height + region - 1) / region * (region / 16);
   uint64_t row = (x * 8 + 63) & ~(uint64_t)63;
   if (row >= (1u << 27) || y > (UINT64_MAX - 64) / row)
      return false;
   *stride = (uint32_t)row;
   *size = 64 + row * y;
   return true;
}
#endif
