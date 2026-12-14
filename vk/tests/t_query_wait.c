/* SPDX-License-Identifier: MIT */
/* Host regression for vkGetQueryPoolResults WAIT semantics. The build script extracts the unchanged production wrapper and links
 * the production query core. Only Mesa handles, device-loss state, the clock and sleep are replaced. Scripted completion models a
 * submitted query whose dependency is satisfied later, without a GPU or a ten-second real-time test. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan_core.h>

#include "mali_query_core.h"

struct vk_device { bool lost; };
struct backend_device { bool lost; };
struct mali_backend { int (*device_lost)(struct backend_device *); };
struct mali_physical_device { const struct mali_backend *backend; };
struct mali_device { struct vk_device vk; struct backend_device *kdev; struct mali_physical_device *pdev; };
struct mali_query_pool { struct mali_qpool q; };

#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
static struct vk_device *vk_device_from_handle(VkDevice h) { return (struct vk_device *)(uintptr_t)h; }
static struct mali_query_pool *mali_query_pool_from_handle(VkQueryPool h) { return (struct mali_query_pool *)(uintptr_t)h; }
static struct mali_physical_device *mali_device_pdev(struct mali_device *dev) { return dev->pdev; }
static bool vk_device_is_lost(struct vk_device *dev) { return dev->lost; }
static int backend_lost(struct backend_device *dev) { return dev->lost; }

struct entry { uint32_t available, pad; uint64_t value; };
enum action { COMPLETE, LOSE_RUNTIME, LOSE_BACKEND };
static struct {
   struct mali_device *dev;
   struct entry *entry;
   enum action action;
   unsigned sleeps, ready_after;
   uint64_t now_ns;
} script;

static int test_clock_gettime(clockid_t clock, struct timespec *time)
{
   (void)clock;
   time->tv_sec = script.now_ns / 1000000000ull;
   time->tv_nsec = script.now_ns % 1000000000ull;
   return 0;
}

static int test_nanosleep(const struct timespec *requested, struct timespec *remaining)
{
   (void)requested;
   (void)remaining;
   if (++script.sleeps > 16) {
      fputs("FAIL: query wait ignored scripted completion or device loss\n", stderr);
      exit(1);
   }
   script.now_ns += 6ull * 1000000000ull;
   if (script.action == LOSE_RUNTIME)
      script.dev->vk.lost = true;
   else if (script.action == LOSE_BACKEND)
      script.dev->kdev->lost = true;
   else if (script.sleeps == script.ready_after) {
      script.entry->value = 0x123456789ull;
      __atomic_store_n(&script.entry->available, 1, __ATOMIC_RELEASE);
   }
   return 0;
}

#define clock_gettime test_clock_gettime
#define nanosleep test_nanosleep
#include "query_wait_source.h"
#undef nanosleep
#undef clock_gettime

static unsigned failures, cases;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL: "); printf(__VA_ARGS__); putchar('\n'); } } while (0)
static const uint64_t sentinel = 0xccccccccccccccccull;
static const VkQueryResultFlags result_flags = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT;

static void reset(struct mali_device *dev, struct entry *entry, enum action action)
{
   dev->vk.lost = false;
   dev->kdev->lost = false;
   *entry = (struct entry){ 0, 0, 42 };
   memset(&script, 0, sizeof script);
   script.dev = dev;
   script.entry = entry;
   script.action = action;
   script.ready_after = 3;
}

static VkResult get(struct mali_device *dev, struct mali_query_pool *pool, uint64_t data[2], VkQueryResultFlags flags)
{
   cases++;
   data[0] = data[1] = sentinel;
   return mali_GetQueryPoolResults((VkDevice)(uintptr_t)&dev->vk, (VkQueryPool)(uintptr_t)pool,
                                  1, 1, 2 * sizeof *data, data, 2 * sizeof *data, result_flags | flags);
}

int main(void)
{
   const struct mali_backend backend = { backend_lost };
   struct mali_physical_device pdev = { &backend };
   struct backend_device kdev = { 0 }, other_kdev = { 0 };
   struct mali_device dev = { { 0 }, &kdev, &pdev }, other = { { 0 }, &other_kdev, &pdev };
   struct entry entries[2] = { { 1, 0, 19 }, { 0, 0, 0 } };
   struct mali_query_pool pool = { { entries, (uint64_t)(uintptr_t)entries, 2, MALI_QT_TIMESTAMP } };
   struct entry *entry = &entries[1];
   uint64_t data[2];
   VkResult result;

   reset(&dev, entry, COMPLETE);
   result = get(&dev, &pool, data, VK_QUERY_RESULT_WAIT_BIT);
   CHECK(result == VK_SUCCESS && script.sleeps == 3 && data[0] == 0x123456789ull && data[1] == 1,
         "WAIT must retrieve the eventual result after 18 simulated seconds (result=%d sleeps=%u)", result, script.sleeps);

   reset(&dev, entry, COMPLETE);
   result = get(&dev, &pool, data, 0);
   CHECK(result == VK_NOT_READY && script.sleeps == 0 && data[0] == sentinel && data[1] == 0,
         "nonblocking unavailable query must return NOT_READY without sleeping");

   reset(&dev, entry, COMPLETE);
   entry->available = 1;
   result = get(&dev, &pool, data, VK_QUERY_RESULT_WAIT_BIT);
   CHECK(result == VK_SUCCESS && script.sleeps == 0 && data[0] == 42 && data[1] == 1,
         "available query must return immediately");

   pool.q.type = MALI_QT_OCCLUSION;
   reset(&dev, entry, COMPLETE);
   result = get(&dev, &pool, data, VK_QUERY_RESULT_PARTIAL_BIT);
   CHECK(result == VK_SUCCESS && script.sleeps == 0 && data[0] == 42 && data[1] == 0,
         "nonblocking PARTIAL may return the intermediate occlusion result");
   reset(&dev, entry, COMPLETE);
   result = get(&dev, &pool, data, VK_QUERY_RESULT_PARTIAL_BIT | VK_QUERY_RESULT_WAIT_BIT);
   CHECK(result == VK_SUCCESS && script.sleeps == 3 && data[0] == 0x123456789ull && data[1] == 1,
         "WAIT with PARTIAL must still wait for final availability (result=%d sleeps=%u)", result, script.sleeps);

   for (unsigned runtime = 0; runtime < 2; runtime++) {
      reset(&dev, entry, COMPLETE);
      if (runtime) dev.vk.lost = true;
      else dev.kdev->lost = true;
      result = get(&dev, &pool, data, VK_QUERY_RESULT_WAIT_BIT);
      CHECK(result == VK_ERROR_DEVICE_LOST && script.sleeps == 0,
            "%s device loss must terminate before sleeping (result=%d sleeps=%u)",
            runtime ? "runtime" : "backend", result, script.sleeps);

      reset(&dev, entry, runtime ? LOSE_RUNTIME : LOSE_BACKEND);
      result = get(&dev, &pool, data, VK_QUERY_RESULT_WAIT_BIT);
      CHECK(result == VK_ERROR_DEVICE_LOST && script.sleeps == 1,
            "%s device loss during a wait must terminate on the next poll (result=%d sleeps=%u)",
            runtime ? "runtime" : "backend", result, script.sleeps);
   }

   reset(&dev, entry, COMPLETE);
   other.vk.lost = true;
   other.kdev->lost = true;
   script.ready_after = 1;
   result = get(&dev, &pool, data, VK_QUERY_RESULT_WAIT_BIT);
   CHECK(result == VK_SUCCESS && script.sleeps == 1 && data[1] == 1,
         "loss of another logical device must not interrupt this device's query");
   CHECK(entries[0].available == 1 && entries[0].value == 19, "unrequested query must remain unchanged");

   printf("t_query_wait: %s (%u cases, scripted time, no GPU)\n", failures ? "FAIL" : "ok", cases);
   return failures != 0;
}
