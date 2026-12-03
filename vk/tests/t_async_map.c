/* SPDX-License-Identifier: MIT
 * Backend-level fake-kbase test: KCPU ordering and a CPU reader admission.
 * The fake GPU does NOT execute the CS wait; this is not a GPU ordering test.
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include "mali_backend.h"
#include "kbase_uapi.h"

extern const struct mali_backend_ops mali_backend_kbase;
extern void mali_test_gate_lose_device(struct mali_kdev *k);
extern int mali_test_notification_fd(struct mali_kdev *k);
extern unsigned mali_test_queue_group(struct mali_kdev *k);
/* Only the fake backend test uses eventfd as a simulated sync_file. */
int mali_test_gate_status(void *data, int fd, int *status)
{
   (void)data;
   uint64_t value;
   if (read(fd, &value, sizeof(value)) != sizeof(value)) return -EIO;
   *status = value == 1 ? 1 : -EIO;
   return 0;
}
struct test {
   const struct mali_backend_ops *be;
   struct mali_kdev *dev;
   struct mali_bo *bo;
   pthread_mutex_t lock;
   pthread_cond_t cv;
   bool done;
   int rc;
};
static void *reader(void *arg)
{
   struct test *t = arg;
   int r = t->be->bo_host_touch(t->dev, t->bo);
   pthread_mutex_lock(&t->lock);
   t->rc = r;
   t->done = true;
   pthread_cond_signal(&t->cv);
   pthread_mutex_unlock(&t->lock);
   return NULL;
}

