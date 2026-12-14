/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>

static bool mali_wsi_x11_chain_mode(VkSwapchainKHR sc, bool *sw);

/* wsi_swapchain_init pins the selected instance for this chain's lifetime.
 * A hardware chain can never be software X11. In particular a timeout-zero
 * poll on it should not queue behind another thread's swapchain creation.
 * Software Wayland must still reach Mesa, so sw alone cannot imply success. */
static inline bool
mali_wsi_wait_is_software_x11(VkSwapchainKHR handle, const struct wsi_swapchain *chain)
{
   if (chain && chain->wsi && !chain->wsi->sw)
      return false;

   bool sw = false;
   return mali_wsi_x11_chain_mode(handle, &sw) && sw;
}

/* Mesa's x11_wait_for_present first waits on the present timeline, then
 * waits for a Present notification. PutImage only has the timeline. Keep
 * that wait on destroy and skip the unreachable event, which otherwise
 * burns the rest of the 20 ms budget under the global WSI mode lock. */
static inline void
mali_wsi_drain_present_id(struct wsi_swapchain *chain, uint64_t id, bool software_x11)
{
   if (!chain || !id || !chain->present_wait_enabled || !chain->wait_for_present2)
      return;

   const uint64_t timeout_ns = 20ull * 1000 * 1000;
   if (software_x11)
      wsi_swapchain_wait_for_present_semaphore(chain, id, timeout_ns);
   else
      chain->wait_for_present2(chain, id, timeout_ns);
}
