/* SPDX-License-Identifier: MIT */
/* vk_sync type over sync_files from the kbase KCPU queue. The runtime's vk_sync_timeline (emulated
 * timeline semaphores) uses this as its point type. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "mali_queue.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

static uint64_t
now_ns(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static struct mali_device *
to_dev(struct vk_device *vk)
{
   return container_of(vk, struct mali_device, vk);
}

static struct mali_sync *
to_sync(struct vk_sync *s)
{
   return container_of(s, struct mali_sync, vk);
}

static VkResult
mali_sync_init(struct vk_device *vk, struct vk_sync *sync, uint64_t initial_value)
{
   struct mali_sync *s = to_sync(sync);

   s->fd = -1;
   s->owner = NULL;
   s->signaled = initial_value != 0;
   return VK_SUCCESS;
}

static void
mali_sync_finish(struct vk_device *vk, struct vk_sync *sync)
{
   struct mali_sync *s = to_sync(sync);

   if (s->fd >= 0)
      close(s->fd);
   s->fd = -1;
}

static VkResult
mali_sync_signal(struct vk_device *vk, struct vk_sync *sync, uint64_t value)
{
   struct mali_device *dev = to_dev(vk);
   struct mali_sync *s = to_sync(sync);

   pthread_mutex_lock(&dev->sync_lock);
   if (s->fd >= 0)
      close(s->fd);
   s->fd = -1;
   s->owner = NULL;
   s->signaled = true;
   pthread_cond_broadcast(&dev->sync_cv);
   pthread_mutex_unlock(&dev->sync_lock);
   return VK_SUCCESS;
}

static VkResult
mali_sync_reset(struct vk_device *vk, struct vk_sync *sync)
{
   struct mali_device *dev = to_dev(vk);
   struct mali_sync *s = to_sync(sync);

   pthread_mutex_lock(&dev->sync_lock);
   if (s->fd >= 0)
      close(s->fd);
   s->fd = -1;
   s->owner = NULL;
   s->signaled = false;
   pthread_mutex_unlock(&dev->sync_lock);
   return VK_SUCCESS;
}

static VkResult
mali_sync_move(struct vk_device *vk, struct vk_sync *dst, struct vk_sync *src)
{
   struct mali_device *dev = to_dev(vk);
   struct mali_sync *d = to_sync(dst), *s = to_sync(src);

   pthread_mutex_lock(&dev->sync_lock);
   if (d->fd >= 0)
      close(d->fd);
   d->fd = s->fd;
   d->signaled = s->signaled;
   d->owner = s->owner;
   s->owner = NULL;
   s->fd = -1;
   s->signaled = false;
   pthread_cond_broadcast(&dev->sync_cv);
   pthread_mutex_unlock(&dev->sync_lock);
   return VK_SUCCESS;
}

static VkResult
mali_sync_wait(struct vk_device *vk, struct vk_sync *sync, uint64_t wait_value,
               enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   struct mali_device *dev = to_dev(vk);
   struct mali_sync *s = to_sync(sync);
   const struct mali_backend_ops *be = mali_device_pdev(dev)->backend;

   for (;;) {
      if (vk_device_is_lost(vk) || be->device_lost(dev->kdev))
         return VK_ERROR_DEVICE_LOST;
      pthread_mutex_lock(&dev->sync_lock);
      if (s->signaled && s->fd < 0) {
         pthread_mutex_unlock(&dev->sync_lock);
         return VK_SUCCESS;
      }
      int fd = s->fd >= 0 ? dup(s->fd) : -1;
      uint64_t now = now_ns();
      uint64_t left = abs_timeout_ns > now ? abs_timeout_ns - now : 0;

      if (s->fd < 0) {
         /* Not submitted yet (queue thread has not got to it): wait for it to get a fence. */
         if (left == 0) {
            pthread_mutex_unlock(&dev->sync_lock);
            return VK_TIMEOUT;
         }
          struct timespec ts;
          clock_gettime(CLOCK_MONOTONIC, &ts);
          uint64_t slice = left > 100000000ull ? 100000000ull : left;
          uint64_t t = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec + slice;
          ts.tv_sec = t / 1000000000ull;
          ts.tv_nsec = t % 1000000000ull;
          pthread_cond_timedwait(&dev->sync_cv, &dev->sync_lock, &ts);
         pthread_mutex_unlock(&dev->sync_lock);
         continue;
      }
      pthread_mutex_unlock(&dev->sync_lock);
      if (fd < 0)
         return vk_error(vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      if (left == 0) {
         /* A poll (vkGetFenceStatus, vkWaitForFences/AcquireNextImage with timeout 0): a pending fence answers at once from the fd and
          * never queues behind another thread's blocking wait in the backend (kbase serialises those in 20 ms slices). */
         struct pollfd pf = {fd, POLLIN, 0};
         if (poll(&pf, 1, 0) == 0) {
            close(fd);
            return VK_TIMEOUT;
         }
      }

      /* Slices of 100 ms so that a reset/move/destroy on another thread and a device loss are noticed. */
       uint64_t ms = left / 1000000ull + (left % 1000000ull != 0); /* round up without overflowing UINT64_MAX */
      int slice = ms > 100 ? 100 : (int)ms;
      int r = be->fence_wait(dev->kdev, fd, slice);
      close(fd);
       if (r == 0 && (vk_device_is_lost(vk) || be->device_lost(dev->kdev)))
          return VK_ERROR_DEVICE_LOST;
       if (r == 0)
         return VK_SUCCESS;
      if (r == -EIO)
         return vk_device_set_lost(vk, "GPU fault while waiting on a fence");
      if (r != -ETIMEDOUT)
         return vk_errorf(vk, VK_ERROR_UNKNOWN, "fence wait failed: %d", r);
      if (vk_device_is_lost(vk))
         return VK_ERROR_DEVICE_LOST;
      if (now_ns() >= abs_timeout_ns)
         return VK_TIMEOUT;
   }
}

