/* SPDX-License-Identifier: MIT */
/* Real backend over libkbase (driver/libkbase): probe GPU id/arch/cores from kbase_props and own
 * one kernel context plus one CSF queue per VkDevice. */
#include "mali_backend.h"
#include "mali_crc.h"
#include "mali_ring_wait.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <poll.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "kbase.h"
#include "kbase_wait_worker.h"
#include "kbase_cs.h"
#include "kbase_uapi.h"

extern uint64_t kb_bo_extra_flags; /* libkbase bo.c: OR'd into plain GPU allocations */

#define POOL_MAX_ENTS 64
#define POOL_DEFAULT_BYTES (64u << 20)   /* MALI_BO_POOL_MB overrides, 0 disables */
#define POOL_MAX_BO_BYTES (16u << 20)    /* bigger BOs are really freed: one of them must not flush the whole pool */

struct mali_kdev {
   struct kb_ctx *ctx;
   struct kb_queue queue;
   bool queue_live;

   /* M4 submit state */
   pthread_mutex_t submit_lock; /* queue ring, KCPU queue, target counter */
   pthread_mutex_t wait_lock;   /* notification reads (kb_fence_wait) */
   struct kb_bo cqs;            /* CSF_EVENT BO: u64 counter at +0 */
   bool cqs_live;
   uint64_t target;             /* value the counter reaches after the last submit */
   uint64_t gate_target;        /* foreign-fence gate (u64 at cqs + KB_CQS_STRIDE): value it reaches once every gate so far opened */
   unsigned long submits;
   unsigned long fault_at;      /* MALI_FAULT_INJECT=n: the n-th submit carries an invalid instruction */
   atomic_bool lost;
   struct kb_kcpu_release_queue gate_release;
   struct kb_wait_worker *gate_worker;
   unsigned dbg;                /* MALI_SUBMIT_DBG bit mask (DBG_*) */

   /* M9: every BO handed out by bo_alloc (MEM_SYNC list for COHERENT_LOCAL on arch 13) */
   pthread_mutex_t bo_lock;
   struct kb_bo **bos;
   unsigned nbos, capbos;
   bool sync_all_pending;   /* M15: a write the front end could not pin to a BO: next device->CPU sync sweeps everything */
   struct {
      uint64_t calls, ns, ioctls, bytes, mapped, dirty, internal, imported, imported_bytes, other;
   } memprof[5]; /* guarded by bo_lock */

   /* Free list of recently freed VkDeviceMemory BOs (HOSTLAZY only), oldest first; guarded by bo_lock. A hit skips MEM_ALLOC + mmap (+ the zero/flush of a
    * CACHED BO) and the matching MEM_FREE + munmap. Pooled BOs are not in bos[] (no MEM_SYNC for them). */
   struct pool_ent {
      struct kb_bo *bo;
      uint32_t flags;
   } pool[POOL_MAX_ENTS];
   unsigned npool;
   size_t pool_bytes, pool_max;
   /* VRAM budget hook (mali_memory.c): a pooled BO is still committed in kbase, so it stays charged until it is
    * really freed or handed out again. Called without bo_lock held. */
   void (*pool_release)(void *ctx, size_t size);
   void *pool_release_ctx;
};

/* MALI_SUBMIT_DBG bits (hardware diagnosis, default 0). */
#define DBG_PAD128  0x20u /* 128-byte submissions (ring accounting with another size) */
#define DBG_VERBOSE 0x80u /* on a failed submit print queue state and the ring around CS_EXTRACT */

static bool k_int_nocoh_default;   /* arch 11: driver-internal BOs without COHERENT_LOCAL/MEM_SYNC */
static int int_nocoh = -1;
static const char *
product_name(unsigned arch_major)
{
   switch (arch_major) {
   case 10: return "Mali-G610"; /* Poco X4 GT, arch 10.8 (G710/G510/G310 share the arch; the exact product id is printed by the probe) */
   case 11: return "Mali-G615"; /* CMF Phone 1, arch 11.8 */
   case 13: return "Mali-G925"; /* Poco X8 Pro Max, arch 13.8 */
   default: return "Mali-unknown";
   }
}

/* GET_CPU_GPU_TIMEINFO's timestamp clock is GPU-global (kbase.h). Repeated
 * instances on one thread can reuse its frequency, never a context or an fd.
 * Match the opened node, including replacements at the same device number. */
static uint64_t
kbase_probe_timestamp_hz(struct kb_ctx *ctx, const struct mali_gpu_info *gpu, const struct stat *st)
{
   static _Thread_local struct calibration {
      pid_t pid;
      dev_t dev, rdev;
      ino_t ino;
      struct timespec ctime;
      uint32_t gpu_id;
      uint16_t major, minor;
      uint64_t hz;
   } last;

   if (!st || !S_ISCHR(st->st_mode) || !st->st_dev || !st->st_ino || !st->st_rdev ||
       (!st->st_ctim.tv_sec && !st->st_ctim.tv_nsec) || !gpu->gpu_id || !gpu->uapi_major) {
      last.hz = 0;
      return kb_timestamp_hz(ctx);
   }

   pid_t pid = getpid();
   if (last.hz && last.pid == pid && last.dev == st->st_dev && last.rdev == st->st_rdev &&
       last.ino == st->st_ino && last.ctime.tv_sec == st->st_ctim.tv_sec && last.ctime.tv_nsec == st->st_ctim.tv_nsec &&
       last.gpu_id == gpu->gpu_id && last.major == gpu->uapi_major && last.minor == gpu->uapi_minor)
      return last.hz;

   /* A failed calibration returns zero and must be retried on the next probe. */
   last = (struct calibration){pid, st->st_dev, st->st_rdev, st->st_ino, st->st_ctim,
                               gpu->gpu_id, gpu->uapi_major, gpu->uapi_minor, kb_timestamp_hz(ctx)};
   return last.hz;
}

static int
kbase_probe(struct mali_gpu_info *out)
{
   struct kb_ctx *ctx = NULL;
   int r = kb_open(&ctx, NULL);

   if (r != 0)
      return r < 0 ? r : -ENODEV;

   const struct kb_gpu_props *p = kb_props(ctx);
   unsigned major, minor;
   kb_uapi_version(ctx, &major, &minor);

   memset(out, 0, sizeof(*out));
   out->gpu_id = p->gpu_id;
   out->arch_major = p->arch_major;
   out->arch_minor = p->arch_minor;
   out->core_count = __builtin_popcountll(p->shader_present);
   out->core_id_range = p->shader_present ? 64 - __builtin_clzll(p->shader_present) : 1;
   out->tls_threads = p->max_threads ? p->max_threads : 2048;
   out->uapi_major = major;
   out->uapi_minor = minor;

   long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGE_SIZE);
   out->heap_bytes = pages > 0 && psz > 0 ? (uint64_t)pages * psz / 2 : 1ull << 30;
   snprintf(out->name, sizeof(out->name), "%s MC%u", product_name(p->arch_major), out->core_count);

   struct stat st;
   bool have_stat = fstat(kb_fd(ctx), &st) == 0;
   if (have_stat)   /* the descriptor actually probed: the path may have been replaced since */
      out->node_rdev = st.st_rdev;
   out->ts_hz = kbase_probe_timestamp_hz(ctx, out, have_stat ? &st : NULL);

   kb_close(ctx); /* the probe holds no fd after returning */
   return 0;
}

