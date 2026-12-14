/* SPDX-License-Identifier: MIT */
/* vk_sync type over sync_files from the kbase KCPU queue. The runtime's vk_sync_timeline (emulated
 * timeline semaphores) uses this as its point type. */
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

/* Only "still pending" is final. A ready fence, poll error or interruption
 * must reach the backend for fault handling and device-to-CPU cache sync. */
static bool
mali_sync_fd_pending(int fd)
{
   struct pollfd pf = {fd, POLLIN, 0};
   return poll(&pf, 1, 0) == 0;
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
      if (s->fd < 0) {
         /* Not submitted yet. Use a single monotonic sample to bound the
          * condvar deadline by both the caller's timeout and the loss check. */
         const uint64_t now = abs_timeout_ns ? now_ns() : 0;
         if (abs_timeout_ns <= now) {
            pthread_mutex_unlock(&dev->sync_lock);
            return VK_TIMEOUT;
         }
         const uint64_t left = abs_timeout_ns - now;
         const uint64_t t = now + (left > 100000000ull ? 100000000ull : left);
         struct timespec ts = { .tv_sec = t / 1000000000ull, .tv_nsec = t % 1000000000ull };
         pthread_cond_timedwait(&dev->sync_cv, &dev->sync_lock, &ts);
         pthread_mutex_unlock(&dev->sync_lock);
         continue;
      }

      /* Poll the borrowed fd only while sync_lock protects it. A pending
       * vkGetFenceStatus needs neither a temporary fd nor a clock read.
       * Never call the backend or block on a fence under this lock. */
      if (!abs_timeout_ns && mali_sync_fd_pending(s->fd)) {
         pthread_mutex_unlock(&dev->sync_lock);
         return VK_TIMEOUT;
      }
      const int fd = dup(s->fd);
      pthread_mutex_unlock(&dev->sync_lock);
      if (fd < 0)
         return vk_error(vk, VK_ERROR_OUT_OF_HOST_MEMORY);

      uint64_t left = abs_timeout_ns;
      if (abs_timeout_ns && abs_timeout_ns != UINT64_MAX) {
         const uint64_t now = now_ns();
         left = abs_timeout_ns > now ? abs_timeout_ns - now : 0;
         /* A finite deadline may have expired while acquiring the fd. */
         if (!left && mali_sync_fd_pending(fd)) {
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
      if (!left || (abs_timeout_ns != UINT64_MAX && now_ns() >= abs_timeout_ns))
         return VK_TIMEOUT;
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
               VK_SYNC_FEATURE_CPU_WAIT | VK_SYNC_FEATURE_CPU_RESET | VK_SYNC_FEATURE_CPU_SIGNAL,
   .init = mali_sync_init,
   .finish = mali_sync_finish,
   .signal = mali_sync_signal,
   .reset = mali_sync_reset,
   .move = mali_sync_move,
   .wait = mali_sync_wait,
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
