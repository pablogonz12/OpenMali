/* SPDX-License-Identifier: MIT */
/* Host test of the per-submit MEM_SYNC policy in mali_backend_kbase.c (fake kernel from libkbase/src/backend_fake.c counts MEM_SYNC per BO).
 *  - an uncached exported BO (swapchain image) is host-lazy: no sync until bo_host_touch (vkMapMemory)
 *  - after bo_host_touch it is synced at EVERY submit (persistent map: the CPU may read/write it between any two submits)
 *  - a CACHED export (foreign CPU writers) is never lazy
 *  - an imported dma-buf: kbase_bo_import does not track_bo(), so imports are NOT synced per submit (pre-existing, not a regression of the lazy-export
 *    change; pinned here so a change is deliberate). Foreign CPU writers must use DMA_BUF_IOCTL_SYNC / implicit fences.
 *  - VkDeviceMemory (HOSTLAZY) is lazy until touched, then synced every submit
 *  - an arch 11 driver-internal BO (NOCOH) is never synced; with MALI_INT_NOCOH=0 it is
 *  - MALI_SYNC_DIRTY (CPU -> device): only a VkDeviceMemory BO this driver allocated (HOSTLAZY, not exported) whose CPU
 *    may have written it since the last sync is MEM_SYNCed at a submit. A BO mapped right now is always synced (the CPU
 *    can write between any two submits); after vkUnmapMemory one more submit covers the writes and then the BO is clean;
 *    vkFlushMappedMemoryRanges (bo_host_dirty) dirties it again; MALI_SYNC_DIRTY=0 restores one sync per submit; an
 *    exported (foreign-writer) or driver-internal BO is never skipped.
 *  - M15: per-BO write tracking. A fence wait CSYNCs only BOs marked with bo_wrote; the fake kernel models a
 *    non-coherent GPU (kb_fake_gpu_write writes a shadow that only MEM_SYNC type 2 makes visible), so an
 *    unmarked GPU write reads back as stale data - that is the case the test asserts on purpose first. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <errno.h>
#include "mali_backend.h"
#include "mali_crc.h"
#include "internal.h"
#include "kbase_uapi.h"

extern const struct mali_backend_ops mali_backend_kbase;
extern unsigned kb_fake_memsync_count(uint64_t va);
/* fake kernel: write into the BO's shadow (the fake "GPU cache"). The CPU mapping stays stale until a MEM_SYNC
 * type 2 (device->CPU) copies it back, so a skipped sync is observable as stale data. */
extern int kb_fake_gpu_write(uint64_t va, size_t off, const void *src, size_t len);

/* Only the focused test thread uses a synthetic clock or injects synthetic lock time. */
#define WAIT_LOCK_PROFILE_TICK_NS 17u
#define WAIT_LOCK_PROFILE_DELAY_NS 250000u
static _Thread_local bool profile_clock_enabled, profile_capture_next_lock;
static _Thread_local uint64_t profile_clock_ns, profile_lock_entry_ns, profile_next_lock_delay_ns;

int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t clock, struct timespec *ts)
{
   if (!profile_clock_enabled || clock != CLOCK_MONOTONIC)
      return __real_clock_gettime(clock, ts);
   profile_clock_ns += WAIT_LOCK_PROFILE_TICK_NS;
   ts->tv_sec = profile_clock_ns / 1000000000u;
   ts->tv_nsec = profile_clock_ns % 1000000000u;
   return 0;
}

int __real_pthread_mutex_lock(pthread_mutex_t *);
int __wrap_pthread_mutex_lock(pthread_mutex_t *mutex)
{
   if (profile_clock_enabled && profile_capture_next_lock) {
      profile_lock_entry_ns = profile_clock_ns;
      profile_clock_ns += profile_next_lock_delay_ns;
      profile_capture_next_lock = false;
   }
   return __real_pthread_mutex_lock(mutex);
}

static struct kb_ctx *injected_ctx;
int __real_kb_fence_wait_observe(struct kb_ctx *, int, int, void (*)(const struct kb_event *, void *), void *);
int __wrap_kb_fence_wait_observe(struct kb_ctx *ctx, int fd, int timeout,
                                 void (*observe)(const struct kb_event *, void *), void *user)
{
   return __real_kb_fence_wait_observe(injected_ctx ? injected_ctx : ctx, fd, timeout, observe, user);
}

static int fails;
#define EXPECT(c, ...) do { if (!(c)) { fails++; printf("FAIL  "); printf(__VA_ARGS__); printf("\n"); } else { printf("ok    "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Exercise only the concurrent request flag. The fake GPU shadow and MEM_SYNC
 * copies are not thread-safe, so payload writes happen outside these workers.
 * Each round has one request and two waits: the first races the request,
 * the second runs after publication. Exactly one sweep must cover the BO. */
struct sweep_stress {
   struct mali_kdev *k;
   struct mali_bo *bo;
   unsigned rounds, bad_rounds;
   pthread_barrier_t barrier;
};