static int
kbase_device_create(const struct mali_gpu_info *gpu, struct mali_kdev **out)
{
   struct mali_kdev *k = calloc(1, sizeof(*k));
   if (!k)
      return -ENOMEM;
   atomic_init(&k->lost, false);

   int r = kb_open(&k->ctx, NULL);
   if (r != 0) {
      free(k);
      return r < 0 ? r : -ENODEV;
   }

   const char *dbg = getenv("MALI_SUBMIT_DBG");
   k->dbg = dbg ? (unsigned)strtoul(dbg, NULL, 0) : 0;

   struct kb_queue_opts qo = {.ring_size = getenv("MALI_RING") ? (uint32_t)atoi(getenv("MALI_RING")) : 1u << 20};   /* one frame record must fit: 4 KiB capped a frame at ~250 draws (mdbench drawcalls:300 = DEVICE_LOST) */
   r = kb_queue_create(k->ctx, &qo, &k->queue);
   if (r != 0) {
      kb_close(k->ctx);
      free(k);
      return r < 0 ? r : -EIO;
   }
   k->queue_live = true;

   /* The v13 bisect found plain allocations fine; COHERENT_LOCAL (0x800, what PanVK sets on every BO)
    * stays an opt-in for experiments. */
   /* M11: v11 compute needs it: without it SSBO atomics are done in each core's L1 and updates from different cores are lost
    * (CMF, 2 cores: atomicAdd count ~half). So it is the default on arch 11; MALI_BO_COHERENT_LOCAL=0/1 overrides on any arch. */
   const char *cl = getenv("MALI_BO_COHERENT_LOCAL");
   k_int_nocoh_default = gpu->arch_major == 11;
   if (cl ? cl[0] == '1' : gpu->arch_major == 10 || gpu->arch_major == 11 || gpu->arch_major == 13)
      kb_bo_extra_flags |= 0x800;
   if (getenv("MALI_WSI_DEBUG") || getenv("MALI_SUBMIT_DBG"))
      fprintf(stderr, "mali_vk: kbase bo flags 0x%llx (%s): COHERENT_LOCAL applies to native and imported BOs; "
              "internal BOs %s\n", (unsigned long long)kb_bo_extra_flags,
              kb_bo_extra_flags & 0x800 ? "COHERENT_LOCAL" : "none",
              int_nocoh ? "driver-internal BOs without COHERENT_LOCAL (MALI_INT_NOCOH)" : "every BO gets it");
   const char *fi = getenv("MALI_FAULT_INJECT");
   k->fault_at = fi ? strtoul(fi, NULL, 10) : 0;
   pthread_mutex_init(&k->submit_lock, NULL);
   pthread_mutex_init(&k->wait_lock, NULL);
   pthread_mutex_init(&k->bo_lock, NULL);
   {
      const char *pe = getenv("MALI_BO_POOL_MB");
      k->pool_max = pe ? (size_t)strtoul(pe, NULL, 10) << 20 : POOL_DEFAULT_BYTES;
   }

   r = kb_bo_alloc(k->ctx, 4096, KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, &k->cqs);
   if (r != 0) {
      kb_queue_destroy(&k->queue);
      kb_close(k->ctx);
      free(k);
      return r < 0 ? r : -EIO;
   }
   k->cqs_live = true;
   *(volatile uint64_t *)k->cqs.cpu = 0;
   memset((char *)k->cqs.cpu + KB_CQS_STRIDE, 0, KB_CQS_STRIDE); /* foreign-fence gate counter + its error word */
   *out = k;
   return 0;
}

static void
kbase_device_destroy(struct mali_kdev *k)
{
   if (!k)
      return;
   kb_wait_worker_destroy(k->gate_worker);
   kb_kcpu_release_destroy(&k->gate_release);
   for (unsigned i = 0; i < k->npool; i++) {   /* no other thread uses the device any more */
      size_t sz = k->pool[i].bo->size;
      kb_bo_free(k->pool[i].bo);
      free(k->pool[i].bo);
      if (k->pool_release)   /* the pool dies with the device: give the budget back before the pdev goes away */
         k->pool_release(k->pool_release_ctx, sz);
   }
   k->npool = 0;
   if (k->cqs_live)
      kb_bo_free(&k->cqs);
   if (k->queue_live)
      kb_queue_destroy(&k->queue);
   kb_close(k->ctx);
   pthread_mutex_destroy(&k->submit_lock);
   pthread_mutex_destroy(&k->wait_lock);
   pthread_mutex_destroy(&k->bo_lock);
   free(k->bos);
   free(k);
}

static bool
track_bo(struct mali_kdev *k, struct kb_bo *bo, bool add)
{
   pthread_mutex_lock(&k->bo_lock);
   if (add) {
      if (k->nbos == k->capbos) {
         unsigned nc = k->capbos ? k->capbos * 2 : 64;
         struct kb_bo **nb = realloc(k->bos, nc * sizeof *nb);
         if (!nb) {
            pthread_mutex_unlock(&k->bo_lock);
            return false;    /* the caller must not keep a BO the sync sweep cannot see */
         }
         k->bos = nb;
         k->capbos = nc;
      }
      k->bos[k->nbos++] = bo;
   } else {
      for (unsigned i = 0; i < k->nbos; i++)
         if (k->bos[i] == bo) {
            k->bos[i] = k->bos[--k->nbos];
            break;
         }
   }
   pthread_mutex_unlock(&k->bo_lock);
   return true;
}

/* Only VkDeviceMemory: Vulkan does not promise zeroed memory, driver-internal BOs may rely on it. */
static bool
pool_eligible(uint32_t flags)
{
   return (flags & MALI_BO_HOSTLAZY) && !(flags & (MALI_BO_EXPORT | MALI_BO_EVENT | MALI_BO_EXEC | MALI_BO_HOT));
}

static struct kb_bo *
pool_take(struct mali_kdev *k, size_t size, uint32_t flags)
{
   struct kb_bo *bo = NULL;
   pthread_mutex_lock(&k->bo_lock);
   for (unsigned i = k->npool; i-- > 0;)   /* newest first: warmest pages */
      if (k->pool[i].flags == flags && k->pool[i].bo->size == size) {
         bo = k->pool[i].bo;
         memmove(&k->pool[i], &k->pool[i + 1], (k->npool - i - 1) * sizeof k->pool[0]);
         k->npool--;
         k->pool_bytes -= size;
         break;
      }
   pthread_mutex_unlock(&k->bo_lock);
   /* the BO leaves the pool: its charge moves to the VkDeviceMemory that is being allocated now */
   if (bo && k->pool_release)
      k->pool_release(k->pool_release_ctx, size);
   return bo;
}

/* can the pool ever retain a BO of this size (pool disabled with MALI_BO_POOL_MB=0, or too big)? */
static bool
pool_fits(const struct mali_kdev *k, size_t size)
{
   return size <= POOL_MAX_BO_BYTES && size <= k->pool_max;
}

/* true: the pool kept bo (the caller must not free it). Evicted BOs are freed outside the lock. */
static bool
pool_put(struct mali_kdev *k, struct kb_bo *bo, uint32_t flags)
{
   struct kb_bo *victim[POOL_MAX_ENTS];
   unsigned nv = 0;
   bool kept = false;
   if (!pool_fits(k, bo->size))
      return false;
   pthread_mutex_lock(&k->bo_lock);
   unsigned drop = 0;
   size_t bytes = k->pool_bytes;
   while (drop < k->npool && (bytes + bo->size > k->pool_max || k->npool - drop >= POOL_MAX_ENTS)) {
      bytes -= k->pool[drop].bo->size;
      victim[nv++] = k->pool[drop++].bo;
   }
   memmove(&k->pool[0], &k->pool[drop], (k->npool - drop) * sizeof k->pool[0]);
   k->npool -= drop;
   k->pool[k->npool++] = (struct pool_ent){bo, flags};
   k->pool_bytes = bytes + bo->size;
   kept = true;
   pthread_mutex_unlock(&k->bo_lock);
   for (unsigned i = 0; i < nv; i++) {
      size_t sz = victim[i]->size;
      kb_bo_free(victim[i]);
      free(victim[i]);
      if (k->pool_release)   /* evicted: really freed, so no longer committed */
         k->pool_release(k->pool_release_ctx, sz);
   }
   return kept;
}

