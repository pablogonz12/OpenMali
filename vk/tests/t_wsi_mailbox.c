/* SPDX-License-Identifier: MIT */
#include "../src/mali_wsi_mailbox.h"

#include <assert.h>
#include <stddef.h>

int
main(void)
{
   VkSwapchainCreateInfoKHR ci = { .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .minImageCount = 3, .presentMode = VK_PRESENT_MODE_MAILBOX_KHR, .imageExtent = { 1920, 1080 } };
   const char *invalid[] = { NULL, "", "0", "1", "3", "9", "04", "6 ", "-6", "+6", "6x", "4294967302" };
   for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); i++)
      assert(!mali_wsi_mailbox_target(invalid[i], &ci));
   for (unsigned requested = 1; requested <= 10; requested++) {
      ci.minImageCount = requested;
      for (unsigned goal = 4; goal <= 8; goal++) {
         const char env[] = { (char)('0' + goal), 0 };
         uint32_t target = mali_wsi_mailbox_target(env, &ci);
         assert(target == (goal > requested ? goal : 0));
         for (unsigned max = 0; max <= 10; max++) {
            VkSurfaceCapabilitiesKHR caps = { .minImageCount = 1, .maxImageCount = max };
            VkSwapchainCreateInfoKHR out;
            const VkSwapchainCreateInfoKHR *r = mali_wsi_mailbox_adjust(&ci, target, &caps, &out);
            if (goal > requested && (!max || goal <= max))
               assert(r == &out && r->minImageCount == goal);
            else
               assert(r == &ci);
            assert(ci.minImageCount == requested && r->imageExtent.width == 1920 && r->presentMode == ci.presentMode);
         }
      }
   }
   ci.minImageCount = 3;
   ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
   assert(!mali_wsi_mailbox_target("6", &ci));
   ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
   ci.flags = VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR;
   assert(!mali_wsi_mailbox_target("6", &ci));
   ci.flags = 0;
   VkPresentModeKHR allowed[] = { VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_KHR };
   VkSwapchainPresentModesCreateInfoEXT modes = { .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT,
      .presentModeCount = 2, .pPresentModes = allowed };
   ci.pNext = &modes;
   assert(!mali_wsi_mailbox_target("6", &ci));
   modes.presentModeCount = 1;
   assert(mali_wsi_mailbox_target("6", &ci) == 6);
   VkSurfaceCapabilitiesKHR caps = { .minImageCount = 2 };
   VkSwapchainCreateInfoKHR out;
   assert(mali_wsi_mailbox_adjust(&ci, 6, &caps, &out) == &out && out.pNext == &modes);
   return 0;
}
