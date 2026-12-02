/* SPDX-License-Identifier: MIT */
/* Exercise the real VkBuffer bind against a blocking kbase fence sweep. */
#include <pthread.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "mali_image.h"
#include "mali_queue.h"

extern const struct mali_backend_ops mali_backend_kbase;
extern VkResult mali_BindBufferMemory2(VkDevice, uint32_t, const VkBindBufferMemoryInfo *);

/* This isolated test does not link Mesa's runtime; no error is expected. */
VkResult _vk_device_set_lost(struct vk_device *dev, const char *file, int line, const char *message, ...)
{
   (void)dev; (void)file; (void)line; (void)message;
   return VK_ERROR_DEVICE_LOST;
}

struct test_ctx {
   struct mali_device dev;
   struct mali_physical_device pd;
   struct mali_memory mem;
   struct mali_bo source;
   pthread_barrier_t start;
   int event;
   int error;
};

static void *bind_thread(void *arg)
{
   struct test_ctx *t = arg;
   pthread_barrier_wait(&t->start);
   for (int i = 0; i < 2000; i++) {
      struct mali_buffer buf = {0};
      buf.vk.base.type = VK_OBJECT_TYPE_BUFFER;
      buf.vk.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
      VkBindBufferMemoryInfo bi = {.sType = VK_STRUCTURE_TYPE_BIND_BUFFER_MEMORY_INFO,
                                  .buffer = mali_buffer_to_handle(&buf),
                                  .memory = mali_memory_to_handle(&t->mem)};
      if (mali_BindBufferMemory2(mali_device_to_handle(&t->dev), 1, &bi) != VK_SUCCESS)
         t->error = 1;
   }
   return NULL;
}

static void *wait_thread(void *arg)
{
   struct test_ctx *t = arg;
   pthread_barrier_wait(&t->start);
   for (int i = 0; i < 2000; i++) {
      (void)mali_backend_kbase.has_observable_imports(t->dev.kdev);
      if (mali_backend_kbase.fence_wait(t->dev.kdev, t->event, 10))
         return (void *)1;
   }
   return NULL;
}

int main(void)
{
   struct test_ctx t = {0};
   struct mali_gpu_info gi = {.arch_major = 11, .uapi_major = 1, .uapi_minor = 21, .core_count = 2};
   t.dev.vk.base.type = VK_OBJECT_TYPE_DEVICE;
   t.pd.vk.base.type = VK_OBJECT_TYPE_PHYSICAL_DEVICE;
   t.mem.vk.base.type = VK_OBJECT_TYPE_DEVICE_MEMORY;
   t.dev.vk.physical = &t.pd.vk;
   t.pd.backend = &mali_backend_kbase;
   if (mali_backend_kbase.device_create(&gi, &t.dev.kdev) ||
       mali_backend_kbase.bo_alloc(t.dev.kdev, 65536, MALI_BO_EXPORT, &t.source))
      return 1;
   int fd = mali_backend_kbase.bo_export(t.dev.kdev, &t.source);
   if (fd < 0 || mali_backend_kbase.bo_import(t.dev.kdev, fd, 65536, 0, &t.mem.bo))
      return 1;
   t.event = eventfd(1, EFD_CLOEXEC);
   if (t.event < 0) return 1;
   pthread_barrier_init(&t.start, NULL, 3);
   pthread_t binder, waiter;
   if (pthread_create(&binder, NULL, bind_thread, &t) ||
       pthread_create(&waiter, NULL, wait_thread, &t))
      return 1;
   pthread_barrier_wait(&t.start);
   void *result;
   pthread_join(binder, NULL);
   pthread_join(waiter, &result);
   pthread_barrier_destroy(&t.start);
   close(t.event);
   close(fd);
   mali_backend_kbase.bo_free(t.dev.kdev, &t.mem.bo);
   mali_backend_kbase.bo_free(t.dev.kdev, &t.source);
   mali_backend_kbase.device_destroy(t.dev.kdev);
   printf("{\"test\":\"t_import_race\",\"pass\":%s}\n", t.error || result ? "false" : "true");
   return t.error || result ? 1 : 0;
}