/* Really free pooled BOs until `want` bytes are back in the budget (or the pool is empty). Called when a
 * reservation is refused: the pool is holding committed memory the caller could use. Returns the bytes freed. */
static size_t
kbase_pool_purge(struct mali_kdev *k, size_t want)
{
   size_t freed = 0;
   while (freed < want) {
      struct kb_bo *bo = NULL;
      size_t sz = 0;
      pthread_mutex_lock(&k->bo_lock);
      if (k->npool) {
         bo = k->pool[0].bo;   /* oldest first: the least likely to be reused */
         sz = bo->size;
         memmove(&k->pool[0], &k->pool[1], (k->npool - 1) * sizeof k->pool[0]);
         k->npool--;
         k->pool_bytes -= sz;
      }
      pthread_mutex_unlock(&k->bo_lock);
      if (!bo)
         break;
      kb_bo_free(bo);
      free(bo);
      if (k->pool_release)
         k->pool_release(k->pool_release_ctx, sz);
      freed += sz;
   }
   return freed;
}

static void
kbase_pool_watch(struct mali_kdev *k, void (*release)(void *, size_t), void *ctx)
{
   pthread_mutex_lock(&k->bo_lock);
   k->pool_release = release;
   k->pool_release_ctx = ctx;
   pthread_mutex_unlock(&k->bo_lock);
}

static int
kbase_bo_alloc(struct mali_kdev *k, size_t size, uint32_t flags, struct mali_bo *out)
{
   size = (size + 4095) & ~(size_t)4095;
   if (pool_eligible(flags)) {
      struct kb_bo *hit = pool_take(k, size, flags);
      if (hit) {
         hit->host_lazy = true;   /* the next user has not touched it yet; contents are stale (Vulkan allows it) */
         hit->cpu_dirty = true;   /* the last owner's writes were never MEM_SYNCed after its unmap: never skip the first sync */
         hit->cpu_mapped = false;
         hit->user_mem = (flags & MALI_BO_HOSTLAZY) && !(flags & MALI_BO_EXPORT);
         hit->hot = false;
         hit->gpu_writes = hit->synced_writes = 0;   /* a pooled BO starts with no pending write marks */
         *out = (struct mali_bo){.gpu_va = hit->gpu_va, .cpu = hit->cpu, .size = size, .flags = flags,
                                 .dmabuf_fd = hit->dmabuf_fd, .priv = hit};
         (void)track_bo(k, hit, true);
         return 0;
      }
   }
   struct kb_bo *bo = calloc(1, sizeof(*bo));
   if (!bo)
      return -ENOMEM;

   /* MALI_INT_NOCOH=1 (experiment): driver-internal BOs (arena, descriptors, CS, heaps: no HOSTLAZY/EXPORT, i.e. not VkDeviceMemory) without COHERENT_LOCAL.
    * Only VkDeviceMemory (SSBO atomics from the app) needs the cross-core coherency; internal data is written by the CPU (WC) and read by the GPU. */
   if (int_nocoh < 0) {
      const char *ie = getenv("MALI_INT_NOCOH");   /* default: on for arch 11 only (v10/v13 keep it: the v13 tiler bins nothing without it); =0/1 overrides */
      int_nocoh = ie ? ie[0] == '1' : k_int_nocoh_default;
   }
   if (int_nocoh && !(flags & (MALI_BO_EXPORT | MALI_BO_HOSTLAZY | MALI_BO_EVENT | MALI_BO_EXEC | MALI_BO_CACHED | MALI_BO_COH)))
      flags |= MALI_BO_NOCOH;
   /* Why this is safe: CPU-side these BOs are write-combined (not CPU_CACHED), so kbase_sync_now() is a no-op for them (it returns early for
    * regions without KBASE_REG_CPU_CACHED); the WC buffer drains before the doorbell, and every frame CS starts with FLUSH_CACHE2 + WAIT. */

   int r;
   if (flags & MALI_BO_EXPORT) {
      /* dma-heap buffer imported into the GPU: the heap decides cacheability (system = cached,
       * system-uncached = write-combined). */
      int fd = kb_dmaheap_alloc((flags & MALI_BO_CACHED) ? KB_HEAP_SYSTEM : KB_HEAP_SYSTEM_UNCACHED, size);
      if (fd < 0) {
         free(bo);
         return fd;
      }
      r = kb_bo_import_dmabuf(k->ctx, fd, size, KB_BO_GPU_RD | KB_BO_GPU_WR, bo);
      close(fd);
   } else if (flags & MALI_BO_EVENT) {
      r = kb_bo_alloc(k->ctx, size, KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, bo);
   } else if (flags & MALI_BO_EXEC) {
      r = kb_bo_alloc(k->ctx, size, KB_BO_GPU_RD | KB_BO_GPU_EX, bo);
   } else {
      r = kb_bo_alloc(k->ctx, size,
                      KB_BO_GPU_RD | KB_BO_GPU_WR | ((flags & MALI_BO_CACHED) ? KB_BO_CPU_CACHED : 0) | ((flags & MALI_BO_NOCOH) ? KB_BO_NOCOH : 0), bo);
   }
   if (r != 0) {
      free(bo);
      return r < 0 ? r : -ENOMEM;
   }
   if ((flags & MALI_BO_CACHED) && !(flags & MALI_BO_EXPORT)) {
      /* kbase hands CPU-cached pages back from its pool without clearing them (seen on the CMF: old
       * contents, also after dc civac). Zero them and write the zeroes back so the GPU sees them too. */
      memset(bo->cpu, 0, size);
      kb_bo_cache_flush_inv(bo, 0, size);
   }
   *out = (struct mali_bo){.gpu_va = bo->gpu_va, .cpu = bo->cpu, .size = size, .flags = flags,
                           .dmabuf_fd = bo->dmabuf_fd, .priv = bo};
   /* Exported VkDeviceMemory (swapchain images) is lazy like every other VkDeviceMemory: the GPU writes it and nothing on the CPU has touched it
    * until vkMapMemory (bo_host_touch). Before this, 4 swapchain dma-bufs were MEM_SYNCed (a real cache op on an imported dma-buf) at every submit. */
   bo->host_lazy = (flags & MALI_BO_HOSTLAZY) || ((flags & MALI_BO_EXPORT) && !(flags & MALI_BO_CACHED));
   bo->hot = (flags & MALI_BO_HOT) != 0;
   /* MALI_SYNC_DIRTY: a new CPU-side BO starts dirty (the CPU may write it as soon as it is handed out; a CACHED one
    * was zeroed and written back above), so its first submit still syncs it, exactly like before this tracking. */
   bo->cpu_dirty = true;
   bo->cpu_mapped = false;
   /* MALI_SYNC_DIRTY covers only VkDeviceMemory this driver allocated and nobody else can map: NOT an exported dma-buf
    * (foreign CPU writers we cannot see) and not a driver-internal BO (the front end does not call us for its writes). */
   bo->user_mem = (flags & MALI_BO_HOSTLAZY) && !(flags & MALI_BO_EXPORT);
   (void)track_bo(k, bo, true);
   return 0;
}

static void
kbase_bo_wrote(struct mali_kdev *k, struct mali_bo *b)
{
   if (!k)
      return;
   if (!b) {
      /* the front end could not enumerate the writes: one full sweep at the next device->CPU sync */
      __atomic_store_n(&k->sync_all_pending, true, __ATOMIC_RELAXED);
      return;
   }
   struct kb_bo *bo = b->priv;
   if (bo)
      __atomic_add_fetch(&bo->gpu_writes, 1, __ATOMIC_RELAXED);
}

