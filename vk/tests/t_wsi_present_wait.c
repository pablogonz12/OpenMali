/* SPDX-License-Identifier: MIT */
/* Host-only dispatch test. Stand in for the registry and Mesa callbacks so
 * even a zero-timeout poll can prove which locks and waits it would reach. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef enum { X11_HW, X11_SW, WAYLAND } VkSwapchainKHR;
struct wsi_device { bool sw; };
struct wsi_swapchain {
   const struct wsi_device *wsi;
   bool present_wait_enabled;
   int (*wait_for_present2)(struct wsi_swapchain *, uint64_t, uint64_t);
};

static unsigned lookups, timeline_waits, platform_waits;
static const uint64_t last_id = UINT64_C(0x100000001);

static bool
mali_wsi_x11_chain_mode(VkSwapchainKHR handle, bool *sw)
{
   lookups++;
   *sw = handle == X11_SW;
   return handle != WAYLAND;
}

static int
wsi_swapchain_wait_for_present_semaphore(const struct wsi_swapchain *chain,
                                         uint64_t id, uint64_t timeout)
{
   assert(chain->wsi->sw && id == last_id && timeout == 20000000);
   timeline_waits++;
   return 0;
}

static int
platform_wait(struct wsi_swapchain *chain, uint64_t id, uint64_t timeout)
{
   assert(chain && id == last_id && timeout == 20000000);
   platform_waits++;
   return 0;
}

#include "mali_wsi_present_wait.h"

int
main(void)
{
   const struct wsi_device hw = { false }, sw = { true };
   struct wsi_swapchain chain = { &hw, true, platform_wait };

   assert(!mali_wsi_wait_is_software_x11(X11_HW, &chain));
   assert(!mali_wsi_wait_is_software_x11(WAYLAND, &chain));
   assert(lookups == 0);
   mali_wsi_drain_present_id(&chain, last_id, false);
   assert(platform_waits == 1 && timeline_waits == 0);

   chain.wsi = &sw;
   assert(mali_wsi_wait_is_software_x11(X11_SW, &chain));
   assert(!mali_wsi_wait_is_software_x11(WAYLAND, &chain));
   assert(lookups == 2);
   mali_wsi_drain_present_id(&chain, last_id, true);
   assert(platform_waits == 1 && timeline_waits == 1);
   mali_wsi_drain_present_id(&chain, last_id, false);
   assert(platform_waits == 2 && timeline_waits == 1);

   mali_wsi_drain_present_id(&chain, 0, true);
   mali_wsi_drain_present_id(NULL, last_id, false);
   chain.present_wait_enabled = false;
   mali_wsi_drain_present_id(&chain, last_id, true);
   chain.present_wait_enabled = true;
   chain.wait_for_present2 = NULL;
   mali_wsi_drain_present_id(&chain, last_id, false);
   assert(platform_waits == 2 && timeline_waits == 1);

   /* Without a pinned instance, defer to the registry. */
   chain.wsi = NULL;
   assert(mali_wsi_wait_is_software_x11(X11_SW, &chain));
   assert(!mali_wsi_wait_is_software_x11(X11_HW, &chain));
   assert(lookups == 4);
   return 0;
}
