/* SPDX-License-Identifier: MIT */
/* Queue submit (M4): the command stream only carries a flush and the fence signal; real command
 * buffers arrive with M8. vk_queue runs in DEFERRED mode (emulated timeline semaphores), so this is
 * called from the runtime's submit thread, one submission at a time. */
#include "mali_queue.h"
#include "mali_fprof.h"
#include "mali_pixel_hist.h"
#include "mali_cs_emit.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>
static double prof_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static double prof_acc[6]; static unsigned prof_n;
static pthread_once_t queue_prof_once = PTHREAD_ONCE_INIT;
static bool queue_prof;
static pid_t queue_prof_owner;
static void
queue_prof_init(void)
{
   queue_prof = getenv("MALI_PROF") != NULL;
   if (queue_prof)
      queue_prof_owner = getpid();
}

/* Process-wide, rather than thread-local: different submit threads belong to
 * one process and must contribute to the same pixel budget. */
static pthread_mutex_t queue_stats_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
   uint64_t submits, passes, area, fb, loads, clears, dontcare, msaa;
   unsigned big_w, big_h, fb_w, fb_h;
   double start_ms;
   struct mali_pixel_hist hist;
   uint64_t preload_modes[MALI_PF_NMODES], preload_px_intersect, preload_px_always;
} pixels;

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kbase_cs.h"
#include "kbase_draw.h"
#include "mali_backend.h"
#include "mali_cmd.h"
#include "mali_event.h"
#include "mali_meta.h"
#include "mali_soft.h"
#include "vk_command_buffer.h"

/* An opaque tag for this profiling stream, not a process or OS thread ID.
 * Seed it only at the first opt-in emission, without waiting for entropy. A
 * zero nonce means attribution is unavailable; the timing fields still print. */
static pthread_once_t wait_prof_source_once = PTHREAD_ONCE_INIT;
static uint64_t wait_prof_source_nonce;
static atomic_uint_fast64_t wait_prof_next_thread;

static void
wait_prof_source_init(void)
{
   uint64_t nonce;
   if (getrandom(&nonce, sizeof(nonce), GRND_NONBLOCK) == (ssize_t)sizeof(nonce))
      wait_prof_source_nonce = nonce;
}