/* The three host-write callbacks below run on the app's thread (vkMapMemory/vkUnmapMemory/vkFlushMappedMemoryRanges)
 * while mem_sync_bos() runs on whichever thread submits a queue, and that function reads and clears the same flags under
 * bo_lock. Without the lock the clear can overwrite a map() that happened just after the sync loop read cpu_mapped, and
 * the CPU's later writes would never be pushed. So take bo_lock here too, so a touch that overlaps a sync lands either
 * before the loop reads the flags or after it cleared them (and leaves the BO dirty for the next submit).
 * Buffer binding also passes the device: another thread can be sweeping the same imported memory. */
static int kbase_fence_wait(struct mali_kdev *k, int fence_fd, int timeout_ms);
#ifdef MALI_TEST_GATE_STATUS
void mali_test_gate_lose_device(struct mali_kdev *k) { k->lost = true; }
int mali_test_notification_fd(struct mali_kdev *k) { return kb_fd(k->ctx); }
unsigned mali_test_queue_group(struct mali_kdev *k) { return k->queue.group_handle; }
#endif

/* Notification reads share a context fd with fence waits. Never block behind
 * another reader and do not call while holding the submission or BO locks. */
static void
kbase_pump_events(struct mali_kdev *k)
{
   if (pthread_mutex_trylock(&k->wait_lock) == 0) {
      struct kb_event ev;
      while (kb_event_read(k->ctx, &ev, 0) > 0) {
         if (ev.group >= 0)
            mali_crc_fault();
         if (ev.fatal || getenv("MALI_PIPE_DBG"))
            fprintf(stderr, "mali_vk: %sevent: %s\n", ev.fatal ? "FATAL " : "", ev.text);
      }
      pthread_mutex_unlock(&k->wait_lock);
   }
}

static int
kbase_bo_host_touch(struct mali_kdev *k, struct mali_bo *b)
{
   if (!k || !b || !b->priv)
      return 0;
   struct kb_bo *bo = b->priv;
   int drain_fd = -1, r = 0;
   bool needs_invalidate = false;
   uint64_t drain_gate = 0;
   /* Admission and the reader transition serialize in submit_lock -> bo_lock
    * order. Mark the reader before releasing submit_lock, so no later gate
    * can slip in after the drain fence. Never hold either lock while waiting. */
   if (bo->imported)
      pthread_mutex_lock(&k->submit_lock);
   pthread_mutex_lock(&k->bo_lock);
   if (bo->imported && !bo->import_cpu_reader) {
      bo->import_cpu_reader = true;
   }
   if (bo->imported && !bo->import_reader_ready)
      needs_invalidate = true;
   bo->host_lazy = false;
   /* MALI_SYNC_DIRTY: the CPU may write through this mapping at any time, so the BO is dirty until it is unmapped and
    * a sync has covered it (mem_sync_bos keeps it dirty while cpu_mapped is set). */
   bo->cpu_dirty = true;
   bo->cpu_mapped = true;
   pthread_mutex_unlock(&k->bo_lock);
   if (bo->imported) {
      uint64_t gate = __atomic_load_n((uint64_t *)((char *)k->cqs.cpu + KB_CQS_STRIDE), __ATOMIC_ACQUIRE);
      drain_gate = __atomic_load_n(&k->gate_target, __ATOMIC_ACQUIRE);
      if (drain_gate > gate)
         r = kb_kcpu_fence_signal(k->ctx, &drain_fd);
      pthread_mutex_unlock(&k->submit_lock);
      if (!r && drain_fd >= 0 && k->gate_worker) {
         do {
            kbase_pump_events(k);
            if (k->lost || kb_queue_faulted(&k->queue)) {
               r = -EIO;
               break;
            }
            r = kb_wait_worker_wait_published(k->gate_worker, drain_gate, 100);
         } while (r == -ETIMEDOUT);
         while (!r && __atomic_load_n((uint64_t *)((char *)k->cqs.cpu + KB_CQS_STRIDE),
                                      __ATOMIC_ACQUIRE) < drain_gate) {
            kbase_pump_events(k);
            if (k->lost || kb_queue_faulted(&k->queue))
               r = -EIO;
            else
               usleep(1000);
         }
      }
      if (!r && drain_fd >= 0)
         r = kbase_fence_wait(k, drain_fd, -1);
      if (drain_fd >= 0)
         close(drain_fd);
      if (r) return r;
   }
   if (needs_invalidate) {
      const char *always = getenv("MALI_SYNC_IMPORTS_ALWAYS");
      if ((kb_bo_extra_flags & 0x800) && !(always && always[0] == '1')) {
         struct {
            uint64_t handle, user_addr, size;
            uint8_t type, pad[7];
         } ms = {bo->gpu_va, (uint64_t)(uintptr_t)bo->cpu, bo->size, 2, {0}};
         /* Preserve the existing first-reader invalidate, after the drain. */
         kb_ioctl_fd(kb_fd(bo->ctx), _IOW(KBASE_IOCTL_TYPE, 15, ms), &ms);
      }
      pthread_mutex_lock(&k->bo_lock);
      bo->import_reader_ready = true;
      pthread_mutex_unlock(&k->bo_lock);
   }
   return 0;
}

static int
kbase_bo_import_buffer_reader(struct mali_kdev *k, struct mali_bo *b)
{
   if (b && b->priv && ((struct kb_bo *)b->priv)->imported)
      return kbase_bo_host_touch(k, b);
   return 0;
}

/* Conservative snapshot of the import portion of SYNC_FENCE's sweep. The
 * sticky reader bit survives unmap; MALI_SYNC_IMPORTS_ALWAYS also makes
 * otherwise unread imports observable. Holding bo_lock only protects this
 * snapshot; an async submit must separately synchronize subsequent maps
 * and binds with the deferred fence and its post-wait sweep. */
static bool
kbase_has_observable_imports(struct mali_kdev *k)
{
   bool found = false;
   const char *always = getenv("MALI_SYNC_IMPORTS_ALWAYS");
   pthread_mutex_lock(&k->bo_lock);
   for (unsigned i = 0; i < k->nbos; i++) {
      const struct kb_bo *bo = k->bos[i];
      if (bo->imported && (bo->import_cpu_reader || (always && always[0] == '1'))) {
         found = true;
         break;
      }
   }
   pthread_mutex_unlock(&k->bo_lock);
   return found;
}

/* MALI_SYNC_DIRTY: vkUnmapMemory leaves dirty set until the next sync. */
static void
kbase_bo_host_unmap(struct mali_kdev *k, struct mali_bo *b)
{
   if (!k || !b || !b->priv)
      return;
   struct kb_bo *bo = b->priv;
   pthread_mutex_lock(&k->bo_lock);
   bo->cpu_mapped = false;   /* cpu_dirty stays set: only the sync under bo_lock clears it */
   pthread_mutex_unlock(&k->bo_lock);
}

/* MALI_SYNC_DIRTY: vkFlushMappedMemoryRanges / a driver CPU copy into an app BO (bo_host_touch already covers maps). */
static void
kbase_bo_host_dirty(struct mali_kdev *k, struct mali_bo *b)
{
   if (!k || !b || !b->priv)
      return;
   struct kb_bo *bo = b->priv;
   pthread_mutex_lock(&k->bo_lock);
   bo->cpu_dirty = true;
   pthread_mutex_unlock(&k->bo_lock);
}

