/* SPDX-License-Identifier: MIT */
/* Model the two independent payloads of a Mesa semaphore. */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { VK_SUCCESS, VK_ERROR_DEVICE_LOST } VkResult;
enum { VK_SEMAPHORE_TYPE_BINARY, VK_SEMAPHORE_TYPE_TIMELINE };
struct vk_sync { bool signaled; };
struct vk_device { struct vk_sync *fail; };
struct vk_semaphore {
   int type;
   struct vk_sync *temporary;
   struct vk_sync permanent;
};
typedef struct {
   uint32_t waitSemaphoreCount;
   struct vk_semaphore **pWaitSemaphores;
} VkPresentInfoKHR;
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (handle)

static void
vk_semaphore_reset_temporary(struct vk_device *device, struct vk_semaphore *sem)
{
   (void)device;
   assert(sem->temporary);
   sem->temporary = NULL;
}

static VkResult
vk_sync_reset(struct vk_device *device, struct vk_sync *sync)
{
   if (device->fail == sync)
      return VK_ERROR_DEVICE_LOST;
   assert(sync->signaled);
   sync->signaled = false;
   return VK_SUCCESS;
}

#include "mali_wsi_shm_wait.h"

int
main(void)
{
   struct vk_device dev = {0};
   struct vk_sync imported = {true};
   struct vk_semaphore regular = {VK_SEMAPHORE_TYPE_BINARY, NULL, {true}};
   struct vk_semaphore temp = {VK_SEMAPHORE_TYPE_BINARY, &imported, {true}};
   struct vk_semaphore timeline = {VK_SEMAPHORE_TYPE_TIMELINE, NULL, {true}};
   struct vk_semaphore *waits[] = {&regular, &temp, &timeline};
   VkPresentInfoKHR info = {3, waits};

   assert(mali_wsi_consume_shm_waits(&dev, &info) == VK_SUCCESS);
   assert(!regular.permanent.signaled);
   assert(!temp.temporary && temp.permanent.signaled);
   assert(timeline.permanent.signaled);

   /* Reuse the binary and now consume the restored permanent payload. */
   regular.permanent.signaled = true;
   info.waitSemaphoreCount = 2;
   assert(mali_wsi_consume_shm_waits(&dev, &info) == VK_SUCCESS);
   assert(!regular.permanent.signaled && !temp.permanent.signaled);

   regular.permanent.signaled = true;
   dev.fail = &regular.permanent;
   info.waitSemaphoreCount = 1;
   assert(mali_wsi_consume_shm_waits(&dev, &info) == VK_ERROR_DEVICE_LOST);
   info.waitSemaphoreCount = 0;
   assert(mali_wsi_consume_shm_waits(&dev, &info) == VK_SUCCESS);
   assert(regular.permanent.signaled);
   return 0;
}