static void *
stress_marker(void *arg)
{
   struct sweep_stress *s = arg;
   for (unsigned i = 0; i < s->rounds; i++) {
      pthread_barrier_wait(&s->barrier);
      mali_backend_kbase.bo_wrote(s->k, NULL);
      pthread_barrier_wait(&s->barrier);
   }
   return NULL;
}

static void *
stress_waiter(void *arg)
{
   struct sweep_stress *s = arg;
   volatile uint64_t cnt = 1;
   for (unsigned i = 0; i < s->rounds; i++) {
      unsigned before = kb_fake_memsync_count(s->bo->gpu_va);
      pthread_barrier_wait(&s->barrier);
      int r1 = mali_backend_kbase.wait_counter(s->k, &cnt, 1, 100);
      pthread_barrier_wait(&s->barrier);
      int r2 = mali_backend_kbase.wait_counter(s->k, &cnt, 1, 100);
      if (r1 || r2 || kb_fake_memsync_count(s->bo->gpu_va) != before + 1)
         s->bad_rounds++;
   }
   return NULL;
}

struct race_ctx {
   const struct mali_backend_ops *b;
   struct mali_kdev *k;
   struct mali_bo *bo;
   int event;
   pthread_barrier_t barrier;
   int error;
};

static void *
race_marker(void *arg)
{
   struct race_ctx *c = arg;
   pthread_barrier_wait(&c->barrier);
   for (int i = 0; i < 1000; i++) {
      c->b->bo_import_buffer_reader(c->k, c->bo);
      c->b->bo_host_touch(c->k, c->bo);
      c->b->bo_host_unmap(c->k, c->bo);
   }
   return NULL;
}

static void *
race_waiter(void *arg)
{
   struct race_ctx *c = arg;
   pthread_barrier_wait(&c->barrier);
   for (int i = 0; i < 1000; i++)
      if (c->b->fence_wait(c->k, c->event, 10) != 0)
         c->error = 1;
   return NULL;
}

static int test_profile_wait_lock(void)
{
   const struct mali_backend_ops *b = &mali_backend_kbase;
   struct mali_gpu_info gi = {.arch_major = 11, .uapi_major = 1, .uapi_minor = 21, .core_count = 2};
   struct mali_kdev *k;
   if (b->device_create(&gi, &k)) { printf("FAIL  wait-lock profile device_create\n"); return 1; }
   int event = eventfd(0, EFD_CLOEXEC);
   if (event < 0) { b->device_destroy(k); return 1; }

   const bool profile = getenv("MALI_PROF") != NULL;
   struct mali_wait_prof before = mali_wait_prof;
   profile_clock_enabled = true;
   int result = b->fence_wait(k, event, 0);
   profile_clock_enabled = false;
   EXPECT(result == -ETIMEDOUT && profile_clock_ns == 0 &&
          mali_wait_prof.wait_lock_ns == before.wait_lock_ns &&
          mali_wait_prof.kb_calls == before.kb_calls,
          "pending timeout-zero poll never enters the timed lock or backend wait");

   uint64_t ready = 1, backend_ns = 0;
   if (write(event, &ready, sizeof ready) != sizeof ready) {
      close(event);
      b->device_destroy(k);
      return 1;
   }
   for (unsigned i = 0; i < 2; i++) {
      before = mali_wait_prof;
      uint64_t delay = i ? WAIT_LOCK_PROFILE_DELAY_NS : 0;
      profile_clock_ns = 0;
      profile_next_lock_delay_ns = delay;
      profile_capture_next_lock = profile_clock_enabled = true;
      result = b->fence_wait(k, event, 10);
      profile_clock_enabled = false;
      uint64_t backend_delta = mali_wait_prof.kb_ns - before.kb_ns;
      EXPECT(result == 0 && !profile_capture_next_lock &&
             mali_wait_prof.fence_calls - before.fence_calls == profile &&
             mali_wait_prof.kb_calls - before.kb_calls == profile,
             "blocking wait preserves return and profile count (profile=%d, simulated=%u)", profile, i);
      EXPECT(profile_lock_entry_ns == (profile ? 3u : 2u) * WAIT_LOCK_PROFILE_TICK_NS,
             "only enabled profiling reads the additional clock before the lock (profile=%d)", profile);
      EXPECT(mali_wait_prof.wait_lock_ns - before.wait_lock_ns ==
             (profile ? WAIT_LOCK_PROFILE_TICK_NS + delay : 0) &&
             (profile ? backend_delta > 0 && (!i || backend_delta == backend_ns) : backend_delta == 0),
             "mutex elapsed is separate from backend wait (profile=%d, simulated=%u)", profile, i);
      backend_ns = backend_delta;
   }
   close(event);
   b->device_destroy(k);
   return fails != 0;
}