static int
kbase_bo_import(struct mali_kdev *k, int dmabuf_fd, size_t size, uint32_t flags, struct mali_bo *out)
{
   struct kb_bo *bo = calloc(1, sizeof(*bo));
   if (!bo)
      return -ENOMEM;
   size = (size + 4095) & ~(size_t)4095;
   int r = kb_bo_import_dmabuf(k->ctx, dmabuf_fd, size, KB_BO_GPU_RD | KB_BO_GPU_WR, bo);
   if (r != 0) {
      free(bo);
      return r < 0 ? r : -EINVAL;
   }
   *out = (struct mali_bo){.gpu_va = bo->gpu_va, .cpu = bo->cpu, .size = size,
                           .flags = flags | MALI_BO_EXPORT, .dmabuf_fd = bo->dmabuf_fd, .priv = bo};
   /* Tracked like a native BO so kbase_fence_wait's device->CPU sweep reaches it: an import carries
    * COHERENT_LOCAL too (bo.c: kb_bo_extra_flags), so after a GPU write its CPU mapping needs the CSYNC before
    * the CPU reads it. Marked as foreign so mem_sync_bos does not push our CPU copy at the GPU before a submit
    * (that direction stays for BOs this driver allocated; an exported one is still ours to push). */
   bo->imported = true; /* immutable and initialised before publication under bo_lock */
   if (!track_bo(k, bo, true)) {
      /* Without a registry slot the import would never be part of the device->CPU sweep: give it back. */
      kb_bo_free(bo);
      free(bo);
      return -ENOMEM;
   }
   return 0;
}

static void
kbase_bo_free(struct mali_kdev *k, struct mali_bo *bo)
{
   if (!bo->priv)
      return;
   (void)track_bo(k, bo->priv, false);
   /* A pooled CPU-cached BO keeps its mapping and is handed out again without the zero+flush of a fresh one: write back any CPU-dirty lines now, or they could
    * be evicted later over the next owner's GPU results. A BO never touched by the CPU (host_lazy still set) has no dirty lines. */
   if (pool_eligible(bo->flags) && pool_fits(k, bo->size) && (bo->flags & MALI_BO_CACHED) && !((struct kb_bo *)bo->priv)->host_lazy)
      kb_bo_cache_flush_inv(bo->priv, 0, bo->size);
   if (pool_eligible(bo->flags) && pool_put(k, bo->priv, bo->flags)) {
      bo->pooled = true;   /* the pool keeps it: its pages are still committed, so the charge stays */
   } else {
      bo->pooled = false;
      kb_bo_free(bo->priv);
      free(bo->priv);
   }
   bo->priv = NULL;
}

static void
kbase_bo_cache(struct mali_kdev *k, const struct mali_bo *bo, size_t off, size_t len, bool invalidate)
{
   /* A dma-buf backed BO (every swapchain image) has no cache lines of ours to touch, but it does carry the
    * writer's fence: DMA_BUF_IOCTL_SYNC START|READ waits for the GPU's writes, and that is what a CPU read of
    * the presented image needs (the X11 software present copies it out). Without it the copy can read a frame
    * the GPU has not finished writing, which is a black window, not a torn one. */
   if (!(bo->flags & MALI_BO_CACHED)) {
      if (bo->priv && (bo->flags & MALI_BO_EXPORT) && bo->dmabuf_fd >= 0)
         kb_bo_dmabuf_sync(bo->priv, false /* START */, false /* READ: wait for the GPU writer */);
      return;
   }
   if (off >= bo->size)
      return;
   if (len > bo->size - off)
      len = bo->size - off;
   if (bo->flags & MALI_BO_EXPORT)
      kb_bo_dmabuf_sync(bo->priv, !invalidate /* end after CPU writes, start before CPU reads */,
                        !invalidate);
   else
      kb_bo_cache_flush_inv(bo->priv, off, len); /* dc civac works in both directions */
}

static int
kbase_bo_export(struct mali_kdev *k, const struct mali_bo *bo)
{
   if (bo->dmabuf_fd < 0)
      return -EINVAL;
   int fd = fcntl(bo->dmabuf_fd, F_DUPFD_CLOEXEC, 3);
   return fd < 0 ? -errno : fd;
}

/* Wait until `bytes` fit while one 64-byte slot stays free. The ring must never be completely full:
 * with CS_INSERT - CS_EXTRACT == size the firmware raises CS_CONFIG_FAULT (status 0x40, sideband 0)
 * as soon as it looks at the queue (CMF, arch 11; R3-PLAN.md M4). A 4096-byte ring therefore holds
 * 63 empty submissions. */
static uint64_t
gate_budget_clock_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint64_t
gate_completed(struct mali_kdev *k)
{
   return __atomic_load_n((uint64_t *)((char *)k->cqs.cpu + KB_CQS_STRIDE), __ATOMIC_ACQUIRE);
}

static int
wait_ring_space(struct mali_kdev *k, size_t bytes)
{
   struct mali_gate_budget budget = {.start_ms = gate_budget_clock_ms()};
   for (;;) {
      if (k->lost)
         return -EIO;
      kbase_pump_events(k);
      bool faulted = kb_queue_faulted(&k->queue);
      bool space = k->queue.insert - kb_queue_extract(&k->queue) + bytes + 64 <= k->queue.ring_size;
      uint64_t target = __atomic_load_n(&k->gate_target, __ATOMIC_ACQUIRE);
      uint64_t gate = gate_completed(k);
      bool expired = mali_gate_budget_expired(&budget, gate_budget_clock_ms(), 10000, gate, target);
      int decision = mali_ring_wait_decide(faulted, space, expired, gate, target);
      if (decision != -EAGAIN)
         return decision;
      usleep(50);
   }
}

static int
kbase_submit_signal(struct mali_kdev *k, int *fence_fd)
{
   pthread_mutex_lock(&k->submit_lock);
   int r = 0, fd = -1;

   if (k->lost || kb_queue_faulted(&k->queue)) {
      r = -EIO;
      goto out;
   }
   uint64_t target = k->target + 1;
   struct kb_cs_buf b = {.n = 0};
   if (k->fault_at && k->submits + 1 == k->fault_at) {
      kb_cs_emit(&b, kb_cs_invalid());
   } else {
      /* Head: make earlier GPU writes (and host writes already barriered by kb_wmb) coherent; the flush
       * is asynchronous, so WAIT on its slot before anything depends on it (INTERMITTENT.md). */
      kb_cs_emit_flush_wait(&b, 1, 1, 0, 80);
      kb_cs_emit(&b, kb_cs_move48(68, k->cqs.gpu_va));
      kb_cs_emit(&b, kb_cs_move48(70, 1));
      kb_cs_emit(&b, kb_cs_sync_add64(68, 70, KB_CS_SCOPE_SYSTEM)); /* counter += 1 */
      kb_cs_emit(&b, kb_cs_wait(1u << KB_CS_SLOT_LS)); /* sync_add is asynchronous too */
      while ((k->dbg & DBG_PAD128) && b.n < 16)
         kb_cs_emit(&b, kb_cs_nop());
   }
   if ((r = wait_ring_space(k, ((size_t)b.n * 8 + 63) & ~(size_t)63)))
      goto out;

   /* KCPU first (as t_submit): fence signals once the counter exceeds target - 1. */
   if ((r = kb_kcpu_cqs_wait_gt64(k->ctx, k->cqs.gpu_va, target - 1)) ||
       (r = kb_kcpu_fence_signal(k->ctx, &fd)))
      goto out;
   if ((r = kb_queue_submit(&k->queue, b.ins, b.n, KB_KICK_IOCTL))) {
      close(fd);
      fd = -1;
      goto out;
   }
   k->target = target;
   k->submits++;
   *fence_fd = fd;
out:
   if (r) {
      fprintf(stderr, "mali_vk: submit #%llu failed: %d (extract=%llu insert=%llu faulted=%d)\n",
              (unsigned long long)k->submits + 1, r, (unsigned long long)kb_queue_extract(&k->queue),
              (unsigned long long)k->queue.insert, (int)kb_queue_faulted(&k->queue));
      if (k->dbg & DBG_VERBOSE) {
         uint64_t ext = kb_queue_extract(&k->queue);
         const uint64_t *ring = k->queue.ring.cpu;
         fprintf(stderr, "mali_vk: dbg=0x%x active=%u kicks=%llu doorbells=%llu cqs=%llu target=%llu\n", k->dbg,
                 (unsigned)*k->queue.cs_active, (unsigned long long)k->queue.kicks,
                 (unsigned long long)k->queue.doorbells,
                 (unsigned long long)*(volatile uint64_t *)k->cqs.cpu, (unsigned long long)k->target);
         for (uint64_t o = ext >= 64 ? (ext & ~63ull) - 64 : 0; o < (ext & ~63ull) + 128 && o < k->queue.insert; o += 8)
            fprintf(stderr, "mali_vk: ring[%4llu]%s %016llx\n", (unsigned long long)o, o == ext ? "*" : " ",
                    (unsigned long long)ring[(o & (k->queue.ring_size - 1)) / 8]);
      }
      k->lost = true;
   }
   pthread_mutex_unlock(&k->submit_lock);
   return r;
}

