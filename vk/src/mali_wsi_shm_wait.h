/* SPDX-License-Identifier: MIT */
#pragma once

/* vk_sync_wait observes completion without consuming the payload.
 * A temporary import must reveal the previous permanent state. For a
 * regular binary semaphore, reset the permanent sync itself, as Mesa
 * does for binary waits in vk_queue.c. */
static inline VkResult
mali_wsi_consume_shm_waits(struct vk_device *device, const VkPresentInfoKHR *info)
{
   for (uint32_t i = 0; i < info->waitSemaphoreCount; i++) {
      VK_FROM_HANDLE(vk_semaphore, sem, info->pWaitSemaphores[i]);
      if (!sem || sem->type != VK_SEMAPHORE_TYPE_BINARY)
         continue;
      if (sem->temporary) {
         vk_semaphore_reset_temporary(device, sem);
      } else {
         VkResult result = vk_sync_reset(device, &sem->permanent);
         if (result != VK_SUCCESS)
            return result;
      }
   }
   return VK_SUCCESS;
}