int main(int argc, char **argv)
{
   if (argc == 2 && !strcmp(argv[1], "--profile-wait-lock"))
      return test_profile_wait_lock();
   const struct mali_backend_ops *b = &mali_backend_kbase;
   struct mali_gpu_info gi = {.arch_major = 11, .uapi_major = 1, .uapi_minor = 21, .core_count = 2};
   struct mali_kdev *k;
   if (b->device_create(&gi, &k)) { printf("FAIL  device_create\n"); return 1; }

   struct mali_bo exp, expc, hl, imp, internal, src;
   int r = 0;
   r |= b->bo_alloc(k, 65536, MALI_BO_EXPORT, &exp);
   r |= b->bo_alloc(k, 65536, MALI_BO_EXPORT | MALI_BO_CACHED, &expc);
   r |= b->bo_alloc(k, 65536, MALI_BO_HOSTLAZY, &hl);
   r |= b->bo_alloc(k, 65536, 0, &internal);
   r |= b->bo_alloc(k, 65536, MALI_BO_EXPORT, &src);
   if (r) { printf("FAIL  bo_alloc\n"); return 1; }
   struct mali_bo hot;
   int hr = b->bo_alloc(k, 65536, MALI_BO_HOT | MALI_BO_COH, &hot);
   if (hr) { printf("FAIL  bo_alloc hot\n"); return 1; }
   int fd = b->bo_export(k, &src);
   if (fd < 0 || b->bo_import(k, fd, 65536, 0, &imp)) { printf("FAIL  bo_export/import\n"); return 1; }

   {
      struct mali_bo reader;
      unsetenv("MALI_SYNC_IMPORTS_ALWAYS");
      EXPECT(b->has_observable_imports && !b->has_observable_imports(k),
             "unread import does not need fence import sweep");
      setenv("MALI_SYNC_IMPORTS_ALWAYS", "1", 1);
      EXPECT(b->has_observable_imports(k), "always-sync makes unread import observable");
      unsetenv("MALI_SYNC_IMPORTS_ALWAYS");
      if (b->bo_import(k, fd, 65536, 0, &reader)) { printf("FAIL  reader import\n"); return 1; }
      b->bo_host_touch(k, &reader);
      EXPECT(b->has_observable_imports(k), "CPU-touched import requires fence sweep");
      b->bo_host_unmap(k, &reader);
      EXPECT(b->has_observable_imports(k), "unmapped import retains sticky CPU-reader state");
      b->bo_free(k, &reader);
      EXPECT(!b->has_observable_imports(k), "freed CPU reader no longer requires fence sweep");
   }

   {
      int event = eventfd(1, EFD_CLOEXEC);
      struct mali_bo reader, escape;
      if (b->bo_import(k, fd, 65536, 0, &reader) || b->bo_import(k, fd, 65536, 0, &escape)) {
         printf("FAIL  profile import allocation\n"); return 1;
      }
      unsetenv("MALI_SYNC_IMPORTS_ALWAYS");
      unsigned n = kb_fake_memsync_count(imp.gpu_va);
      EXPECT(event >= 0, "import test eventfd");
      if (event >= 0) {
         EXPECT(b->fence_wait(k, event, 10) == 0, "import blocking wait");
         EXPECT(kb_fake_memsync_count(imp.gpu_va) == n, "unmapped import skipped on blocking wait");
         b->bo_host_touch(k, &imp); /* vkMapMemory */
         n = kb_fake_memsync_count(imp.gpu_va);
         EXPECT(b->fence_wait(k, event, 10) == 0 && kb_fake_memsync_count(imp.gpu_va) == n + 1,
                "mapped import synced on blocking wait");
         unsigned char mapped_value = 0x52;
         for (int i = 0; i < 3; i++) {
            mapped_value++;
            EXPECT(kb_fake_gpu_write(imp.gpu_va, 0, &mapped_value, 1) == 0 &&
                   b->fence_wait(k, event, 10) == 0 && *(unsigned char *)imp.cpu == mapped_value,
                   "persistently mapped import sees GPU write after wait %d", i + 1);
         }
         b->bo_host_unmap(k, &imp);
         mapped_value = 0x69;
         EXPECT(kb_fake_gpu_write(imp.gpu_va, 0, &mapped_value, 1) == 0 &&
                b->fence_wait(k, event, 10) == 0, "GPU write and wait after unmap");
         b->bo_host_touch(k, &imp);
         EXPECT(*(unsigned char *)imp.cpu == mapped_value, "remap sees invalidated import");
         b->bo_host_unmap(k, &imp);
         n = kb_fake_memsync_count(imp.gpu_va);
         EXPECT(b->fence_wait(k, event, 10) == 0 && kb_fake_memsync_count(imp.gpu_va) == n + 1,
                "previously exposed import remains in sweep");

         const unsigned char value = 0xa7;
         EXPECT(kb_fake_gpu_write(reader.gpu_va, 0, &value, 1) == 0, "fake GPU writes imported image");
         n = kb_fake_memsync_count(reader.gpu_va);
         EXPECT(b->fence_wait(k, event, 10) == 0 && kb_fake_memsync_count(reader.gpu_va) == n,
                "driver image not synced before first CPU reader");
         b->bo_host_touch(k, &reader); /* present_image_cpu_sync, after the queue fence */
         EXPECT(kb_fake_memsync_count(reader.gpu_va) == n + 1 && *(unsigned char *)reader.cpu == value,
                "driver CPU reader receives fresh imported image");

         setenv("MALI_SYNC_IMPORTS_ALWAYS", "1", 1);
         n = kb_fake_memsync_count(escape.gpu_va);
         EXPECT(b->fence_wait(k, event, 10) == 0 && kb_fake_memsync_count(escape.gpu_va) == n + 1,
                "escape hatch syncs untouched import");
         n = kb_fake_memsync_count(escape.gpu_va);
         b->bo_host_touch(k, &escape);
         EXPECT(kb_fake_memsync_count(escape.gpu_va) == n, "escape hatch adds no lazy ioctl");
         unsetenv("MALI_SYNC_IMPORTS_ALWAYS");
         /* BindBufferMemory pins imported index/indirect buffers; app unmap must not lose the reader. */
         b->bo_import_buffer_reader(k, &escape);
         b->bo_host_unmap(k, &escape);
         n = kb_fake_memsync_count(escape.gpu_va);
         EXPECT(b->fence_wait(k, event, 10) == 0 && kb_fake_memsync_count(escape.gpu_va) == n + 1,
                "driver indirect buffer stays in sweep after application unmap");
         struct race_ctx race = {.b = b, .k = k, .bo = &escape, .event = event};
         pthread_t marker, waiter;
         pthread_barrier_init(&race.barrier, NULL, 3);
         int m = pthread_create(&marker, NULL, race_marker, &race);
         int w = pthread_create(&waiter, NULL, race_waiter, &race);
         if (m || w) {
            printf("FAIL  cannot start concurrent test\n");
            return 1;
         }
         pthread_barrier_wait(&race.barrier);
         pthread_join(marker, NULL);
         pthread_join(waiter, NULL);
         pthread_barrier_destroy(&race.barrier);
         n = kb_fake_memsync_count(escape.gpu_va);
         EXPECT(!race.error && b->fence_wait(k, event, 10) == 0 &&
                kb_fake_memsync_count(escape.gpu_va) == n + 1,
                "concurrent import reader marking and fence sweeps remain tracked");
         close(event);
      }
      b->bo_free(k, &reader);
      b->bo_free(k, &escape);
   }
   {  /* hot BO (arena): written only by the frame build, so host_sync leaves it to submit_cs: exactly one MEM_SYNC per CS submit */
      unsigned h0n = kb_fake_memsync_count(hot.gpu_va);
      b->host_sync(k);
      EXPECT(kb_fake_memsync_count(hot.gpu_va) == h0n, "host_sync: hot BO not synced (%u)", kb_fake_memsync_count(hot.gpu_va) - h0n);
      uint64_t c0s[8] = {0};
      b->submit_cs(k, c0s, 0);
      EXPECT(kb_fake_memsync_count(hot.gpu_va) - h0n == 1, "submit_cs: hot BO synced once (%u)", kb_fake_memsync_count(hot.gpu_va) - h0n);
   }
   unsigned e0 = kb_fake_memsync_count(exp.gpu_va), c0 = kb_fake_memsync_count(expc.gpu_va), h0 = kb_fake_memsync_count(hl.gpu_va),
            i0 = kb_fake_memsync_count(imp.gpu_va), n0 = kb_fake_memsync_count(internal.gpu_va);
   uint64_t cs[8] = {0};
   enum { N = 5 };
   for (int s = 0; s < 2; s++) {
      for (int i = 0; i < N; i++) { b->host_sync(k); b->submit_cs(k, cs, 0); }
      if (s == 0) {
         EXPECT(kb_fake_memsync_count(exp.gpu_va) == e0, "unmapped uncached export: no MEM_SYNC in %d submits", N);
         EXPECT(kb_fake_memsync_count(hl.gpu_va) == h0, "unmapped VkDeviceMemory (HOSTLAZY): no MEM_SYNC in %d submits", N);
         b->bo_host_touch(k, &exp);   /* vkMapMemory */
         b->bo_host_touch(k, &hl);
         e0 = kb_fake_memsync_count(exp.gpu_va); h0 = kb_fake_memsync_count(hl.gpu_va);
      }
   }
   EXPECT(kb_fake_memsync_count(exp.gpu_va) - e0 >= N, "mapped export (persistent map): synced at each of %d submits (%u)", N, kb_fake_memsync_count(exp.gpu_va) - e0);
   EXPECT(kb_fake_memsync_count(hl.gpu_va) - h0 >= N, "mapped VkDeviceMemory: synced at each of %d submits (%u)", N, kb_fake_memsync_count(hl.gpu_va) - h0);
   EXPECT(kb_fake_memsync_count(expc.gpu_va) - c0 >= 2 * N, "CACHED export: never lazy, synced at each submit (%u)", kb_fake_memsync_count(expc.gpu_va) - c0);
   EXPECT(kb_fake_memsync_count(imp.gpu_va) - i0 == 0, "imported dma-buf: no CPU-to-device submit MEM_SYNC");


   /* ---- MALI_SYNC_DIRTY: CPU -> device MEM_SYNC only for the BOs the CPU may have written ---- */
   {
      struct mali_bo u, ex;
      /* The policy is read from the environment at every sync, so an inherited MALI_SYNC_DIRTY=0 would make the
       * default-policy assertions below fail (everything synced). Save the caller's value, run the default policy, then
       * the =0 case, and restore it (unsetenv when it was unset). */
      char *env_dirty = getenv("MALI_SYNC_DIRTY") ? strdup(getenv("MALI_SYNC_DIRTY")) : NULL;
      unsetenv("MALI_SYNC_DIRTY");
      if (b->bo_alloc(k, 65536, MALI_BO_HOSTLAZY, &u) || b->bo_alloc(k, 65536, MALI_BO_EXPORT, &ex)) {
         printf("FAIL  bo_alloc dirty\n");
         return 1;
      }
      unsigned d0 = kb_fake_memsync_count(u.gpu_va), x0 = kb_fake_memsync_count(ex.gpu_va);
      b->host_sync(k);
      EXPECT(kb_fake_memsync_count(u.gpu_va) == d0, "dirty: an unmapped, never-touched VkDeviceMemory BO is lazy (%u)", kb_fake_memsync_count(u.gpu_va) - d0);
      for (int i = 0; i < 5; i++) b->host_sync(k);
      EXPECT(kb_fake_memsync_count(u.gpu_va) == d0, "dirty: nothing written -> skipped at 5 more submits (%u)", kb_fake_memsync_count(u.gpu_va) - d0);
      b->bo_host_touch(k, &u);   /* vkMapMemory */
      memset(u.cpu, 0x5a, 64);
      for (int i = 0; i < 3; i++) b->host_sync(k);
      EXPECT(kb_fake_memsync_count(u.gpu_va) == d0 + 3, "dirty: a mapped BO is synced at each submit (%u)", kb_fake_memsync_count(u.gpu_va) - d0);
      b->bo_host_unmap(k, &u);   /* vkUnmapMemory */
      b->host_sync(k);
      unsigned after = kb_fake_memsync_count(u.gpu_va);
      EXPECT(after == d0 + 4, "dirty: the submit after the unmap covers those writes (%u)", after - d0);
      for (int i = 0; i < 3; i++) b->host_sync(k);
      EXPECT(kb_fake_memsync_count(u.gpu_va) == after, "dirty: ... and then the BO is clean (%u)", kb_fake_memsync_count(u.gpu_va) - after);
      b->bo_host_dirty(k, &u);   /* vkFlushMappedMemoryRanges after the unmap */
      b->host_sync(k);
      EXPECT(kb_fake_memsync_count(u.gpu_va) == after + 1, "dirty: an explicit flush dirties it again (%u)", kb_fake_memsync_count(u.gpu_va) - after);
      /* A BO that is dirty for the GPU with the frame still in flight is not lost: the next submit syncs it again (the
       * flag is only cleared by a sync, and a sync happens before every kick that could need the data). */
      for (int i = 0; i < 3; i++) { b->host_sync(k); b->submit_cs(k, cs, 0); }
      EXPECT(kb_fake_memsync_count(u.gpu_va) == after + 1, "dirty: host_sync+submit keeps it clean (%u)", kb_fake_memsync_count(u.gpu_va) - after);
      /* Exported dma-buf: a foreign CPU writer can map it without telling us, so it keeps the old per-submit sync. */
      b->bo_host_touch(k, &ex);
      b->bo_host_unmap(k, &ex);
      b->host_sync(k);
      x0 = kb_fake_memsync_count(ex.gpu_va);
      for (int i = 0; i < 3; i++) b->host_sync(k);
      EXPECT(kb_fake_memsync_count(ex.gpu_va) == x0 + 3, "dirty: an exported BO is still synced at each submit (%u)", kb_fake_memsync_count(ex.gpu_va) - x0);
      setenv("MALI_SYNC_DIRTY", "0", 1);
      unsigned b0 = kb_fake_memsync_count(u.gpu_va);
      for (int i = 0; i < 3; i++) b->host_sync(k);
      EXPECT(kb_fake_memsync_count(u.gpu_va) == b0 + 3, "MALI_SYNC_DIRTY=0: one MEM_SYNC per submit again (%u)", kb_fake_memsync_count(u.gpu_va) - b0);
      if (env_dirty) { setenv("MALI_SYNC_DIRTY", env_dirty, 1); free(env_dirty); } else unsetenv("MALI_SYNC_DIRTY");
      b->bo_free(k, &u);
      b->bo_free(k, &ex);
   }

   /* ---- M15: per-BO write tracking for the fence wait (MALI_SYNC_TRACK, MALI_SYNC_ALL) ---- */
   {
      enum { NB = 5 };
      struct mali_bo wb[NB];
      unsigned base[NB];
      for (int i = 0; i < NB; i++) {
         if (b->bo_alloc(k, 65536, MALI_BO_HOSTLAZY, &wb[i])) { printf("FAIL  bo_alloc write-track\n"); return 1; }
         b->bo_host_touch(k, &wb[i]);   /* app-mapped: these are the BOs the old code swept on every wait */
         memset(wb[i].cpu, 0x11, 64);
         base[i] = kb_fake_memsync_count(wb[i].gpu_va);
      }
      static volatile uint64_t c3 = 1;

      /* (a) no marks, no writes: a fence wait must not CSYNC anything */
      b->wait_counter(k, &c3, 1, 100);
      bool clean = true;
      for (int i = 0; i < NB; i++) clean &= kb_fake_memsync_count(wb[i].gpu_va) == base[i];
      EXPECT(clean, "no GPU write marked: a fence wait CSYNCs no BO (old code: %d)", NB);

      /* (b) the GPU writes BO 0 but the driver does not mark it: the CPU still reads the old bytes. This is the
       *     stale-data case; it must be *observable* here, otherwise the test could not catch a missing sync. */
      uint32_t gpu_val = 0xdeadbeef;
      if (kb_fake_gpu_write(wb[0].gpu_va, 0, &gpu_val, sizeof gpu_val)) { printf("FAIL  kb_fake_gpu_write\n"); return 1; }
      b->wait_counter(k, &c3, 1, 100);
      uint32_t seen = 0;
      memcpy(&seen, wb[0].cpu, sizeof seen);
      EXPECT(seen == 0x11111111, "unmarked GPU write stays invisible to the CPU (stale 0x%08x), i.e. the model detects a missing sync", seen);
      EXPECT(kb_fake_memsync_count(wb[0].gpu_va) == base[0], "unmarked BO: still no MEM_SYNC");

      /* (c) the same write, marked: exactly that BO is CSYNCed and the CPU sees the data */
      b->bo_wrote(k, &wb[0]);
      b->wait_counter(k, &c3, 1, 100);
      memcpy(&seen, wb[0].cpu, sizeof seen);
      EXPECT(seen == 0xdeadbeef, "marked GPU write is visible after the wait (0x%08x)", seen);
      EXPECT(kb_fake_memsync_count(wb[0].gpu_va) == base[0] + 1, "marked BO: exactly one device->CPU MEM_SYNC (%u)", kb_fake_memsync_count(wb[0].gpu_va) - base[0]);
      bool others_clean = true;
      for (int i = 1; i < NB; i++) others_clean &= kb_fake_memsync_count(wb[i].gpu_va) == base[i];
      EXPECT(others_clean, "unmarked BOs of the same device: no MEM_SYNC at that wait");

      /* (d) no mark is lost while a frame is in flight: mark, mark again (two frames), one wait covers both */
      uint32_t a1 = 0x0a0a0a0a, a2 = 0x0b0b0b0b;
      kb_fake_gpu_write(wb[1].gpu_va, 0, &a1, sizeof a1);
      b->bo_wrote(k, &wb[1]);
      kb_fake_gpu_write(wb[1].gpu_va, 0, &a2, sizeof a2);
      b->bo_wrote(k, &wb[1]);   /* second mark before any wait: must not be folded away */
      b->wait_counter(k, &c3, 1, 100);
      memcpy(&seen, wb[1].cpu, sizeof seen);
      EXPECT(seen == a2, "two marks on one BO before a wait are both covered (0x%08x)", seen);

      /* (e) a mark is not re-synced by the next wait with no new write */
      unsigned q0 = kb_fake_memsync_count(wb[1].gpu_va);
      b->wait_counter(k, &c3, 1, 100);
      EXPECT(kb_fake_memsync_count(wb[1].gpu_va) == q0, "already-synced BO is not CSYNCed again by the next wait");

      /* (f) front end could not place a write (bo_wrote(NULL)): one full sweep, then back to tracking */
      kb_fake_gpu_write(wb[2].gpu_va, 0, &gpu_val, sizeof gpu_val);
      b->bo_wrote(k, NULL);
      b->wait_counter(k, &c3, 1, 100);
      memcpy(&seen, wb[2].cpu, sizeof seen);
      EXPECT(seen == 0xdeadbeef, "unplaceable write: the fallback sweeps every BO and the data is visible");
      bool swept = true;
      for (int i = 0; i < NB; i++) swept &= kb_fake_memsync_count(wb[i].gpu_va) > base[i];
      EXPECT(swept, "unplaceable write: one full sweep covered all %d BOs", NB);
      unsigned after_sweep = kb_fake_memsync_count(wb[0].gpu_va);
      b->wait_counter(k, &c3, 1, 100);
      EXPECT(kb_fake_memsync_count(wb[0].gpu_va) == after_sweep, "the sweep is one-shot: tracking resumes");

      /* (h) a CPU->device sync cannot sweep, so it must not consume a pending device->CPU sweep request:
       * a plain read-then-clear in mem_sync_bos() dropped an unplaced write there and it was never CSYNCed. */
      uint32_t hval = 0x0c0c0c0c;
      b->bo_wrote(k, NULL);                /* the front end could not place a write: sweep at the next wait */
      b->host_sync(k);                     /* op 1: CPU -> device, cannot sweep: must leave the request alone */
      EXPECT(kb_fake_gpu_write(wb[3].gpu_va, 4, &hval, sizeof hval) == 0, "fake GPU writes unplaced payload");
      EXPECT(b->wait_counter(k, &c3, 1, 100) == 0, "device->CPU fallback wait completes");
      memcpy(&seen, wb[3].cpu + 4, sizeof seen);
      EXPECT(seen == 0x0c0c0c0c, "a CPU->device sync does not discard the pending sweep (read 0x%08x)", seen);

      /* (i) Race request publication with a sweep, then drain the request
       * after both workers reach the barrier. Fail closed on any join error:
       * another wait could otherwise hang behind a stalled worker. */
      struct sweep_stress st = {.k = k, .bo = &wb[4], .rounds = 1000};
      pthread_t mth, wth;
      if (pthread_barrier_init(&st.barrier, NULL, 2) ||
          pthread_create(&mth, NULL, stress_marker, &st) ||
          pthread_create(&wth, NULL, stress_waiter, &st)) {
         fprintf(stderr, "FAIL  cannot start fallback sweep stress\n");
         return 1;
      }
      struct timespec dl;
      if (clock_gettime(CLOCK_REALTIME, &dl))
         return 1;
      dl.tv_sec += 60;
      int j1 = pthread_timedjoin_np(mth, NULL, &dl);
      int j2 = pthread_timedjoin_np(wth, NULL, &dl);
      if (j1 || j2) {
         fprintf(stderr, "FAIL  fallback sweep stress timed join %d/%d\n", j1, j2);
         return 1;
      }
      pthread_barrier_destroy(&st.barrier);
      EXPECT(st.bad_rounds == 0, "exactly one sweep per request in %u concurrent rounds (%u bad)", st.rounds, st.bad_rounds);
      uint32_t last = 0xfacade11;
      EXPECT(kb_fake_gpu_write(wb[4].gpu_va, 8, &last, sizeof last) == 0, "fake GPU writes after worker joins");
      b->bo_wrote(k, NULL);
      EXPECT(b->wait_counter(k, &c3, 1, 100) == 0, "final fallback sweep completes");
      memcpy(&seen, wb[4].cpu + 8, sizeof seen);
      EXPECT(seen == last, "after the stress the last unplaced write is swept (0x%08x)", seen);

      /* (g) escape hatch: MALI_SYNC_ALL=1 restores the old behaviour (every mapped BO, every wait) */
      setenv("MALI_SYNC_ALL", "1", 1);
      b->wait_counter(k, &c3, 1, 100);
      bool all = true;
      for (int i = 0; i < NB; i++) all &= kb_fake_memsync_count(wb[i].gpu_va) > base[i];
      EXPECT(all, "MALI_SYNC_ALL=1: every mapped BO is CSYNCed (old behaviour)");
      unsetenv("MALI_SYNC_ALL");

      /* ---- measurement: 300 fence waits, 5 BOs, one BO written per frame ---- */
      double best_track = 1e30, best_all = 1e30;
      unsigned n_track = 0, n_all = 0;
      for (int pass = 0; pass < 3; pass++) {   /* 3 passes: report the best, the host fake backend is noisy */
         unsigned i0 = kb_fake_memsync_count(wb[0].gpu_va), i1 = kb_fake_memsync_count(wb[1].gpu_va),
                  i2 = kb_fake_memsync_count(wb[2].gpu_va), i3 = kb_fake_memsync_count(wb[3].gpu_va),
                  i4 = kb_fake_memsync_count(wb[4].gpu_va);
         struct timespec t0, t1;
         clock_gettime(CLOCK_MONOTONIC, &t0);
         for (int f = 0; f < 300; f++) {
            b->bo_wrote(k, &wb[f % NB]);
            b->wait_counter(k, &c3, 1, 100);
         }
         clock_gettime(CLOCK_MONOTONIC, &t1);
         double us = (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3;
         if (us < best_track) best_track = us;
         n_track = (kb_fake_memsync_count(wb[0].gpu_va) - i0) + (kb_fake_memsync_count(wb[1].gpu_va) - i1) +
                   (kb_fake_memsync_count(wb[2].gpu_va) - i2) + (kb_fake_memsync_count(wb[3].gpu_va) - i3) +
                   (kb_fake_memsync_count(wb[4].gpu_va) - i4);

         i0 = kb_fake_memsync_count(wb[0].gpu_va); i1 = kb_fake_memsync_count(wb[1].gpu_va);
         i2 = kb_fake_memsync_count(wb[2].gpu_va); i3 = kb_fake_memsync_count(wb[3].gpu_va);
         i4 = kb_fake_memsync_count(wb[4].gpu_va);
         setenv("MALI_SYNC_ALL", "1", 1);
         clock_gettime(CLOCK_MONOTONIC, &t0);
         for (int f = 0; f < 300; f++)
            b->wait_counter(k, &c3, 1, 100);
         clock_gettime(CLOCK_MONOTONIC, &t1);
         unsetenv("MALI_SYNC_ALL");
         us = (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3;
         if (us < best_all) best_all = us;
         n_all = (kb_fake_memsync_count(wb[0].gpu_va) - i0) + (kb_fake_memsync_count(wb[1].gpu_va) - i1) +
                 (kb_fake_memsync_count(wb[2].gpu_va) - i2) + (kb_fake_memsync_count(wb[3].gpu_va) - i3) +
                 (kb_fake_memsync_count(wb[4].gpu_va) - i4);
      }
      printf("M15 sync bench (host fake kernel, 300 fence waits, 5 app-mapped BOs):\n");
      printf("  before (MALI_SYNC_ALL=1): MEM_SYNC %u total = %.2f/wait, %.2f us/wait\n", n_all, n_all / 300.0, best_all / 300.0);
      printf("  after  (per-BO tracking): MEM_SYNC %u total = %.2f/wait, %.2f us/wait\n", n_track, n_track / 300.0, best_track / 300.0);
      printf("  reduction: %.1fx fewer MEM_SYNC ioctls, %.1fx less wait latency\n",
             n_all ? (double)n_all / (double)(n_track ? n_track : 1) : 1.0, best_track > 0 ? best_all / best_track : 1.0);
      EXPECT(n_track >= 300 && n_track <= 600, "tracking syncs the written BO only (+ the in-flight one): %u MEM_SYNC for 300 waits", n_track);
      EXPECT(n_all == 1500, "full sweep: 5 BOs x 300 waits = %u", n_all);
   }
   /* the device -> CPU direction after a fence wait covers mapped BOs only */
   unsigned before = kb_fake_memsync_count(exp.gpu_va);
   static volatile uint64_t cnt = 1;
   b->wait_counter(k, &cnt, 1, 100);
   EXPECT(kb_fake_memsync_count(exp.gpu_va) == before, "mapped export with no GPU-write mark: no device->CPU sync (M15 tracking)");
   b->bo_wrote(k, &exp);
   b->wait_counter(k, &cnt, 1, 100);
   EXPECT(kb_fake_memsync_count(exp.gpu_va) > before, "mapped export: device->CPU invalidate after a counter wait, once the GPU wrote it");
   if (getenv("MALI_PROF")) {
      for (int i = 0; i < 200; i++) {
         b->host_sync(k);
         b->submit_cs(k, cs, 0);
      }
      int event = eventfd(1, EFD_CLOEXEC);
      EXPECT(event >= 0, "profile eventfd available");
      if (event >= 0) {
         struct mali_wait_prof start = mali_wait_prof;
         unsigned imports = kb_fake_memsync_count(imp.gpu_va);
         for (int i = 0; i < 200; i++) {
            b->fence_wait(k, event, 0);
            b->fence_wait(k, event, 10);
         }
         EXPECT(mali_wait_prof.fence_calls - start.fence_calls == 400 &&
                mali_wait_prof.kb_calls - start.kb_calls == 200,
                "profile counts polls, blocking waits and kernel waits");
         EXPECT(kb_fake_memsync_count(imp.gpu_va) - imports == 200,
                "only blocking waits sync imports");
         close(event);
      }
   }
   {
      int p[2], fence = eventfd(0, EFD_CLOEXEC);
      if (pipe(p) != 0 || fence < 0) { printf("FAIL  OOM injection descriptors\n"); return 1; }
      struct kb_ctx fake = {.fd = p[0]};
      struct base_csf_notification n = {.type = BASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR};
      n.payload.csg_error.handle = 7;
      n.payload.csg_error.error.error_type = BASE_GPU_QUEUE_GROUP_ERROR_TILER_HEAP_OOM;
      EXPECT(write(p[1], &n, sizeof n) == sizeof n, "write OOM notification");
      injected_ctx = &fake;
      EXPECT(!atomic_load(&mali_crc_off), "CRC initially enabled");
      EXPECT(b->fence_wait(k, fence, 10) == -EIO, "fatal OOM fails the fence wait");
      EXPECT(atomic_load(&mali_crc_off), "fatal OOM disables process-wide CRC");
      injected_ctx = NULL;
      close(p[0]); close(p[1]); close(fence);
   }
   b->device_destroy(k);
   printf("{\"test\":\"t_memsync\",\"pass\":%s}\n", fails ? "false" : "true");
   return fails != 0;
}