static int
gate_release(void *data, uint64_t target)
{
   struct mali_kdev *k = data;
   if (k->lost)
      return -EIO;
   return kb_kcpu_release_set64(&k->gate_release, k->cqs.gpu_va + KB_CQS_STRIDE, target, false);
}

static void
gate_lost(void *data)
{
   struct mali_kdev *k = data;
   k->lost = true;
}

/* submit_lock serializes CS publication and worker registration. Once a CS
 * gate may be visible, any failure loses the device instead of falling back. */
static int
kbase_submit_ext_gate(struct mali_kdev *k, int fence_fd)
{
   pthread_mutex_lock(&k->submit_lock);
   int r = 0;
   if (k->lost || kb_queue_faulted(&k->queue)) {
      r = -EIO;
      goto out;
   }
   /* Recheck under the same admission lock used by the reader transition.
    * The earlier queue-layer snapshot alone can race a map or buffer bind. */
   if (kbase_has_observable_imports(k)) {
      r = -EBUSY;
      goto out;
   }
   if (!k->gate_worker) {
      r = kb_kcpu_release_create(k->ctx, &k->gate_release);
      if (r)
         goto out;
#ifdef MALI_TEST_GATE_STATUS
      extern int mali_test_gate_status(void *data, int fd, int *status);
      r = kb_wait_worker_create_with_status(&k->gate_worker, gate_release, gate_lost, k,
                                            mali_test_gate_status);
#else
      r = kb_wait_worker_create(&k->gate_worker, gate_release, gate_lost, k);
#endif
      if (r) {
         kb_kcpu_release_destroy(&k->gate_release);
         goto out;
      }
   }
   const uint64_t gate_va = k->cqs.gpu_va + KB_CQS_STRIDE;
   struct kb_cs_buf b = {.n = 0};
   kb_cs_emit(&b, kb_cs_move48(68, gate_va));
   kb_cs_emit(&b, kb_cs_move48(70, __atomic_load_n(&k->gate_target, __ATOMIC_RELAXED)));
   kb_cs_emit(&b, kb_cs_sync_wait64(68, 70, KB_CS_COND_GREATER));
   if ((r = wait_ring_space(k, ((size_t)b.n * 8 + 63) & ~(size_t)63)))
      goto out;
   uint64_t target = __atomic_add_fetch(&k->gate_target, 1, __ATOMIC_RELEASE);
   r = kb_queue_submit(&k->queue, b.ins, b.n, KB_KICK_IOCTL);
   if (!r)
      r = kb_wait_worker_submit(k->gate_worker, fence_fd, target);
   if (r) {
      k->lost = true;
      r = -EIO;
   }
out:
   pthread_mutex_unlock(&k->submit_lock);
   return r;
}

static void mem_sync_all(struct mali_kdev *k, unsigned op);
enum sync_sel { SYNC_ALL, SYNC_HOT, SYNC_COLD, SYNC_POLL, SYNC_FENCE };
static void mem_sync_bos(struct mali_kdev *k, unsigned op, enum sync_sel sel);
static pthread_once_t memprof_once = PTHREAD_ONCE_INIT;
static bool memprof_enabled;
static void memprof_init(void) { memprof_enabled = getenv("MALI_PROF") != NULL; }
static uint64_t memprof_now(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}
_Thread_local struct mali_wait_prof mali_wait_prof;
static void
crc_observe_event(const struct kb_event *ev, void *user)
{
   (void)user;
   if (getenv("MALI_PIPE_DBG"))
      fprintf(stderr, "mali_vk: fence event fatal=%d: %s\n", ev->fatal, ev->text);
   if (ev->group >= 0)
      mali_crc_fault();
}

static int
kbase_fence_wait(struct mali_kdev *k, int fence_fd, int timeout_ms)
{
   if (k->lost)
      return -EIO;
   pthread_once(&memprof_once, memprof_init);
   if (memprof_enabled)
      mali_wait_prof.fence_calls++;
   /* kb_fence_wait reads kbase notifications from the shared fd, so only one thread at a time; slice
    * the wait so that others (and the timeout) get their turn. */
   if (timeout_ms == 0) {
      /* A poll must not queue behind another thread's slice on wait_lock (up to 20 ms): the sync_file itself says signalled or not,
       * and a signalled fence has no notification left to read. Error state is still reported (POLLERR / faulted queue). */
      struct pollfd pf = {fence_fd, POLLIN, 0};
      int pr;
      while ((pr = poll(&pf, 1, 0)) < 0 && errno == EINTR) {}
      if (pr < 0)
         return -errno;
      if (pr == 0) {
         if (kb_queue_faulted(&k->queue)) {
            k->lost = true;
            return -EIO;
         }
         return -ETIMEDOUT;
      }
      if (pf.revents & POLLERR) {
         if (getenv("MALI_PIPE_DBG"))
            fprintf(stderr, "mali_vk: fence poll POLLERR\n");
         k->lost = true;
         return -EIO;
      }
      /* A timeout-0 poll is a query, not a wait: sync the native BOs the GPU wrote (as before) but leave foreign
       * imports alone. We cannot tell whether an import is a dependency of this fence, and a poll happens far
       * more often than a wait; a blocking wait (below) still covers every import. */
      mem_sync_bos(k, 2, SYNC_POLL);
      return 0;
   }
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   for (;;) {
      if (k->lost)
         return -EIO;
      struct timespec t1;
      clock_gettime(CLOCK_MONOTONIC, &t1);
      long long el = (t1.tv_sec - t0.tv_sec) * 1000ll + (t1.tv_nsec - t0.tv_nsec) / 1000000;
      long long left = timeout_ms < 0 ? 1000000 : timeout_ms - el;
      if (left < 0)
         left = 0;
      int slice = left > 20 ? 20 : (int)left;
      uint64_t lock_start = memprof_enabled ? memprof_now() : 0;
      pthread_mutex_lock(&k->wait_lock);
      uint64_t start = memprof_enabled ? memprof_now() : 0;
      int r = kb_fence_wait_observe(k->ctx, fence_fd, slice, crc_observe_event, NULL);
      if (r == -EIO) {
         mali_crc_fault();
         if (getenv("MALI_PIPE_DBG")) {
            struct kb_event ev;
            while (kb_event_read(k->ctx, &ev, 0) > 0)
               fprintf(stderr, "mali_vk: after fence EIO event fatal=%d: %s\n", ev.fatal, ev.text);
         }
      }
      if (memprof_enabled) {
         mali_wait_prof.kb_calls++;
         mali_wait_prof.kb_ns += memprof_now() - start;
         mali_wait_prof.wait_lock_ns += start - lock_start;
      }
      pthread_mutex_unlock(&k->wait_lock);
      if (r == 0) {
         if (k->lost)
            return -EIO;
         start = memprof_enabled ? memprof_now() : 0;
         mem_sync_bos(k, 2, SYNC_FENCE); /* blocking wait: sync observable imports and native BOs */
         if (memprof_enabled)
            mali_wait_prof.sync_ns += memprof_now() - start;
         return 0;
      }
      if (r == -EIO) {
         if (getenv("MALI_PIPE_DBG"))
            fprintf(stderr, "mali_vk: fence wait EIO, queue faulted=%d\n", kb_queue_faulted(&k->queue));
         k->lost = true;
         return -EIO;
      }
      if (r == -ETIMEDOUT && kb_queue_faulted(&k->queue)) {
         k->lost = true; /* another thread read the fatal notification */
         return -EIO;
      }
      if (r != -ETIMEDOUT)
         return r;
      if (timeout_ms >= 0 && left <= slice)
         return -ETIMEDOUT;
   }
}

