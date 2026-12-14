/* SPDX-License-Identifier: MIT */
#pragma once

#include <vulkan/vulkan_core.h>

/* Zero leaves the request untouched. Limit experiments to 4..8 images.
 * A mode-switching chain needs compatible limits for every allowed mode. */
static inline uint32_t
mali_wsi_mailbox_target(const char *setting, const VkSwapchainCreateInfoKHR *ci)
{
   if (!setting || setting[0] < '4' || setting[0] > '8' || setting[1] ||
       ci->presentMode != VK_PRESENT_MODE_MAILBOX_KHR || !ci->minImageCount ||
       (ci->flags & VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR))
      return 0;
   const uint32_t target = (uint32_t)(setting[0] - '0');
   if (target <= ci->minImageCount)
      return 0;
   for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext) {
      if (p->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT) {
         const VkSwapchainPresentModesCreateInfoEXT *modes = (const VkSwapchainPresentModesCreateInfoEXT *)p;
         if (modes->presentModeCount != 1 || modes->pPresentModes[0] != VK_PRESENT_MODE_MAILBOX_KHR)
            return 0;
      }
   }
   return target;
}

/* Skip an out-of-range experiment instead of silently running a different
 * image count. A zero maximum is unbounded. Never mutate the caller's info. */
static inline const VkSwapchainCreateInfoKHR *
mali_wsi_mailbox_adjust(const VkSwapchainCreateInfoKHR *ci, uint32_t target,
                        const VkSurfaceCapabilitiesKHR *caps, VkSwapchainCreateInfoKHR *adjusted)
{
   if (target <= ci->minImageCount || !caps->minImageCount || target < caps->minImageCount ||
       (caps->maxImageCount && target > caps->maxImageCount))
      return ci;
   *adjusted = *ci;
   adjusted->minImageCount = target;
   return adjusted;
}