static VkResult
wait_for_activity(struct vk_device *vk, uint32_t count, const struct vk_sync_wait *waits,
                  uint64_t deadline)
{
   struct mali_device *dev = to_dev(vk);
   /* Pin a bounded set across unlock. Recheck CPU signals under the
    * lock so a publication between the last pass and sleep isn't lost. */
   struct pollfd pf[64];
   unsigned n = 0;
   bool ready = false, partial = false;
   pthread_mutex_lock(&dev->sync_lock);
   for (uint32_t i = 0; i < count; i++) {
      struct mali_sync *s = to_sync(waits[i].sync);
      if (s->signaled) {
         ready = true;
         break;
      }
      if (s->fd < 0)
         continue;
      if (n == ARRAY_SIZE(pf)) {
         partial = true;
         break;
      }
      int fd = fcntl(s->fd, F_DUPFD_CLOEXEC, 0);
      if (fd < 0) {
         partial = true;
         break;
      }
      pf[n++] = (struct pollfd){.fd = fd, .events = POLLIN};
   }

   /* All unsubmitted: sync_cv wakes on publication. All submitted:
    * ppoll wakes on completion. When the two sources coexist or the
    * snapshot is incomplete, rescan within 1 ms. Otherwise use the
    * single-wait 100 ms bound for rechecking device loss. */
   uint64_t now = now_ns();
   uint64_t left = deadline > now ? deadline - now : 0;
   uint64_t slice = partial || (n && n != count) ? 1000000ull : 100000000ull;
   if (left < slice)
      slice = left;
   if (!ready && !n && slice) {
      uint64_t end = now + slice;
      struct timespec ts = {end / 1000000000ull, end % 1000000000ull};
      pthread_cond_timedwait(&dev->sync_cv, &dev->sync_lock, &ts);
   }
   pthread_mutex_unlock(&dev->sync_lock);

   int err = 0;
   if (!ready && n && slice) {
      struct timespec ts = {0, slice};
      if (ppoll(pf, n, &ts, NULL) < 0 && errno != EINTR)
         err = errno;
   }
   for (unsigned i = 0; i < n; i++)
      close(pf[i].fd);
   if (err)
      return vk_errorf(vk, VK_ERROR_UNKNOWN, "fence group poll failed: %d", err);
   return VK_SUCCESS;
}

/* Mesa otherwise implements WAIT_ANY by continuously polling every sync.
 * Sleep between passes. Only mali_sync_wait decides completion, including
 * the backend's fault checks and device-to-CPU cache maintenance. */
static VkResult
mali_sync_wait_many(struct vk_device *vk, uint32_t count, const struct vk_sync_wait *waits,
                    enum vk_sync_wait_flags flags, uint64_t deadline)
{
   bool any = flags & VK_SYNC_WAIT_ANY;