static bool
kbase_device_lost(struct mali_kdev *k)
{
   bool l = k->lost || (k->queue_live && kb_queue_faulted(&k->queue));
   /* A terminated group executes nothing: frames packed before notification cannot run. */
   if (l)
      mali_crc_fault();
   if (l && getenv("MALI_PIPE_DBG")) {
      struct kb_event ev;
      fprintf(stderr, "mali_vk: device lost (lost=%d faulted=%d)\n", (int)k->lost, (int)(k->queue_live && kb_queue_faulted(&k->queue)));
      while (kb_event_read(k->ctx, &ev, 0) > 0) {
         if (ev.group >= 0)
            mali_crc_fault();
         fprintf(stderr, "mali_vk: event: %s\n", ev.text);
      }
   }
   return l;
}

/* ---- M9: frame command streams, counter wait, tiler heap ---- */

static void
mem_sync_all(struct mali_kdev *k, unsigned op)
{
   mem_sync_bos(k, op, SYNC_ALL);
}

static void
mem_sync_bos(struct mali_kdev *k, unsigned op, enum sync_sel sel)
{
   pthread_once(&memprof_once, memprof_init);
   uint64_t start = memprof_enabled ? memprof_now() : 0;
   uint64_t count = 0, bytes = 0, mapped = 0, dirty = 0, internal = 0, imported = 0, imported_bytes = 0, other = 0;
   /* COHERENT_LOCAL BOs (arch 13, MALI_BO_COHERENT_LOCAL=1): CPU -> device MEM_SYNC before every submit (V13-NEXT2.md). */
   if (!(kb_bo_extra_flags & 0x800)) {
      if (memprof_enabled) {
         pthread_mutex_lock(&k->bo_lock);
         goto record;
      }
      return;
   }
   /* M15: a device->CPU sync only has to cover BOs the GPU wrote since the last one. The front end marks every
    * GPU write (copy destinations, render targets, clears, storage descriptors) with bo_wrote, whose counter is
    * monotonic per BO: a BO also marked by a frame that is still in flight is synced again at the next wait
    * instead of being skipped. MALI_SYNC_ALL=1 restores the old full sweep for A/B; a mark the front end could
    * not place (bo_wrote(NULL)) sweeps everything once. The CPU->device direction (op 1) is unchanged. */
   const bool dev2cpu = op == 2;
   const char *e = getenv("MALI_SYNC_ALL"), *t = getenv("MALI_SYNC_TRACK");   /* read per call: the tests flip them */
   const char *always = sel == SYNC_FENCE ? getenv("MALI_SYNC_IMPORTS_ALWAYS") : NULL;
   const char *dd = op == 1 ? getenv("MALI_SYNC_DIRTY") : NULL;
   pthread_mutex_lock(&k->bo_lock);
   bool sweep_all = dev2cpu && (k->sync_all_pending || (e && e[0] == '1') || (t && t[0] == '0'));
   k->sync_all_pending = false;
   static unsigned prof_calls;
   if (memprof_enabled && ++prof_calls == 600) {
      unsigned n = 0;
      for (unsigned i = 0; i < k->nbos; i++) if (!k->bos[i]->host_lazy && !(k->bos[i]->flags & KB_BO_NOCOH)) { n++; fprintf(stderr, "PROF/memsync bo size %zu flags %x hot %d dmabuf %d\n", k->bos[i]->size, k->bos[i]->flags, k->bos[i]->hot, k->bos[i]->dmabuf_fd >= 0); }
      fprintf(stderr, "PROF/memsync nbos=%u non-lazy=%u\n", k->nbos, n);
   }
   for (unsigned i = 0; i < k->nbos; i++) {
      struct kb_bo *b = k->bos[i];
      if (b->host_lazy || (b->flags & KB_BO_NOCOH) || (sel == SYNC_HOT && !b->hot) || (sel == SYNC_COLD && b->hot))
         continue;
      /* dma-buf imports are in k->bos[] for the device->CPU sweep only: we must not push our CPU copy of somebody
       * else's buffer at the GPU before a submit (that direction stays native-BO only). */
      if (!dev2cpu && b->imported)
         continue;
      if (sel == SYNC_POLL && b->imported)
         continue;   /* see the poll path in kbase_fence_wait */
      if (sel == SYNC_FENCE && b->imported && !b->import_cpu_reader && !(always && always[0] == '1'))
         continue;
      /* MALI_SYNC_DIRTY (CPU -> device direction only): a BO the CPU has not written since the last sync has nothing
       * to push. Concretely: a VkDeviceMemory BO that was never mapped (host_lazy, skipped above) or whose last mapping
       * was unmapped and already synced is skipped; a BO that is mapped RIGHT NOW is always synced, because the CPU can
       * write it between this check and the next submit without telling us. Driver-internal BOs (arena, heap, geo, sync,
       * TLS, CS) are not covered by the rule at all - they keep the per-submit sync - since only the front end knows who
       * writes them. MALI_SYNC_DIRTY=0 restores the old "sync every mapped BO at every submit". */
      if (!dev2cpu && b->user_mem) {
         if (!dd || dd[0] != '0')
            if (!b->cpu_dirty && !b->cpu_mapped)
               continue;
      }
      uint64_t wrote = 0;
      /* Imports are not marked per submission (the front end marks BOs it renders into), so a write-counter
       * check would either skip them or claim them synced before their submission completes: sync a foreign
       * import on every device->CPU wait until write generations exist for it. */
      if (dev2cpu && !b->imported) {
         wrote = __atomic_load_n(&b->gpu_writes, __ATOMIC_RELAXED);
         if (!sweep_all && wrote == b->synced_writes)
            continue;
      }
      struct {
         uint64_t handle, user_addr, size;
         uint8_t type, pad[7];
      } ms = {b->gpu_va, (uint64_t)(uintptr_t)b->cpu, b->size, (uint8_t)op, {0}};
      if (memprof_enabled) {
         count++; bytes += b->size;
         if (b->imported) { imported++; imported_bytes += b->size; }
         else if (!b->user_mem) internal++;
         else if (b->cpu_mapped) mapped++;
         else if (b->cpu_dirty) dirty++;
         else other++;
      }
      int sr = kb_ioctl_fd(kb_fd(k->ctx), _IOW(KBASE_IOCTL_TYPE, 15, ms), &ms);
      if (dev2cpu && !b->imported && sr >= 0)
         b->synced_writes = wrote;   /* what this ioctl covered; a concurrent submit's mark stays pending */
      else if (!dev2cpu && sr >= 0 && !b->cpu_mapped)
         b->cpu_dirty = false;   /* the CPU cannot write it now: this ioctl covered everything it wrote */
   }
record:
   if (memprof_enabled) {
      unsigned c = op == 2 ? (sel == SYNC_FENCE ? 2 : sel == SYNC_POLL ? 3 : 4) : sel == SYNC_HOT ? 1 : 0;
      k->memprof[c].calls++;
      k->memprof[c].ns += memprof_now() - start;
      k->memprof[c].ioctls += count; k->memprof[c].bytes += bytes;
      k->memprof[c].mapped += mapped; k->memprof[c].dirty += dirty;
      k->memprof[c].internal += internal; k->memprof[c].imported += imported;
      k->memprof[c].imported_bytes += imported_bytes; k->memprof[c].other += other;
      double n = (double)k->memprof[c].calls;
      if (k->memprof[c].calls % 200 == 0)
         fprintf(stderr, "PROF/memsync_cost class=%s calls=%.0f ms=%.3f ioctls=%.2f bytes=%.0f native=%.2f native_bytes=%.0f mapped=%.2f dirty=%.2f internal=%.2f imported=%.2f imported_bytes=%.0f other=%.2f\n",
                 c == 0 ? "op1-cold" : c == 1 ? "op1-hot" : c == 2 ? "op2-fence" : c == 3 ? "op2-poll" : "op2-other", n,
                 k->memprof[c].ns / n / 1e6, k->memprof[c].ioctls / n, k->memprof[c].bytes / n,
                 (k->memprof[c].ioctls - k->memprof[c].imported) / n,
                 (k->memprof[c].bytes - k->memprof[c].imported_bytes) / n,
                 k->memprof[c].mapped / n, k->memprof[c].dirty / n, k->memprof[c].internal / n,
                 k->memprof[c].imported / n, k->memprof[c].imported_bytes / n, k->memprof[c].other / n);
   }
   pthread_mutex_unlock(&k->bo_lock);
}

