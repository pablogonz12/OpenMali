/* SPDX-License-Identifier: MIT */
#ifndef T_BOUNDED_WAIT_H
#define T_BOUNDED_WAIT_H

#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>

/* For disposable test executables only. After VK_TIMEOUT the queue may
 * still reference the command buffer, images and fence. An ordinary
 * error return can reach DeviceWaitIdle, a reset or object destruction.
 * Use a C function name for the JSON field, never an arbitrary test label. */
static inline VkResult
t_wait_one(PFN_vkWaitForFences wait_fn, VkDevice device, VkFence fence, uint64_t timeout_ns, const char *caller)
{
   VkResult result = wait_fn(device, 1, &fence, VK_TRUE, timeout_ns);
   if (result == VK_TIMEOUT) {
      printf("{\"fail\":\"fence timeout\",\"where\":\"%s\",\"timeout_ns\":%llu,\"ok\":false}\n",
             caller, (unsigned long long)timeout_ns);
      fflush(stdout);
      _Exit(EXIT_FAILURE);
   }
   return result;
}

#endif