   for (;;) {
      for (uint32_t i = 0; i < count; i++) {
         VkResult r = mali_sync_wait(vk, waits[i].sync, waits[i].wait_value,
                                     flags & ~VK_SYNC_WAIT_ANY, any ? 0 : deadline);
         if (r != (any ? VK_TIMEOUT : VK_SUCCESS))
            return r;
      }
      if (!any)
         return VK_SUCCESS;
      if (now_ns() >= deadline)
         return VK_TIMEOUT;

      VkResult r = wait_for_activity(vk, count, waits, deadline);
      if (r != VK_SUCCESS)
         return r;
   }
}

/* Attach a fence (caller keeps ownership of fd; -1 = signalled). */
static VkResult
mali_sync_import_sync_file(struct vk_device *vk, struct vk_sync *sync, int sync_file)
{
   struct mali_device *dev = to_dev(vk);
   struct mali_sync *s = to_sync(sync);
   int d = -1;

   if (sync_file >= 0) {
      d = fcntl(sync_file, F_DUPFD_CLOEXEC, 3);
      if (d < 0)
         return vk_error(vk, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   pthread_mutex_lock(&dev->sync_lock);
   if (s->fd >= 0)
      close(s->fd);
   s->fd = d;
   s->owner = NULL;
   s->signaled = d < 0;
   pthread_cond_broadcast(&dev->sync_cv);
   pthread_mutex_unlock(&dev->sync_lock);
   return VK_SUCCESS;
}

static VkResult
mali_sync_export_sync_file(struct vk_device *vk, struct vk_sync *sync, int *sync_file)
{
   struct mali_device *dev = to_dev(vk);
   struct mali_sync *s = to_sync(sync);
   int d = -1;

   pthread_mutex_lock(&dev->sync_lock);
   if (vk_device_is_lost(vk) || mali_device_pdev(dev)->backend->device_lost(dev->kdev)) {
      pthread_mutex_unlock(&dev->sync_lock);
      return VK_ERROR_DEVICE_LOST;
   }
   /* The signal operation may still be queued behind the runtime's submit thread: fd < 0 and not signalled means
    * "submitted but not yet handed to the driver" (a signal op that was never submitted is invalid usage, and the
    * driver cannot tell the two apart), not "already signalled". Exporting -1 then would let the compositor sample a
    * half-drawn buffer. Wait for the submission with no fixed deadline (dependencies may legitimately take long);
    * the predicate is rechecked under the lock on every wake and only device loss ends the wait early. */
   while (s->fd < 0 && !s->signaled) {
      if (vk_device_is_lost(vk) || mali_device_pdev(dev)->backend->device_lost(dev->kdev)) {
         pthread_mutex_unlock(&dev->sync_lock);
         return VK_ERROR_DEVICE_LOST;
      }
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts); /* sync_cv is a CLOCK_MONOTONIC condvar (mali_queue.c) */
      ts.tv_nsec += 100 * 1000 * 1000;
      if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
      pthread_cond_timedwait(&dev->sync_cv, &dev->sync_lock, &ts);
   }
   if (s->fd >= 0) {
      d = fcntl(s->fd, F_DUPFD_CLOEXEC, 3);
      if (d < 0) {
         pthread_mutex_unlock(&dev->sync_lock);
         return vk_error(vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
   }
   pthread_mutex_unlock(&dev->sync_lock);
   *sync_file = d; /* -1: already signalled */
   return VK_SUCCESS;
}

const struct vk_sync_type mali_sync_type = {
   .size = sizeof(struct mali_sync),
   .features = VK_SYNC_FEATURE_BINARY | VK_SYNC_FEATURE_GPU_WAIT | VK_SYNC_FEATURE_GPU_MULTI_WAIT |
               VK_SYNC_FEATURE_CPU_WAIT | VK_SYNC_FEATURE_CPU_RESET | VK_SYNC_FEATURE_CPU_SIGNAL |
               VK_SYNC_FEATURE_WAIT_ANY,
   .init = mali_sync_init,
   .finish = mali_sync_finish,
   .signal = mali_sync_signal,
   .reset = mali_sync_reset,
   .move = mali_sync_move,
   .wait = mali_sync_wait,
   .wait_many = mali_sync_wait_many,
   .import_sync_file = mali_sync_import_sync_file,
   .export_sync_file = mali_sync_export_sync_file,
};

void
mali_sync_init_physical(struct mali_physical_device *pdev)
{
   pdev->timeline_type = vk_sync_timeline_get_type(&mali_sync_type);
   pdev->sync_types[0] = &mali_sync_type;
   pdev->sync_types[1] = &pdev->timeline_type.sync;
   pdev->sync_types[2] = NULL;
   pdev->vk.supported_sync_types = pdev->sync_types;
}