static void
kbase_host_sync(struct mali_kdev *k)
{
   /* Hot BOs (arena, overflow) are written only by the frame build, which always ends in kbase_submit_cs; that syncs them
    * after the build. Syncing them here too was a second ioctl per hot BO per queue submit that covered no CPU write. */
   mem_sync_bos(k, 1, SYNC_COLD);
}

static int
kbase_submit_cs(struct mali_kdev *k, const uint64_t *cs, unsigned n)
{
   pthread_mutex_lock(&k->submit_lock);
   int r = 0;

   if (k->lost || kb_queue_faulted(&k->queue)) {
      r = -EIO;
      goto out;
   }
   mem_sync_bos(k, 1, SYNC_HOT);   /* the other BOs were synced by host_sync at the start of the queue submit */
   /* One kick per piece: the old fixed 2 KiB piece kicked every 256 instructions (a 3k-draw frame is 3064
    * instructions = 12 kicks), and a piece larger than the ring made wait_ring_space spin until it timed out.
    * A quarter of the ring keeps three quarters free for the GPU, so any frame size makes progress. */
   const unsigned piece = kb_queue_piece_instrs(k->queue.ring_size);
   for (unsigned i = 0; i < n && !r; i += piece) {
      unsigned m = n - i < piece ? n - i : piece;
      if ((r = wait_ring_space(k, ((size_t)m * 8 + 63) & ~(size_t)63)))
         break;
      r = kb_queue_submit(&k->queue, cs + i, m, KB_KICK_IOCTL);
   }
   if (r) {
      fprintf(stderr, "mali_vk: CS submit failed: %d (extract=%llu insert=%llu)\n", r,
              (unsigned long long)kb_queue_extract(&k->queue), (unsigned long long)k->queue.insert);
      k->lost = true;
   }
out:
   pthread_mutex_unlock(&k->submit_lock);
   return r;
}

static int
kbase_wait_counter(struct mali_kdev *k, const volatile uint64_t *c, uint64_t target, int timeout_ms)
{
   struct mali_gate_budget budget = {.start_ms = gate_budget_clock_ms()};
   for (unsigned spin = 0;; spin++) {
      if (*c >= target) {
         mem_sync_all(k, 2);
         return 0;
      }
      if (pthread_mutex_trylock(&k->wait_lock) == 0) {
         struct kb_event ev;
         while (kb_event_read(k->ctx, &ev, 0) > 0) {
            if (ev.group >= 0)
               mali_crc_fault();
            if (ev.fatal)
               fprintf(stderr, "mali_vk: %s\n", ev.text);
         }
         pthread_mutex_unlock(&k->wait_lock);
      }
      if (k->lost || kb_queue_faulted(&k->queue)) {
         k->lost = true;
         return -EIO;
      }
      if (spin > 100)
         usleep(50);
      uint64_t gate_target = __atomic_load_n(&k->gate_target, __ATOMIC_ACQUIRE);
      uint64_t gate = gate_completed(k);
      bool expired = timeout_ms == 0 ||
         (timeout_ms > 0 && mali_gate_budget_expired(&budget, gate_budget_clock_ms(),
                                                    (unsigned)timeout_ms, gate, gate_target));
      if (expired)
         return *c >= target ? 0 : -ETIMEDOUT;
   }
}

static int
kbase_heap_create(struct mali_kdev *k, uint32_t chunk, uint32_t initial, uint32_t max, struct mali_heap *out)
{
   struct kb_tiler_heap *h = calloc(1, sizeof *h);
   if (!h)
      return -ENOMEM;
   int r = kb_tiler_heap_create(k->ctx, chunk, initial, max, h);
   if (r) {
      free(h);
      return r < 0 ? r : -EIO;
   }
   *out = (struct mali_heap){.ctx_va = h->ctx_va, .first_chunk_va = h->first_chunk_va, .chunk_size = h->chunk_size, .priv = h};
   return 0;
}

static void
kbase_heap_destroy(struct mali_kdev *k, struct mali_heap *heap)
{
   if (!heap->priv)
      return;
   kb_tiler_heap_destroy(heap->priv);
   free(heap->priv);
   heap->priv = NULL;
}

static int
kbase_gpu_timestamp(struct mali_kdev *k, uint64_t *ticks)
{
   return kb_gpu_timestamp(k->ctx, ticks);
}

const struct mali_backend_ops mali_backend_kbase = {
   .name = "kbase",
   .probe = kbase_probe,
   .device_create = kbase_device_create,
   .device_destroy = kbase_device_destroy,
   .bo_alloc = kbase_bo_alloc,
   .bo_import = kbase_bo_import,
   .bo_free = kbase_bo_free,
   .bo_pool_watch = kbase_pool_watch,
   .bo_pool_purge = kbase_pool_purge,
   .bo_cache = kbase_bo_cache,
   .bo_export = kbase_bo_export,
   .submit_signal = kbase_submit_signal,
   .submit_ext_gate = kbase_submit_ext_gate,
   .fence_wait = kbase_fence_wait,
   .device_lost = kbase_device_lost,
   .gpu_timestamp = kbase_gpu_timestamp,
   .host_sync = kbase_host_sync,
   .bo_host_touch = kbase_bo_host_touch,
   .bo_import_buffer_reader = kbase_bo_import_buffer_reader,
   .has_observable_imports = kbase_has_observable_imports,
   .bo_host_unmap = kbase_bo_host_unmap,
   .bo_host_dirty = kbase_bo_host_dirty,
   .bo_wrote = kbase_bo_wrote,
   .submit_cs = kbase_submit_cs,
   .wait_counter = kbase_wait_counter,
   .heap_create = kbase_heap_create,
   .heap_destroy = kbase_heap_destroy,
};