struct counter_test {
   const struct mali_backend_ops *be;
   struct mali_kdev *dev;
   volatile uint64_t counter;
   pthread_mutex_t lock;
   bool done;
   int rc;
};
static void *counter_waiter(void *arg)
{
   struct counter_test *t = arg;
   int r = t->be->wait_counter(t->dev, &t->counter, 1, 30);
   pthread_mutex_lock(&t->lock);
   t->rc = r;
   t->done = true;
   pthread_mutex_unlock(&t->lock);
   return NULL;
}
static bool test_pending_counter(const struct mali_backend_ops *b, struct mali_kdev *k)
{
   int fd = eventfd(0, EFD_CLOEXEC);
   if (fd < 0 || b->submit_ext_gate(k, fd)) return false;
   struct counter_test t = {.be = b, .dev = k, .lock = PTHREAD_MUTEX_INITIALIZER};
   pthread_t thread;
   if (pthread_create(&thread, NULL, counter_waiter, &t)) return false;
   usleep(120000); /* Four times the frame wait budget, while the gate is held. */
   pthread_mutex_lock(&t.lock);
   bool early = t.done;
   pthread_mutex_unlock(&t.lock);
   uint64_t one = 1;
   bool wrote = write(fd, &one, sizeof(one)) == sizeof(one);
   pthread_join(thread, NULL);
   close(fd);
   pthread_mutex_destroy(&t.lock);
   bool pass = !early && wrote && t.rc == -ETIMEDOUT;
   printf("{\"test\":\"pending_gate_frame_timeout\",\"pass\":%s}\n", pass ? "true" : "false");
   return pass;
}
static bool test_error_and_destroy(const struct mali_backend_ops *b, const struct mali_gpu_info *gi)
{
   struct mali_kdev *k = NULL;
   int p[2];
   if (pipe(p) || b->device_create(gi, &k)) return false;
   close(p[1]); /* fake error-fence: POLLHUP */
   if (b->submit_ext_gate(k, p[0])) return false;
   close(p[0]);
   bool lost = false;
   for (int i = 0; i < 2000 && !(lost = b->device_lost(k)); i++)
      usleep(1000);
   int next = eventfd(0, EFD_CLOEXEC);
   bool rejected = next >= 0 && b->submit_ext_gate(k, next) == -EIO;
   if (next >= 0) close(next);
   b->device_destroy(k);
   if (b->device_create(gi, &k)) return false;
   next = eventfd(0, EFD_CLOEXEC);
   bool pending = next >= 0 && b->submit_ext_gate(k, next) == 0;
   if (next >= 0) close(next);
   b->device_destroy(k); /* must cancel and join without a fence signal */
   printf("{\"test\":\"gate_error_and_destroy\",\"pass\":%s}\n",
          lost && rejected && pending ? "true" : "false");
   return lost && rejected && pending;
}
static bool test_drain_device_loss(const struct mali_backend_ops *b, const struct mali_gpu_info *gi)
{
   struct mali_kdev *k = NULL;
   struct mali_bo source, imp;
   if (b->device_create(gi, &k) || b->bo_alloc(k, 65536, MALI_BO_EXPORT, &source)) return false;
   int dma = b->bo_export(k, &source), fence = eventfd(0, EFD_CLOEXEC);
   if (dma < 0 || fence < 0 || b->bo_import(k, dma, 65536, 0, &imp) ||
       b->submit_ext_gate(k, fence)) return false;
   struct test t = { .be = b, .dev = k, .bo = &imp,
                     .lock = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
   pthread_t thread;
   if (pthread_create(&thread, NULL, reader, &t)) return false;
   bool admitted = false, done = false;
   for (int i = 0; i < 2000 && !(admitted = b->has_observable_imports(k)); i++) usleep(1000);
   mali_test_gate_lose_device(k);
   for (int i = 0; i < 2000; i++) {
      pthread_mutex_lock(&t.lock);
      done = t.done;
      pthread_mutex_unlock(&t.lock);
      if (done) break;
      usleep(1000);
   }
   /* Unblock a broken implementation before joining; it still fails the test. */
   uint64_t one = 1;
   if (!done) (void)write(fence, &one, sizeof(one));
   pthread_join(thread, NULL);
   bool pass = admitted && done && t.rc == -EIO;
   close(fence); close(dma);
   pthread_cond_destroy(&t.cv); pthread_mutex_destroy(&t.lock);
   b->bo_free(k, &imp); b->bo_free(k, &source); b->device_destroy(k);
   printf("{\"test\":\"drain_device_loss\",\"pass\":%s}\n", pass ? "true" : "false");
   return pass;
}
static bool test_drain_queue_fault(const struct mali_backend_ops *b, const struct mali_gpu_info *gi)
{
   struct mali_kdev *k = NULL;
   struct mali_bo source, imp;
   if (b->device_create(gi, &k) || b->bo_alloc(k, 65536, MALI_BO_EXPORT, &source)) return false;
   int dma = b->bo_export(k, &source), fence = eventfd(0, EFD_CLOEXEC), p[2];
   if (dma < 0 || fence < 0 || b->bo_import(k, dma, 65536, 0, &imp) ||
       b->submit_ext_gate(k, fence) || pipe(p)) return false;
   /* Replace only the underlying fake device fd with a notification pipe.
    * Its number stays unchanged, so fake ioctls continue to use that context. */
   int device_fd = mali_test_notification_fd(k), saved_fd = dup(device_fd);
   if (saved_fd < 0 || dup2(p[0], device_fd) < 0) return false;
   close(p[0]);
   struct test t = { .be = b, .dev = k, .bo = &imp,
                     .lock = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
   pthread_t thread;
   if (pthread_create(&thread, NULL, reader, &t)) return false;
   bool admitted = false, done = false;
   for (int i = 0; i < 2000 && !(admitted = b->has_observable_imports(k)); i++) usleep(1000);
   struct base_csf_notification n = { .type = BASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR };
   n.payload.csg_error.handle = mali_test_queue_group(k);
   n.payload.csg_error.error.error_type = BASE_GPU_QUEUE_GROUP_ERROR_TILER_HEAP_OOM;
   bool injected = write(p[1], &n, sizeof(n)) == sizeof(n);
   for (int i = 0; i < 2000; i++) {
      pthread_mutex_lock(&t.lock);
      done = t.done;
      pthread_mutex_unlock(&t.lock);
      if (done) break;
      usleep(1000);
   }
   uint64_t one = 1;
   if (!done) (void)write(fence, &one, sizeof(one));
   pthread_join(thread, NULL);
   bool pass = admitted && injected && done && t.rc == -EIO;
   if (dup2(saved_fd, device_fd) < 0) pass = false;
   close(saved_fd); close(p[1]); close(fence); close(dma);
   pthread_cond_destroy(&t.cv); pthread_mutex_destroy(&t.lock);
   b->bo_free(k, &imp); b->bo_free(k, &source); b->device_destroy(k);
   printf("{\"test\":\"drain_queue_fault\",\"pass\":%s}\n", pass ? "true" : "false");
   return pass;
}
int main(void)
{
   const struct mali_backend_ops *b = &mali_backend_kbase;
   struct mali_gpu_info gi = { .arch_major = 11, .uapi_major = 1, .uapi_minor = 21, .core_count = 2 };
   struct mali_kdev *k = NULL;
   struct mali_bo source, imp;
   if (b->device_create(&gi, &k) || b->bo_alloc(k, 65536, MALI_BO_EXPORT, &source)) return 1;
   if (!test_pending_counter(b, k)) return 1;
   int dma = b->bo_export(k, &source), fence = eventfd(0, EFD_CLOEXEC);
   if (dma < 0 || fence < 0 || b->bo_import(k, dma, 65536, 0, &imp) || b->submit_ext_gate(k, fence))
      return 1;
   struct test t = { .be = b, .dev = k, .bo = &imp,
                     .lock = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };
   pthread_t thread;
   if (pthread_create(&thread, NULL, reader, &t)) return 1;
   /* The snapshot is protected by bo_lock and turns true only after the
    * reader transition. A timeout is failure, not evidence of admission. */
   bool admitted = false;
   for (int i = 0; i < 2000 && !(admitted = b->has_observable_imports(k)); i++)
      usleep(1000);
   pthread_mutex_lock(&t.lock);
   bool early = t.done;
   pthread_mutex_unlock(&t.lock);
   /* Once the reader transition has begun, admission must recheck while
    * holding the submit lock, even if an earlier snapshot was clear. */
   int rejected = b->submit_ext_gate(k, fence);
   uint64_t one = 1;
   ssize_t wrote = write(fence, &one, sizeof one);
   pthread_join(thread, NULL);
   bool pass = admitted && !early && rejected == -EBUSY && wrote == sizeof one && !t.rc;
   close(fence);
   close(dma);
   pthread_cond_destroy(&t.cv);
   pthread_mutex_destroy(&t.lock);
   b->bo_free(k, &imp);
   b->bo_free(k, &source);
   b->device_destroy(k);
   printf("{\"test\":\"async_map_drain\",\"pass\":%s}\n", pass ? "true" : "false");
   return pass && test_error_and_destroy(b, &gi) && test_drain_device_loss(b, &gi) &&
          test_drain_queue_fault(b, &gi) ? 0 : 1;
}