static void
wait_prof_print(const struct mali_wait_prof *sum, unsigned calls)
{
   static _Thread_local uint64_t ordinal;
   /* A fork without exec can inherit both the source and TLS totals, even
    * before a first sample. Never attribute those totals to either process. */
   const bool owns_totals = getpid() == queue_prof_owner;
   if (owns_totals && !ordinal) {
      pthread_once(&wait_prof_source_once, wait_prof_source_init);
      ordinal = atomic_fetch_add_explicit(&wait_prof_next_thread, 1, memory_order_relaxed) + 1;
   }
   struct timespec t;
   uint64_t mono_ns = clock_gettime(CLOCK_MONOTONIC, &t) == 0 ?
                      (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec : 0;
   fprintf(stderr, "PROF/submit_wait calls=%u kbase_fence_wait=%.2f kb_fence_wait=%.2f kb_ms=%.3f memsync_ms=%.3f wait_lock_ms=%.3f src=%016" PRIx64 ":%" PRIu64 " mono_ns=%" PRIu64 "\n",
           calls, (double)sum->fence_calls / calls, (double)sum->kb_calls / calls,
           (double)sum->kb_ns / calls / 1e6, (double)sum->sync_ns / calls / 1e6,
           (double)sum->wait_lock_ns / calls / 1e6,
           owns_totals ? wait_prof_source_nonce : 0, owns_totals ? ordinal : 0, mono_ns);
}
/* ---- M9: frame resources ---- */
#define MALI_MAX_INFLIGHT 3u
#define MALI_MAX_OVF 64u
struct mali_hwctx {
   struct mali_device *dev;
   struct mali_bo arena, geo, sync, tls;
   bool tls_live;
   bool arena_live, geo_live, sync_live, heap_live;
   struct kb_arena ar;            /* only bo.{cpu,gpu_va,size} are used: a view of `arena` */
   struct mali_heap heap;
   uint64_t expected;             /* retire counter value after the last submitted frame */
   unsigned wait_ms;              /* MALI_FRAME_TIMEOUT_MS, default 10000 */
   struct mali_bo meta_sh[16];    /* M12: uploaded meta shader binaries, freed at device teardown */
   unsigned n_meta_sh;
   /* async submit: frames in flight (retire counter value + arena range), oldest first */
   struct { uint64_t expected; size_t start; } fl[MALI_MAX_INFLIGHT];
   unsigned nfl;
   size_t cur_start;
   struct mali_bo *old_tls;       /* replaced TLS BOs: freed at teardown, never earlier (in-flight frames AND frames built but not yet submitted, e.g. two direct-draw frames of one command buffer, still hold their VA) */
   unsigned n_old_tls, cap_old_tls;
   /* overflow descriptor memory: a frame that does not fit the rolling arena (even with every frame retired) takes extra BOs, freed once the
    * submission that used them has retired (tag = retire counter value, 0 = not yet submitted) */
   struct { struct mali_bo bo; uint64_t tag; } ovf[MALI_MAX_OVF];
   unsigned n_ovf;
   struct mali_bo ovf_pool[MALI_MAX_OVF];   /* retired overflow BOs kept for the next big frame (mapping and kbase alloc are slow) */
   unsigned n_pool;
   size_t pool_bytes;
   size_t ovf_off, ovf_last;
   uint32_t meta_sz[16];          /* byte size of each meta_sh[] upload (dedupe on re-bind) */
   int light_pending;             /* see mali_env.light_pending */
   struct mali_hw hw;             /* what mali_cmd/mali_meta singletons are bound to while this device is the current one */
   struct mali_meta_dev md;
   struct mali_fprof fp;          /* M15: MALI_FRAME_PROF; off (all no-ops) unless the env var asks for it */
   struct mali_hwctx *below;      /* previously current device (stack of live devices) */
};

/* mali_cmd.c / mali_meta.c keep process-global bindings to ONE device. dEQP (and apps) create short-lived extra devices
 * while the main one stays alive: destroying the extra one must re-bind the singletons to the one below it, not unbind them
 * (that made vkCreateEvent/meta allocations of the surviving device fail with VK_ERROR_OUT_OF_DEVICE_MEMORY). */
static pthread_mutex_t g_bind_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mali_hwctx *g_cur;

static void
bind_hw(struct mali_hwctx *h)
{
   if (h) {
      mali_cmd_set_hw(&h->hw);
      mali_cmd_set_res(&mali_cmd_res);
      mali_meta_set_dev(&h->md);
      /* Not on the fake backend: the goldens dump its whole BO table, and the compile BOs a background prewarm allocates would land in it
         at a thread-timing-dependent index. The fake device has no first-use hitch to hide. */
      if (mali_device_pdev(h->dev)->backend != &mali_backend_fake)
         mali_meta_prewarm();
   } else {
      mali_cmd_set_hw(NULL);
      mali_cmd_set_res(NULL);
      mali_meta_set_dev(NULL);
   }
}

/* M15: per-BO write tracking for the fence-wait CSYNC (mali_backend.h bo_wrote, vk/MEMORY.md). */
static void
hw_bo_wrote(void *user, struct mali_bo *bo)
{
   struct mali_hwctx *h = user;
   const struct mali_backend_ops *be = mali_device_pdev(h->dev)->backend;
   if (be->bo_wrote)
      be->bo_wrote(h->dev->kdev, bo);
}

/* ---- M12/M13 device seam of mali_meta.c: long-lived zeroed memory (one uncached BO each, 64 B header keeps the struct mali_bo) and
 * executable shader memory ---- */
#define META_HDR 64u
struct meta_hdr {
   struct mali_bo bo;
};
_Static_assert(sizeof(struct meta_hdr) <= META_HDR, "meta header");

/* Device-scoped: the BO is allocated and freed through the device the caller names, never through the process-global binding
 * (g_cur) and never through a pointer stored in the BO (which could dangle once another device is destroyed). */
void *
mali_hw_meta_alloc(struct mali_device *dev, size_t size, size_t align, uint64_t *va)
{
   struct meta_hdr hdr;
   if (!dev || mali_device_pdev(dev)->backend->bo_alloc(dev->kdev, size + META_HDR, MALI_BO_COH, &hdr.bo) != 0)
      return NULL;
   struct mali_bo bo = hdr.bo;
   memcpy(bo.cpu, &hdr, sizeof hdr);
   *va = bo.gpu_va + META_HDR;
   return (char *)bo.cpu + META_HDR;
}

void
mali_hw_meta_free(struct mali_device *dev, void *cpu)
{
   struct meta_hdr hdr;
   if (!cpu)
      return;
   memcpy(&hdr, (char *)cpu - META_HDR, sizeof hdr);
   mali_device_pdev(dev)->backend->bo_free(dev->kdev, &hdr.bo);
}

static void *
meta_alloc(void *u, size_t size, size_t align, uint64_t *va)
{
   struct mali_hwctx *h = u;
   return mali_hw_meta_alloc(h->dev, size, align, va);
}

static void
meta_free(void *u, void *cpu, uint64_t va, size_t size)
{
   struct mali_hwctx *h = u;
   mali_hw_meta_free(h->dev, cpu);
}

static int
meta_upload_shader(void *u, const uint8_t *bin, uint32_t size, uint64_t *va)
{
   struct mali_hwctx *h = u;
   if (h->n_meta_sh >= 16)
      return -ENOMEM;
   for (unsigned i = 0; i < h->n_meta_sh; i++)   /* re-bind after another device was destroyed: reuse the identical upload */
      if (h->meta_sz[i] == size && !memcmp(h->meta_sh[i].cpu, bin, size)) {
         *va = h->meta_sh[i].gpu_va;
         return 0;
      }
   struct mali_bo *bo = &h->meta_sh[h->n_meta_sh];
   h->meta_sz[h->n_meta_sh] = size;
   if (mali_device_pdev(h->dev)->backend->bo_alloc(h->dev->kdev, size, MALI_BO_EXEC, bo))
      return -ENOMEM;
   h->n_meta_sh++;
   memcpy(bo->cpu, bin, size);
   *va = bo->gpu_va;
   return 0;
}

static uint64_t g_alloc_bytes;   /* test statistic: bytes asked of hw_alloc (MALI_ALLOC_STATS=<file> writes the running total at each submit) */
static uint64_t g_zero_bytes;    /* test statistic: bytes of those that hw_alloc memset to zero (the second number in that file) */

#define ARENA_BYTES (32u << 20)   /* per-frame descriptor arena: ~4.5 KB per draw (two 2 KiB driver sets); 1 MiB capped a frame at ~230 draws */
#define HEAP_CHUNK (2u << 20)

static int hw_wait(struct mali_hwctx *h, uint64_t target);
static void hw_retire(struct mali_hwctx *h, unsigned max_left);

static void *
hw_alloc_ovf(struct mali_hwctx *h, size_t n, size_t al, uint64_t *va, bool zero)
{
   const struct mali_backend_ops *be = mali_device_pdev(h->dev)->backend;
   struct mali_bo *cur = h->n_ovf && !h->ovf[h->n_ovf - 1].tag ? &h->ovf[h->n_ovf - 1].bo : NULL;
   size_t o = cur ? (h->ovf_off + al - 1) & ~(al - 1) : 0;
   if (!cur || o + n > cur->size) {
      if (h->n_ovf == MALI_MAX_OVF) {   /* all slots taken by submitted ones: wait for them, then reuse */
         hw_retire(h, 0);
         if (h->n_ovf == MALI_MAX_OVF)
            return NULL;
      }
      size_t sz = h->ovf_last ? h->ovf_last * 2 : (16u << 20);
      if (sz < n + al)
         sz = (n + al + (1u << 20) - 1) & ~((size_t)(1u << 20) - 1);
      if (sz > (512u << 20))
         sz = n + al > (512u << 20) ? n + al : (512u << 20);
      unsigned best = h->n_pool;
      for (unsigned i = 0; i < h->n_pool; i++)
         if (h->ovf_pool[i].size >= sz && h->ovf_pool[i].size <= 2 * sz && (best == h->n_pool || h->ovf_pool[i].size < h->ovf_pool[best].size))
            best = i;
      if (best < h->n_pool) {
         h->ovf[h->n_ovf].bo = h->ovf_pool[best];
         h->pool_bytes -= h->ovf_pool[best].size;
         h->ovf_pool[best] = h->ovf_pool[--h->n_pool];
         sz = h->ovf[h->n_ovf].bo.size;
      } else if (be->bo_alloc(h->dev->kdev, sz, MALI_BO_HOT, &h->ovf[h->n_ovf].bo))
         return NULL;
      h->ovf[h->n_ovf].tag = 0;
      cur = &h->ovf[h->n_ovf++].bo;
      h->ovf_last = sz;
      o = 0;
   }
   h->ovf_off = o + n;
   if (zero) {
      memset((char *)cur->cpu + o, 0, n);
      g_zero_bytes += n;
   }
   if (va)
      *va = cur->gpu_va + o;
   return (char *)cur->cpu + o;
}



static void *
hw_alloc_x(void *u, size_t n, size_t al, uint64_t *va, bool zero)
{
   struct mali_hwctx *h = u;
   g_alloc_bytes += n;
   if (h->n_ovf && !h->ovf[h->n_ovf - 1].tag)   /* this submission already spilled: stay in order */
      return hw_alloc_ovf(h, n, al, va, zero);
   void *p = kb_arena_alloc_nz(&h->ar, n, al, va);
   if (!p && h->nfl) {
      /* arena full of in-flight frames: retire them all; the limit is then this submission's own start */
      hw_retire(h, 0);
      h->ar.start = h->cur_start;
      if (h->ar.off >= h->cur_start) {   /* failed at the end of the BO: wrap to 0, bounded by this submission's own start */
         h->ar.off = 0;
         h->ar.lapped = 1;
      }
      p = kb_arena_alloc_nz(&h->ar, n, al, va);
   }
   if (!p)
      return hw_alloc_ovf(h, n, al, va, zero);
   if (zero) {
      memset(p, 0, n);
      g_zero_bytes += n;
   }
   return p;
}

static void *
hw_alloc(void *u, size_t n, size_t al, uint64_t *va)
{
   return hw_alloc_x(u, n, al, va, true);
}

static void *
hw_alloc_nz(void *u, size_t n, size_t al, uint64_t *va)
{
   return hw_alloc_x(u, n, al, va, false);
}

static int
hw_wait(struct mali_hwctx *h, uint64_t target)
{
   const struct mali_backend_ops *be = mali_device_pdev(h->dev)->backend;
   int r = be->wait_counter(h->dev->kdev, (volatile uint64_t *)h->sync.cpu, target, h->wait_ms);
   if (r == 0 && h->fp.on)
      mali_fprof_retired(&h->fp, h->dev, target);   /* M15: prompt retire observation (the CPU is blocked here anyway) */
   return r;
}

static void
hw_ovf_reap(struct mali_hwctx *h, uint64_t counter)
{
   const struct mali_backend_ops *be = mali_device_pdev(h->dev)->backend;
   unsigned w = 0;
   for (unsigned i = 0; i < h->n_ovf; i++) {
      if (h->ovf[i].tag && h->ovf[i].tag <= counter) {
         if (h->n_pool < MALI_MAX_OVF && h->pool_bytes + h->ovf[i].bo.size <= (256u << 20)) {
            h->ovf_pool[h->n_pool++] = h->ovf[i].bo;
            h->pool_bytes += h->ovf[i].bo.size;
         } else
            be->bo_free(h->dev->kdev, &h->ovf[i].bo);
      } else
         h->ovf[w++] = h->ovf[i];
   }
   h->n_ovf = w;
}

/* Drop retired frames from the in-flight list; block on the oldest while the list is full. */
static void
hw_retire(struct mali_hwctx *h, unsigned max_left)
{
   for (;;) {
      uint64_t c = *(volatile uint64_t *)h->sync.cpu;
      hw_ovf_reap(h, c);
      unsigned k = 0;
      while (k < h->nfl && h->fl[k].expected <= c)
         k++;
      if (k && h->fp.on)
         mali_fprof_retired(&h->fp, h->dev, c);   /* M15: the retire this pass can see (one GPU-clock sample) */
      if (k) {
         memmove(h->fl, h->fl + k, (h->nfl - k) * sizeof h->fl[0]);
         h->nfl -= k;
      }
      if (h->nfl <= max_left)
         return;
      if (hw_wait(h, h->fl[0].expected))
         return;
   }
}

static void
hw_drain(void *u)
{
   struct mali_hwctx *h = u;
   if (h->nfl)
      hw_wait(h, h->fl[h->nfl - 1].expected);
   hw_retire(h, 0);
}

static void
hw_job_begin(void *u)
{
   struct mali_hwctx *h = u;
   hw_retire(h, MALI_MAX_INFLIGHT - 1);
   kb_arena_begin(&h->ar);
   h->cur_start = h->ar.start;
   if (h->nfl && !getenv("MALI_SYNC_SUBMIT")) {
      /* the new frame must stay clear of the oldest in-flight frame's arena range */
      size_t so = h->fl[0].start;
      if (so > h->ar.start)
         h->ar.lapped = 1;   /* already wrapped: limit is the oldest frame */
      h->ar.start = so;
   }
}

static void *
hw_tls(void *u, size_t size, uint64_t *va)
{
   struct mali_hwctx *h = u;
   const struct mali_backend_ops *be = mali_device_pdev(h->dev)->backend;
   if (!h->tls_live || h->tls.size < size) {
      struct mali_bo nb;
      /* A replaced buffer is kept until teardown: a frame built earlier (not submitted yet, so hw_retire cannot wait for it) records its VA.
       * Growing to at least twice the current size bounds the list to log2(max size) entries. */
      if (h->tls_live && size < (size_t)h->tls.size * 2)
         size = (size_t)h->tls.size * 2;
      if (h->tls_live && h->n_old_tls == h->cap_old_tls) {
         unsigned nc = h->cap_old_tls ? h->cap_old_tls * 2 : 8;
         struct mali_bo *no = realloc(h->old_tls, nc * sizeof *no);
         if (!no)
            return NULL;
         h->old_tls = no;
         h->cap_old_tls = nc;
      }
      if (be->bo_alloc(h->dev->kdev, size, 0, &nb))
         return NULL;
      if (h->tls_live)
         h->old_tls[h->n_old_tls++] = h->tls;
      h->tls = nb;
      h->tls_live = true;
   }
   *va = h->tls.gpu_va;
   return h->tls.cpu;
}

/* MALI_SOFT=1: the desktop software rasteriser (mali_soft.c) renders each frame from its record instead of encoding a
 * command stream. A frame it cannot do fails the submit (-ENOTSUP in mali_frame_build), never silently draws nothing. */
const struct mali_hw *
mali_soft_device_hw(VkDevice dev_handle)
{
   VK_FROM_HANDLE(mali_device, dev, dev_handle);
   struct mali_hwctx *h = dev ? dev->hw : NULL;
   return h ? &h->hw : NULL;
}

static bool
hw_soft(void *u, const struct mali_frame *f)
{
   struct mali_hwctx *h = u;
   return mali_soft_frame(&h->hw, f);
}

static void *
hw_va_cpu(void *u, uint64_t va, size_t size)
{
   struct mali_hwctx *h = u;
   const struct mali_backend_ops *be = mali_device_pdev(h->dev)->backend;
   return be->va_cpu ? be->va_cpu(h->dev->kdev, va, size) : NULL;
}

static int
hw_submit_multi(void *u, const uint64_t *cs, unsigned n, unsigned nframes)
{
   struct mali_hwctx *h = u;
   const struct mali_backend_ops *be = mali_device_pdev(h->dev)->backend;
   if (getenv("MALI_CSDUMP") && n == 27) { for (unsigned i = 0; i < n; i++) fprintf(stderr, "CS %02u %016llx\n", i, (unsigned long long)cs[i]); }
   {
      const char *sf = getenv("MALI_ALLOC_STATS");
      FILE *fp = sf ? fopen(sf, "w") : NULL;
      if (fp) {
         fprintf(fp, "%llu %llu\n", (unsigned long long)g_alloc_bytes, (unsigned long long)g_zero_bytes);
         fclose(fp);
      }
   }
   /* M15 (MALI_FRAME_PROF): `pending` is what the GPU had *not* retired at the kick, read at the kick (lag-free).
    * submit_us below covers only the backend kick; the command stream was built before this call. */
   if (h->fp.on) {
      uint64_t done = *(volatile uint64_t *)h->sync.cpu;
      mali_fprof_kick(&h->fp, h->dev, h->expected + nframes, h->expected > done ? (unsigned)(h->expected - done) : 0);
   }
   /* Frame profiling can run without MALI_PROF. Never sample a clock on
    * behalf of either profiler when both are disabled. */
   const bool profile_kick = getenv("MALI_PROF") != NULL;
   double q0 = (profile_kick || h->fp.on) ? prof_now() : 0;
   int r = be->submit_cs(h->dev->kdev, cs, n);
   double kick_ms = (profile_kick || (h->fp.on && !r)) ? prof_now() - q0 : 0;
   if (h->fp.on && r == 0)
      mali_fprof_kicked(&h->fp, kick_ms);
   if (profile_kick) {
      static double acc; static unsigned cnt;
      pthread_mutex_lock(&queue_stats_lock);
      acc += kick_ms;
      if (++cnt % 200 == 0) fprintf(stderr, "PROF/hw_submit submit_cs avg %.3f ms (n=%u instr)\n", acc / cnt, n);
      pthread_mutex_unlock(&queue_stats_lock);
   }
   if (getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk: submit_cs n=%u arena off=%zx start=%zx rc=%d\n", n, h->ar.off, h->ar.start, r);
   if (r)
      return r;
   /* The arena is rolling and must not hand out the VAs of an in-flight frame (INTERMITTENT.md): every frame retires
    * (CS SYNC_ADD64 on the event word) before the next one is built. */
   h->expected += nframes;
   for (unsigned i = 0; i < h->n_ovf; i++)
      if (!h->ovf[i].tag)
         h->ovf[i].tag = h->expected;
   h->ovf_last = 0;   /* the next frame's overflow sequence starts small again (and finds its BOs in the pool) */
   if (!getenv("MALI_SYNC_SUBMIT")) {
      /* The list is bounded (MALI_MAX_INFLIGHT) and hw_job_begin only guarantees nfl <= MAX-1 when it runs, which is not
       * enough: ONE command buffer can submit several times (an indirect or CPU-polygon frame flushes the frames
       * accumulated before it, mali_cmd_submit), and a drain whose wait fails leaves the entries in place, so the next
       * append wrote h->fl[h->nfl] one past the array -- over h->nfl/h->cur_start themselves (mali_queue.c, audit-sync
       * #1). Retire before appending, and wait for the oldest frame if retiring did not free a slot: an entry is the
       * arena range a submission still reads, so it is never dropped. A wait that cannot reach the oldest frame is a
       * lost device and is reported, not skipped. */
      if (h->nfl >= MALI_MAX_INFLIGHT) {
         hw_retire(h, MALI_MAX_INFLIGHT - 1);
         if (h->nfl >= MALI_MAX_INFLIGHT && hw_wait(h, h->fl[0].expected))
            return -EIO;
         if (h->nfl >= MALI_MAX_INFLIGHT)
            hw_retire(h, MALI_MAX_INFLIGHT - 1);
         if (h->nfl >= MALI_MAX_INFLIGHT)
            return -EIO;   /* the counter never reached the oldest frame: device lost */
      }
      if (getenv("MALI_FL_DBG")) fprintf(stderr, "mali_queue: fl append nfl=%u cap=%u expected=%llu\n", h->nfl, MALI_MAX_INFLIGHT, (unsigned long long)h->expected);
      h->fl[h->nfl].expected = h->expected;
      h->fl[h->nfl].start = h->cur_start;
      h->nfl++;
      return 0;
   }
   double w0 = profile_kick ? prof_now() : 0;
   int wr = hw_wait(h, h->expected);
   if (profile_kick) {
      static double acc; static unsigned cnt;
      double elapsed = prof_now() - w0;
      pthread_mutex_lock(&queue_stats_lock);
      acc += elapsed;
      if (++cnt % 100 == 0)
         fprintf(stderr, "PROF/syncwait frame GPU latency avg %.3f ms (n=%u instr)\n", acc / cnt, n);
      pthread_mutex_unlock(&queue_stats_lock);
   }
   if (getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk:   wait rc=%d counter=%llu expected=%llu\n", wr, (unsigned long long)*(volatile uint64_t *)h->sync.cpu, (unsigned long long)h->expected);
   return wr;
}

static int
hw_submit(void *u, const uint64_t *cs, unsigned n)
{
   return hw_submit_multi(u, cs, n, 1);
}

void
mali_hw_finish(struct mali_device *dev)
{
   struct mali_hwctx *h = dev->hw;
   const struct mali_backend_ops *be = mali_device_pdev(dev)->backend;

   if (!h)
      return;
   if (h->expected)
      hw_wait(h, h->expected);
   for (unsigned i = 0; i < h->n_old_tls; i++)
      be->bo_free(dev->kdev, &h->old_tls[i]);
   free(h->old_tls);
   h->old_tls = NULL;
   h->n_old_tls = h->cap_old_tls = 0;
   for (unsigned i = 0; i < h->n_ovf; i++)
      be->bo_free(dev->kdev, &h->ovf[i].bo);
   h->n_ovf = 0;
   for (unsigned i = 0; i < h->n_pool; i++)
      be->bo_free(dev->kdev, &h->ovf_pool[i]);
   h->n_pool = 0;
   pthread_mutex_lock(&g_bind_lock);
   if (g_cur == h) {
      g_cur = h->below;
      bind_hw(g_cur);
   } else {
      for (struct mali_hwctx *c = g_cur; c; c = c->below)
         if (c->below == h) {
            c->below = h->below;
            break;
         }
   }
   pthread_mutex_unlock(&g_bind_lock);
   for (unsigned i = 0; i < h->n_meta_sh; i++)
      be->bo_free(dev->kdev, &h->meta_sh[i]);
   if (h->heap_live)
      be->heap_destroy(dev->kdev, &h->heap);
   mali_fprof_finish(&h->fp);
   if (h->tls_live)
      be->bo_free(dev->kdev, &h->tls);
   if (h->arena_live)
      be->bo_free(dev->kdev, &h->arena);
   if (h->geo_live)
      be->bo_free(dev->kdev, &h->geo);
   if (h->sync_live)
      be->bo_free(dev->kdev, &h->sync);
   free(h);
   dev->hw = NULL;
}

VkResult
mali_hw_init(struct mali_device *dev)
{
   struct mali_physical_device *pdev = mali_device_pdev(dev);
   const struct mali_backend_ops *be = pdev->backend;
   struct mali_hwctx *h = calloc(1, sizeof *h);
   const unsigned arch = pdev->gpu.arch_major >= 12 ? 13 : pdev->gpu.arch_major == 10 ? 10 : 11;
   kb_v10 = arch == 10;   /* libkbase: SET_SB_ENTRY scoreboard select, ZSD bit 21 (see kbase_cs.h) */

   if (!h)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   h->dev = dev;
   dev->hw = h;
   mali_fprof_init(&h->fp, dev);
   const char *t = getenv("MALI_FRAME_TIMEOUT_MS");
   h->wait_ms = t ? (unsigned)strtoul(t, NULL, 0) : 10000;
   if (be->bo_alloc(dev->kdev, ARENA_BYTES, MALI_BO_HOT, &h->arena))
      goto fail;
   h->arena_live = true;
   if (be->bo_alloc(dev->kdev, 4096 + 65536, MALI_BO_COH, &h->geo)   /* tiler heap descriptor: the tiler updates it from several cores; coverage 0 at random without COHERENT_LOCAL (arch 11) */)
      goto fail;
   h->geo_live = true;
   if (be->bo_alloc(dev->kdev, 4096, MALI_BO_EVENT, &h->sync))
      goto fail;
   h->sync_live = true;
   if (be->heap_create(dev->kdev, getenv("MALI_HEAP_CHUNK") ? (uint32_t)atoi(getenv("MALI_HEAP_CHUNK")) : HEAP_CHUNK,
                       getenv("MALI_HEAP_INIT") ? (uint32_t)atoi(getenv("MALI_HEAP_INIT")) : 4, 64, &h->heap))
      goto fail;
   h->heap_live = true;
   h->ar.bo.cpu = h->arena.cpu;
   h->ar.bo.gpu_va = h->arena.gpu_va;
   h->ar.bo.size = h->arena.size;

   /* Tiler hierarchy mask: derived from the tile the FBD actually carries instead of the literal 0xfe, so the two cannot
    * drift apart. mali_render.c sets the FBD "Effective Tile Size" from env->tile_log2 only on v13 (64x64) and for 4x MSAA
    * (16x16); on v11 kb_fb_pack's default 32x32 applies, where 0xfe is the matching mask (levels 32x32 and up). v13 keeps
    * 0: PanVK prefers letting the hardware decide there (pan_desc.c: "On v12+, the hierarchy_mask is deprecated"), and that
    * is the value proven on the X8. MALI_HMASK_OLD=1 restores the old literal 0xfe on every arch for the phone A/B. */
   const char *hmo = getenv("MALI_HMASK_OLD");
   const bool hmask_old = hmo && hmo[0] == '1';
   const unsigned hmask = hmask_old ? 0xfe : (arch == 13 ? 0 : kb_tiler_hmask_from_tile(10));
   if (getenv("MALI_PIPE_DBG"))
      fprintf(stderr, "mali_vk: tiler hmask 0x%x (arch %u, FBD tile %ux%u)%s\n", hmask, arch,
              arch == 13 ? 64 : 32, arch == 13 ? 64 : 32, hmask_old ? ", MALI_HMASK_OLD=1" : "");
   struct mali_hw hw = {.user = h, .alloc = hw_alloc, .alloc_nz = hw_alloc_nz, .job_begin = hw_job_begin, .submit = hw_submit, .submit_multi = hw_submit_multi, .tls = hw_tls, .drain = hw_drain, .bo_wrote = hw_bo_wrote};
   hw.env = (struct mali_env){.arch = arch,
                              .hmask = hmask,
                              .tile_log2 = 12,
                              .slot = 3,
                              .tf_or = arch == 13 ? 0x40000 : 0,
                              .heap_ctx_va = h->heap.ctx_va,
                              .heap_first_chunk_va = h->heap.first_chunk_va,
                              .heap_chunk_size = h->heap.chunk_size,
                              .geo_cpu = h->geo.cpu,
                              .geo_va = h->geo.gpu_va,
                              .sync_va = h->sync.gpu_va,
                              .light_pending = &h->light_pending,
                              .core_id_range = pdev->gpu.core_id_range,
                              .tls_threads = pdev->gpu.tls_threads};
   kb_draw_tiler_heap_desc(h->geo.cpu, h->heap.first_chunk_va, h->heap.chunk_size);
   hw.env.heap_desc_ready = true;
   if (getenv("MALI_SOFT") && getenv("MALI_SOFT")[0] && strcmp(getenv("MALI_SOFT"), "0") != 0 &&
       pdev->backend->va_cpu) {
      hw.soft = hw_soft;
      hw.va_cpu = hw_va_cpu;
   }
   if (getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk: va arena %llx+%zx geo %llx sync %llx heap ctx %llx first %llx\n", (unsigned long long)h->arena.gpu_va, (size_t)h->arena.size, (unsigned long long)h->geo.gpu_va, (unsigned long long)h->sync.gpu_va, (unsigned long long)h->heap.ctx_va, (unsigned long long)h->heap.first_chunk_va);
   h->hw = hw;
   h->md = (struct mali_meta_dev){.user = h, .arch = arch, .alloc = meta_alloc, .free = meta_free, .upload_shader = meta_upload_shader};
   pthread_mutex_lock(&g_bind_lock);
   h->below = g_cur;
   g_cur = h;
   bind_hw(h);
   pthread_mutex_unlock(&g_bind_lock);
   return VK_SUCCESS;
fail:
   mali_hw_finish(dev);
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

VkResult
mali_queue_device_init(struct mali_device *dev)
{
   pthread_condattr_t ca;

   /* Backend creation can fail before queue setup. Its unwind already calls
    * mali_queue_device_finish, so a zero-filled device must not own fd 0. */
   dev->present_fence_fd = -1;
   pthread_mutex_init(&dev->sync_lock, NULL);
   pthread_condattr_init(&ca);
   pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
   pthread_cond_init(&dev->sync_cv, &ca);
   pthread_condattr_destroy(&ca);
   return VK_SUCCESS;
}

void
mali_queue_device_finish(struct mali_device *dev)
{
   if (dev->present_fence_fd >= 0)
      close(dev->present_fence_fd);
   dev->present_fence_fd = -1;
   pthread_cond_destroy(&dev->sync_cv);
   pthread_mutex_destroy(&dev->sync_lock);
}

int
mali_queue_last_fence_dup(struct mali_device *dev)
{
   if (!dev)
      return -1;
   int d = -1;
   pthread_mutex_lock(&dev->sync_lock);
   if (dev->present_fence_fd >= 0)
      d = dup(dev->present_fence_fd);
   pthread_mutex_unlock(&dev->sync_lock);
   return d;
}

/* May a present submission return before the frame it presents has finished on the GPU? Only when a fence travels with
 * the buffer: wsi_common imports the present's sync_file into the swapchain dma-buf (DMA_BUF_IOCTL_IMPORT_SYNC_FILE,
 * needs kernel >= 6.0: CMF 6.1 and poco-x8 6.6 have it, poco-x4's 5.10 returns ENOTTY) and the compositor waits on it.
 * kbase attaches no implicit fence to its dma-bufs itself, so without the ioctl the CPU wait is the only thing
 * keeping the compositor from sampling a half-drawn buffer, and stays. wsi_common's own probe result (made at the
 * first swapchain creation) is the decision; MALI_PRESENT_FENCE=0/1 forces it (tests), MALI_QUEUE_CPU_WAIT=1 = 0. */
static bool
mali_present_fence_ok(struct mali_device *dev)
{
   static int forced = -2;
   if (forced == -2) {
      const char *e = getenv("MALI_PRESENT_FENCE");
      forced = getenv("MALI_QUEUE_CPU_WAIT") ? 0 : e ? atoi(e) : -1;
   }
   if (forced >= 0)
      return forced;
   const struct wsi_device *w = &mali_device_pdev(dev)->wsi;
   if (w->sw)
      return 0;   /* software present: the CPU copies the frame, so the queue must wait for rendering first */
   return __atomic_load_n(&w->cached_sync_file_import_export_result, __ATOMIC_RELAXED) == UINT32_MAX;   /* wsi stores result - 1; VK_SUCCESS -> UINT32_MAX */
}

static VkResult mali_queue_submit_impl(struct vk_queue *vq, struct vk_queue_submit *submit, uint32_t *imported);

/* Failed work must never synthesize successful dependent signals. Loss-aware
 * waits observe device loss rather than treating unsent work as complete. */
static VkResult
mali_queue_submit(struct vk_queue *vq, struct vk_queue_submit *submit)
{
   uint32_t imported = 0;
   return mali_queue_submit_impl(vq, submit, &imported);
}

static VkResult
mali_queue_submit_impl(struct vk_queue *vq, struct vk_queue_submit *submit, uint32_t *imported)
{
   struct mali_device *dev = container_of(vq->base.device, struct mali_device, vk);
   const struct mali_backend_ops *be = mali_device_pdev(dev)->backend;

   if (vk_queue_is_lost(vq)) {
      if (getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk: queue already lost on submit\n");
      return VK_ERROR_DEVICE_LOST;
   }
   if (vk_queue_submit_has_bind(submit))
      return vk_error(vq, VK_ERROR_FEATURE_NOT_PRESENT); /* sparse: not supported */

   pthread_once(&queue_prof_once, queue_prof_init);
   const bool profile = queue_prof;
   double p0 = profile ? prof_now() : 0;
   unsigned deps_ext = 0, deps_own = 0, deps_already = 0, deps_async = 0, deps_fallback = 0;
   double deps_ext_ms = 0, deps_own_ms = 0, deps_max_ms = 0;
   bool cpu_reads = false;
   if (dev->async_ext_wait)
      for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
         if (mali_cmd_has_cpu_reads(mali_cmd_buffer_from_vk(submit->command_buffers[i]))) {
            cpu_reads = true;
            break;
         }
      }
   const bool can_gate = dev->async_ext_wait && !cpu_reads && be->submit_ext_gate;
   /* CPU-wait dependencies unless the in-order shortcut applies.
    * An imported sync_file has fd >= 0 and owner == NULL: mali_sync_import_sync_file
    * (mali_sync.c) clears owner; our queue's signal import below sets owner to vq.
    * Non-mali syncs and no-fd states are conservatively treated as own, never skipped. */
   for (uint32_t i = 0; i < submit->wait_count; i++) {
      const struct vk_sync_wait *w = &submit->waits[i];
      bool ext = false, same_queue = false, already = false;
      int gate_fd = -1;
      if ((profile || dev->async_ext_wait || mali_present_fence_ok(dev)) &&
          w->sync->type == &mali_sync_type) {
         struct mali_sync *ws = container_of(w->sync, struct mali_sync, vk);
         pthread_mutex_lock(&dev->sync_lock);
         ext = ws->fd >= 0 && ws->owner == NULL;
         same_queue = ws->fd >= 0 && ws->owner == vq;
         if (profile || (ext && dev->async_ext_wait)) {
            already = ws->fd < 0 && ws->signaled;
            /* A readiness probe only informs profiling and the optional GPU
             * gate. The CPU wait below already checks its own fence. */
            if (ws->fd >= 0 && (queue_prof || can_gate)) {
               struct pollfd pf = { .fd = ws->fd, .events = POLLIN };
               already = poll(&pf, 1, 0) > 0 && (pf.revents & POLLIN);
            }
         }
         /* Async candidate: a foreign fence that has not signalled yet. Duplicate under the lock so the fd outlives
          * a concurrent reset of the sync; the kernel takes its own reference to the fence at enqueue. */
         if (ext && !already && can_gate)
            gate_fd = fcntl(ws->fd, F_DUPFD_CLOEXEC, 0);
         pthread_mutex_unlock(&dev->sync_lock);
      }
      if (profile) {
         deps_ext += ext;
         deps_own += !ext;
         deps_already += already;
      }
      /* MALI_ASYNC_EXT_WAIT=1: let the GPU queue wait for the producer instead of this thread (submit_ext_gate,
       * mali_backend.h). Ordering is kept: this submission's command streams, and everything after them, sit behind
       * the gate in the ring. What the CPU wait also did was the device->CPU sweep of imports after the fence
       * (mali_backend_kbase.c kbase_fence_wait); that only matters to an import some CPU reader can observe, so the
       * async path is taken only while no import is observable (has_observable_imports), i.e. the GPU-only consumer
       * case (a compositor / X server sampling a client buffer). Anything else, and any failure, takes the CPU wait
       * below: the wait is never skipped. */
      if (gate_fd >= 0) {
         int gr = -ENOTSUP;
         if (be->has_observable_imports && !be->has_observable_imports(dev->kdev))
            gr = be->submit_ext_gate(dev->kdev, gate_fd);
         close(gate_fd);
          if (gr == 0) {
             deps_async++;
             continue;
          }
          if (gr == -EIO || be->device_lost(dev->kdev))
             return vk_queue_set_lost(vq, "async gate publication failed");
         deps_fallback++;
         static bool warned;
         if (!warned) {
            warned = true;
            fprintf(stderr, "mali_vk: MALI_ASYNC_EXT_WAIT: CPU-wait fallback (first reason: %d %s)\n", gr,
                    gr == -ENOTSUP ? "an import is CPU-observable" : strerror(-gr));
         }
      }
      /* A semaphore signalled by an earlier submission of THIS queue needs no CPU wait: the queue is one in-order
       * CS ring, so everything after it already runs behind that work. Waiting here made vkQueuePresent block
       * until the GPU finished the frame it presents, which serialised CPU and GPU whatever the frames in flight.
       * Only valid while the present carries the frame's fence to the compositor (mali_present_fence_ok). */
      if (same_queue && mali_present_fence_ok(dev))
         continue;
      struct mali_wait_prof before = {0};
      if (profile) before = mali_wait_prof;
      double wait_start = profile ? prof_now() : 0;
      VkResult r = vk_sync_wait(&dev->vk, w->sync, w->wait_value, VK_SYNC_WAIT_COMPLETE, UINT64_MAX);
      if (profile) {
         double elapsed = prof_now() - wait_start;
         if (ext) deps_ext_ms += elapsed; else deps_own_ms += elapsed;
         if (elapsed > deps_max_ms) deps_max_ms = elapsed;
         static _Thread_local struct mali_wait_prof sum;
         static _Thread_local unsigned calls;
         sum.fence_calls += mali_wait_prof.fence_calls - before.fence_calls;
         sum.kb_calls += mali_wait_prof.kb_calls - before.kb_calls;
         sum.kb_ns += mali_wait_prof.kb_ns - before.kb_ns;
         sum.sync_ns += mali_wait_prof.sync_ns - before.sync_ns;
         sum.wait_lock_ns += mali_wait_prof.wait_lock_ns - before.wait_lock_ns;
         /* Both buckets are wall time per submit-dependency wait; kb_ms includes poll and event handling. */
         if (++calls % 200 == 0)
            wait_prof_print(&sum, calls);
      }
      if (r != VK_SUCCESS) {
         if (getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk: queue dependency wait failed: %d\n", r);
         return vk_queue_set_lost(vq, "queue wait failed: %d", r);
      }
   }

   /* Earlier submissions may themselves be behind an async gate, even if
    * this submission has no foreign waits. Retire them before CPU reads. */
   if (cpu_reads) {
      int drain_fd = -1;
      int r = be->submit_signal(dev->kdev, &drain_fd);
      if (!r) {
         r = be->fence_wait(dev->kdev, drain_fd, -1);
         close(drain_fd);
      }
      if (r) {
         if (getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk: CPU-read drain failed: %d\n", r);
         return vk_queue_set_lost(vq, "CPU-read gate drain failed: %d", r);
      }
   }
   double p1 = profile ? prof_now() : 0;
   /* Signal-only submissions have no host synchronization or command
    * build. Reuse the boundary for stages that did not run. */
   double ph = p1;
   if (submit->command_buffer_count && be->host_sync) {
      be->host_sync(dev->kdev);
      if (profile)
         ph = prof_now();
   }
   struct mali_cmd_profile build_prof;
   if (profile) {
      /* Includes the pixel histogram. The disabled path never reads it. */
      memset(&build_prof, 0, sizeof build_prof);
      mali_cmd_profile = &build_prof;
   }
   /* Recorded frames: each is built, submitted and retired in order (mali_cmd_submit -> hw_submit). */
   for (uint32_t i = 0; i < submit->command_buffer_count; i++) {
      VkResult cr = mali_cmd_submit(submit->command_buffers[i]);
      if (cr != VK_SUCCESS && getenv("MALI_PIPE_DBG"))
         fprintf(stderr, "mali_vk: mali_cmd_submit returned %d\n", cr);
      if (cr != VK_SUCCESS)
         mali_cmd_profile = NULL;
      if (cr == VK_ERROR_DEVICE_LOST && getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk: frame submit lost\n");
      if (cr == VK_ERROR_DEVICE_LOST)
         return vk_queue_set_lost(vq, "frame submit failed");
      if (cr != VK_SUCCESS)
         return vk_error(vq, cr);
   }

   double p2 = profile && submit->command_buffer_count ? prof_now() : ph;
   if (profile)
      mali_cmd_profile = NULL;
   int fd = -1;
   /* The fence is only consumed through submit->signals (VkFence, semaphores, QueueWaitIdle and present all signal), so a
    * submission without signals skips the 2 KCPU ioctls, the kick and the fd close. Exception: a light ops frame (event.c)
    * relies on submit_signal's head flush; MALI_FENCE_ALWAYS=1 keeps the old behaviour. */
   static int always = -1;
   if (always < 0)
      always = getenv("MALI_FENCE_ALWAYS") != NULL;
   bool light = mali_ops_take_light(&dev->hw->light_pending);
   int r = 0;
   if (submit->signal_count || light || always)
      r = be->submit_signal(dev->kdev, &fd);
   if (r != 0) {
      if (getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk: submit_signal failed: %d\n", r);
      return vk_queue_set_lost(vq, "queue submit failed: %d", r);
   }

   VkResult res = VK_SUCCESS;
   for (uint32_t i = 0; i < submit->signal_count && res == VK_SUCCESS; i++) {
      struct vk_sync *s = submit->signals[i].sync;
      if (s->type == &mali_sync_type && fd >= 0)
         res = mali_sync_attach_fence(&dev->vk, s, fd, vq);
      else
         res = vk_sync_import_sync_file(&dev->vk, s, fd);
      if (res == VK_SUCCESS)
         *imported = i + 1;
   }
   /* Signal imports take their own references. Hand the backend's original fd
    * to the device instead of duplicating it and closing it on every submit.
    * Present readers still duplicate under sync_lock, so their references
    * survive replacement. A submit without a fence leaves the last one live. */
   if (fd >= 0) {
      pthread_mutex_lock(&dev->sync_lock);
      if (dev->present_fence_fd >= 0)
         close(dev->present_fence_fd);
      dev->present_fence_fd = fd;
      pthread_mutex_unlock(&dev->sync_lock);
   }
   /* M15: vk_common's present submit has no command buffers, the image acquire semaphores as waits and the render
    * semaphore as signal (an app's fence-only submit has no waits, so it is not counted). */
   if (dev->hw && dev->hw->fp.on && submit->command_buffer_count == 0 && submit->wait_count > 0 && submit->signal_count > 0)
      mali_fprof_present(&dev->hw->fp);
   if (res != VK_SUCCESS) {
      if (getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk: queue signal import failed: %d\n", res);
      return vk_queue_set_lost(vq, "queue signal import failed: %d", res); /* GPU work is in flight, its fence is lost */
   }
   if (profile) {
      double p3 = prof_now();
      pthread_mutex_lock(&queue_stats_lock);
      if (!pixels.submits) pixels.start_ms = p0;
      pixels.submits++;
      pixels.passes += build_prof.pixel_passes;
      pixels.area += build_prof.pixel_area;
      pixels.fb += build_prof.pixel_fb;
      pixels.loads += build_prof.pixel_load;
      pixels.clears += build_prof.pixel_clear;
      pixels.dontcare += build_prof.pixel_dontcare;
      pixels.msaa += build_prof.pixel_msaa;
      for (unsigned i = 0; i < MALI_PF_NMODES; i++)
         pixels.preload_modes[i] += build_prof.preload_modes[i];
      pixels.preload_px_intersect += build_prof.preload_px_intersect;
      pixels.preload_px_always += build_prof.preload_px_always;
      for (unsigned i = 0; i < MALI_PIXEL_BUCKETS; i++)
         if (build_prof.pixel_hist.b[i].count)
            mali_pixel_hist_add(&pixels.hist, &build_prof.pixel_hist.b[i]);
      pixels.hist.other_count += build_prof.pixel_hist.other_count;
      pixels.hist.other_px += build_prof.pixel_hist.other_px;
      if ((uint64_t)build_prof.pixel_big_w * build_prof.pixel_big_h > (uint64_t)pixels.big_w * pixels.big_h) {
         pixels.big_w = build_prof.pixel_big_w; pixels.big_h = build_prof.pixel_big_h;
      }
      if ((uint64_t)build_prof.pixel_fb_w * build_prof.pixel_fb_h > (uint64_t)pixels.fb_w * pixels.fb_h) {
         pixels.fb_w = build_prof.pixel_fb_w; pixels.fb_h = build_prof.pixel_fb_h;
      }
      if (pixels.submits % 200 == 0) {
         mali_crc_prof_print();
         double count = (double)pixels.submits, sec = (p3 - pixels.start_ms) / 1000.0;
         uint64_t always = 0;
         for (unsigned i = 0; i < MALI_PF_NMODES; i++)
            if (i != MALI_PF_INTERSECT) always += pixels.preload_modes[i];
         fprintf(stderr, "PROF/pixels_partial submits=%llu passes=%.2f px_render_area=%.2f px_fb=%.2f load_passes=%.2f clear_passes=%.2f dontcare_passes=%.2f msaa_passes=%.2f totals=%llu,%llu,%llu,%llu,%llu,%llu,%llu biggest=%ux%u largest_fb=%ux%u wall_s=%.3f px_per_s=%.2f bbox=raw preload_intersect=%.2f preload_always=%.2f zs_attachment=%.2f zs_load=%.2f clean_tile=%.2f msaa=%.2f resolve=%.2f src=%.2f empty=%.2f no_candidate=%.2f px_load_intersect=%.2f px_load_always=%.2f eligibility=would_be\n",
                 (unsigned long long)pixels.submits, pixels.passes/count, pixels.area/count, pixels.fb/count,
                 pixels.loads/count, pixels.clears/count, pixels.dontcare/count, pixels.msaa/count,
                 (unsigned long long)pixels.passes, (unsigned long long)pixels.area, (unsigned long long)pixels.fb,
                 (unsigned long long)pixels.loads, (unsigned long long)pixels.clears,
                 (unsigned long long)pixels.dontcare, (unsigned long long)pixels.msaa,
                 pixels.big_w, pixels.big_h, pixels.fb_w, pixels.fb_h, sec, sec > 0 ? pixels.area/sec : 0.0,
                 pixels.preload_modes[MALI_PF_INTERSECT]/count, always/count,
                 pixels.preload_modes[MALI_PF_ALWAYS_ZS_ATTACHMENT]/count, pixels.preload_modes[MALI_PF_ALWAYS_ZS_LOAD]/count,
                 pixels.preload_modes[MALI_PF_ALWAYS_CLEAN_TILE]/count, pixels.preload_modes[MALI_PF_ALWAYS_MSAA]/count,
                 pixels.preload_modes[MALI_PF_ALWAYS_RESOLVE]/count, pixels.preload_modes[MALI_PF_ALWAYS_SRC]/count,
                 pixels.preload_modes[MALI_PF_ALWAYS_EMPTY]/count, pixels.preload_modes[MALI_PF_NONE]/count,
                 pixels.preload_px_intersect/count, pixels.preload_px_always/count);
      }
      if (pixels.submits == 200 || pixels.submits % 1000 == 0) {
         bool used[MALI_PIXEL_BUCKETS] = {0};
         static const char *names[] = {"none", "load", "clear", "dontcare"};
         fprintf(stderr, "PROF/pixels_top submits=%llu", (unsigned long long)pixels.submits);
         for (unsigned rank = 0; rank < 8; rank++) {
            int best = -1;
            for (unsigned i = 0; i < MALI_PIXEL_BUCKETS; i++)
               if (!used[i] && pixels.hist.b[i].count &&
                   (best < 0 || pixels.hist.b[i].count > pixels.hist.b[best].count))
                  best = (int)i;
            if (best < 0) break;
            used[best] = true;
            const struct mali_pixel_bucket *b = &pixels.hist.b[best];
            fprintf(stderr, " [%ux%u,%ux%u,%s,%u count=%llu per_submit=%.3f px_share=%.2f%%]",
                    b->fw, b->fh, b->rw, b->rh, names[b->load], b->samples,
                    (unsigned long long)b->count, (double)b->count/pixels.submits,
                    pixels.area ? 100.0 * b->px/pixels.area : 0.0);
         }
         fprintf(stderr, " other_count=%llu other_px_share=%.2f%% bbox=raw\n",
                 (unsigned long long)pixels.hist.other_count,
                 pixels.area ? 100.0 * pixels.hist.other_px/pixels.area : 0.0);
      }
      /* The submit averages are process-wide too. */
      prof_acc[0] += p1 - p0; prof_acc[1] += p2 - p1; prof_acc[2] += p3 - p2;
      prof_acc[3] += ph - p1; prof_acc[4] += p2 - ph;
      if (++prof_n % 200 == 0) {
         fprintf(stderr, "PROF/submit(avg ms of %u): waits %.3f cmd_submit %.3f host_sync %.3f cmd_build %.3f signal+import %.3f\n", prof_n, prof_acc[0] / prof_n, prof_acc[1] / prof_n, prof_acc[3] / prof_n, prof_acc[4] / prof_n, prof_acc[2] / prof_n);
      }
      pthread_mutex_unlock(&queue_stats_lock);
      static _Thread_local unsigned dep_n;
      static _Thread_local double dep_waits, dep_ext, dep_own, dep_already, dep_ext_ms, dep_own_ms, dep_max, dep_async, dep_fallback;
      dep_n++;
      dep_waits += submit->wait_count; dep_ext += deps_ext; dep_own += deps_own; dep_already += deps_already;
      dep_ext_ms += deps_ext_ms; dep_own_ms += deps_own_ms; dep_async += deps_async; dep_fallback += deps_fallback;
      if (deps_max_ms > dep_max) dep_max = deps_max_ms;
      if (dep_n % 200 == 0)
         fprintf(stderr, "PROF/submit_deps submits=%u waits=%.2f ext=%.2f own=%.2f already=%.2f ext_ms=%.3f own_ms=%.3f max_ms=%.3f async=%.2f fallback=%.2f\n",
                 dep_n, dep_waits / dep_n, dep_ext / dep_n, dep_own / dep_n, dep_already / dep_n,
                 dep_ext_ms / dep_n, dep_own_ms / dep_n, dep_max, dep_async / dep_n, dep_fallback / dep_n);
      static _Thread_local struct mali_cmd_profile total;
      static _Thread_local double total_build;
      static _Thread_local unsigned build_n;
#define ADD(field) total.field += build_prof.field
      ADD(setup); ADD(marks); ADD(prepare); ADD(indirect); ADD(graphics); ADD(compute); ADD(ops); ADD(concat); ADD(submit);
      ADD(passes); ADD(draws); ADD(dispatches); ADD(meta_ops); ADD(sync_ops); ADD(gpu_write_bos); ADD(write_overflow);
#undef ADD
      total_build += p2 - ph;
      if (++build_n % 200 == 0) {
         double measured = total.setup + total.marks + total.prepare + total.indirect + total.graphics + total.compute +
                           total.ops + total.concat + total.submit;
         fprintf(stderr, "PROF/cmd_build submits=%u passes=%.2f draws=%.2f dispatches=%.2f meta_ops=%.2f sync_ops=%.2f gpu_write_bos=%.2f write_overflow=%.2f setup=%.3f marks=%.3f prepare=%.3f indirect=%.3f graphics=%.3f compute=%.3f ops=%.3f concat=%.3f submit=%.3f other=%.3f total=%.3f ms\n",
                 build_n, (double)total.passes/build_n, (double)total.draws/build_n, (double)total.dispatches/build_n,
                 (double)total.meta_ops/build_n, (double)total.sync_ops/build_n, (double)total.gpu_write_bos/build_n,
                 (double)total.write_overflow/build_n, total.setup/build_n, total.marks/build_n, total.prepare/build_n,
                 total.indirect/build_n, total.graphics/build_n, total.compute/build_n, total.ops/build_n,
                 total.concat/build_n, total.submit/build_n, (total_build-measured)/build_n, total_build/build_n);
      }
   }
   return res;
}

static VkResult
mali_device_check_status(struct vk_device *vk)
{
   struct mali_device *dev = container_of(vk, struct mali_device, vk);

   if (mali_device_pdev(dev)->backend->device_lost(dev->kdev)) {
      if (getenv("MALI_PIPE_DBG")) fprintf(stderr, "mali_vk: device check reports lost\n");
      return VK_ERROR_DEVICE_LOST;
   }
   return VK_SUCCESS;
}

void
mali_queue_setup(struct mali_device *dev)
{
   dev->queue.vk.driver_submit = mali_queue_submit;
   dev->vk.check_status = mali_device_check_status;
}
