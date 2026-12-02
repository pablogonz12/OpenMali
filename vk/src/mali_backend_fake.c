/* SPDX-License-Identifier: MIT */
/* Fake backend: no kernel, no GPU. Describes one of the two target GPUs so the front end can be
 * built and exercised on the laptop. MALI_FAKE_GPU=v11 (default), v10 or v13. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "mali_backend.h"
#include <time.h>

#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int
fake_probe(struct mali_gpu_info *out)
{
   const char *which = getenv("MALI_FAKE_GPU");

   memset(out, 0, sizeof(*out));
   out->fake = true;
   out->heap_bytes = 2ull << 30;

   if (which == NULL || strcmp(which, "v11") == 0) {
      /* CMF Phone 1: Mali-G615 MC2, arch 11.8, kbase uAPI 1.21 */
      out->gpu_id = 0xB8030000u;
      out->core_count = 2;
      out->core_id_range = 2;
      out->tls_threads = 2048;
      out->uapi_major = 1;
      out->uapi_minor = 21;
      strcpy(out->name, "Mali-G615 MC2");
   } else if (strcmp(which, "v10") == 0) {
      /* Poco X4 GT: Mali-G610 MC6 (Dimensity 8100), arch 10.8, CSF. Measured with probe/probe.c
       * (vk/DEVICE-poco-x4.md): gpu_id 0xA8670000, kbase r32p1 uAPI 1.18, shader_present 0x130013 (6 cores, non-contiguous). */
      out->gpu_id = 0xA8670000u;
      out->core_count = 6;
      out->core_id_range = 21;   /* highest set bit of shader_present 0x130013, as the kbase backend computes it */
      out->tls_threads = 2048;
      out->uapi_major = 1;
      out->uapi_minor = 18;
      strcpy(out->name, "Mali-G610 MC6");
   } else if (strcmp(which, "v13") == 0) {
      /* Poco X8 Pro Max: Mali-G925 MC11, arch 13.8, kbase uAPI 1.30 */
      out->gpu_id = 0xD8000000u;
      out->core_count = 11;
      out->core_id_range = 11;
      out->tls_threads = 2048;
      out->uapi_major = 1;
      out->uapi_minor = 30;
      strcpy(out->name, "Mali-G925 MC11");
   } else {
      return -ENODEV;
   }

   out->arch_major = out->gpu_id >> 28;
   out->arch_minor = (out->gpu_id >> 24) & 0xf;
   return 0;
}

/* The fake "GPU" retires every submission at once: the fence is an eventfd that is already readable.
 * MALI_FAULT_INJECT=n makes the n-th submission fail (device lost). MALI_FAKE_SLOW_US=n delays the
 * signal by n us (a helper thread writes the eventfd) so that waits really block. */
struct slow_ev;
struct fake_gate {
   struct fake_gate *next;
   int fd;
};
struct mali_kdev {
   pthread_mutex_t lock;
   unsigned long submits, fault_at;
   unsigned slow_us;
   pthread_mutex_t wait_lock;   /* models kbase's notification-read lock: a blocking fence wait holds it for <= 20 ms slices */
   unsigned long cs_submits, cs_instr;
   uint64_t next_va;
   bool lost;
   /* Offline checking (MALI_FAKE_DUMP=path|-): BO registry + decoded-stream dump, see tests/golden.py */
   struct fake_bo *bos;
   unsigned nbos, capbos, id, kicks;
   /* MALI_FAKE_SLOW_US: one timer thread per device signals the delayed fences in due order. It is joined in device destroy: a detached
    * thread per fence could still be returning from usleep() inside the driver .so when the loader dlclose()d it (SEGV at exit, pc in
    * unmapped code). */
   struct slow_ev *slow_q, *slow_tail;
   struct fake_gate *gates;
   pthread_cond_t slow_cv;
   pthread_t slow_thr;
   bool slow_started, slow_stop;
   /* MALI_FAKE_CS_US=n (opt-in, off by default so the goldens and the instant-retire tests are unchanged): a GPU timeline. Every
    * SYNC_ADD64 of a kicked command stream (the frame's retire signal, an event set) becomes an event on the timer queue, due n us
    * after the previous one finished (one in-order GPU), and the timer thread performs the add on the CPU mapping of its target.
    * Waits on the retire counter then really block until "the GPU" got there, and a fence signals no earlier than the work before
    * it. MALI_FAKE_WAIT_FAIL=n: the n-th wait_counter call fails like a lost device, and every later one too. */
   unsigned cs_us;
   uint64_t busy_ns;            /* GPU timeline: when the last queued work finishes */
   unsigned pending_adds;       /* counter events not yet performed */
   pthread_cond_t cnt_cv;       /* broadcast after each performed add */
   unsigned long waits, wait_fail_at;
   bool wait_dead;
};

struct slow_ev {
   struct slow_ev *next;
   int fd;                 /* dup of the fence eventfd: written then closed by the timer thread; -1 = a counter event */
   uint64_t due_ns;
   uint64_t va, add;       /* counter event: += add at due_ns on the CPU mapping of va (resolved then: the BO may be gone by then) */
   struct fake_gate *gates;
};


/* ---- offline checking: BO registry, BO flag rules, command-stream dump (read by tests/golden.py) ----
 * VAs are a deterministic bump allocator and BOs are numbered in creation order, so a dump has no host pointers/timestamps. */
struct fake_bo {
   uint64_t va;
   size_t size;
   uint32_t flags;
   int kind;                  /* 0 = BO, 1 = tiler heap (no CPU mapping) */
   bool live;
   bool imported;
   void *cpu;
   uint64_t *phash;           /* per 4 KiB page FNV-1a of what was last dumped */
};

static unsigned g_fake_ndev;
static FILE *g_dump_file;

static FILE *
dump_out(void)
{
   static bool tried;
   if (!tried) {
      tried = true;
      const char *p = getenv("MALI_FAKE_DUMP");
      if (p && *p)
         g_dump_file = strcmp(p, "-") ? fopen(p, "a") : stdout;
   }
   return g_dump_file;
}

/* Rules for BO flags (hardware found: wrong allocation flags broke Poco v13; the kbase backend picks the allocation type by
 * flag precedence EXPORT > EVENT > EXEC > plain, so a combination silently loses a flag). Returns a message or NULL. */
static const char *
fake_flag_rule(size_t size, uint32_t flags)
{
   const uint32_t known = MALI_BO_CACHED | MALI_BO_EXPORT | MALI_BO_EVENT | MALI_BO_EXEC | MALI_BO_HOSTLAZY | MALI_BO_HOT | MALI_BO_COH;
   if (flags & ~known)
      return "unknown MALI_BO_* bits";
   if (size == 0)
      return "zero-size BO";
   if ((flags & MALI_BO_EVENT) && (flags & (MALI_BO_CACHED | MALI_BO_EXPORT | MALI_BO_EXEC | MALI_BO_HOT | MALI_BO_HOSTLAZY)))
      return "EVENT BO (CQS words, kernel visible) must be plain uncached GPU memory: no CACHED/EXPORT/EXEC/HOT/HOSTLAZY";
   if ((flags & MALI_BO_EXEC) && (flags & (MALI_BO_CACHED | MALI_BO_EXPORT | MALI_BO_HOT | MALI_BO_HOSTLAZY)))
      return "EXEC BO (shader binaries) must not be CACHED/EXPORT/HOT/HOSTLAZY (GPU_RD|GPU_EX only)";
   if ((flags & MALI_BO_EXPORT) && (flags & MALI_BO_HOT))
      return "HOT (arena) BO cannot be a dma-buf export";
   if ((flags & MALI_BO_HOT) && (flags & MALI_BO_HOSTLAZY))
      return "HOT and HOSTLAZY are opposites (MEM_SYNC every submit vs never)";
   return NULL;
}

static uint64_t
page_hash(const uint8_t *p)
{
   uint64_t h = 1469598103934665603ull;
   for (unsigned i = 0; i < 4096; i += 8) {
      uint64_t w;
      memcpy(&w, p + i, 8);
      h = (h ^ w) * 1099511628211ull;
   }
   return h;
}

static struct fake_bo *
reg_bo(struct mali_kdev *k, uint64_t va, size_t size, uint32_t flags, int kind, void *cpu)
{
   if (k->nbos == k->capbos) {
      unsigned c = k->capbos ? k->capbos * 2 : 64;
      struct fake_bo *n = realloc(k->bos, c * sizeof(*n));
      if (!n)
         return NULL;
      k->bos = n;
      k->capbos = c;
   }
   struct fake_bo *b = &k->bos[k->nbos++];
   *b = (struct fake_bo){.va = va, .size = size, .flags = flags, .kind = kind, .live = true, .cpu = cpu};
   if (kind == 0) {
      static const uint8_t zero[4096];
      uint64_t zh = page_hash(zero);   /* all-zero pages are never dumped (a reader's Mem reads unmapped bytes as 0 anyway) */
      size_t np = size / 4096 ? size / 4096 : 1;
      b->phash = malloc(np * sizeof(uint64_t));
      for (size_t i = 0; b->phash && i < np; i++)
         b->phash[i] = zh;
   }
   return b;
}

static void
emit_hex(FILE *f, const uint8_t *p, size_t n)
{
   static const char hx[] = "0123456789abcdef";
   for (size_t i = 0; i < n; i++) {
      fputc(hx[p[i] >> 4], f);
      fputc(hx[p[i] & 15], f);
   }
}

/* One kick: live regions (numbered by creation order), the pages that changed since the last dump, then the stream. */
static void
dump_kick(struct mali_kdev *k, const uint64_t *cs, unsigned n)
{
   FILE *f = dump_out();
   if (!f)
      return;
   k->kicks++;
   fprintf(f, "{\"ev\":\"kick\",\"dev\":%u,\"n\":%u}\n", k->id, k->kicks);
   for (unsigned i = 0; i < k->nbos; i++) {
      struct fake_bo *b = &k->bos[i];
      fprintf(f, "{\"ev\":\"region\",\"dev\":%u,\"id\":%u,\"va\":\"0x%llx\",\"len\":%zu,\"kind\":%d,\"flags\":%u,\"live\":%d}\n", k->id, i,
              (unsigned long long)b->va, b->size, b->kind, b->flags, b->live);
      if (!b->live || b->kind != 0 || !b->cpu)
         continue;
      for (size_t o = 0; o < b->size; o += 4096) {
         const uint8_t *pg = (const uint8_t *)b->cpu + o;
         uint64_t h = page_hash(pg);
         if (!b->phash || h == b->phash[o / 4096])
            continue;
         b->phash[o / 4096] = h;
         fprintf(f, "{\"ev\":\"mem\",\"dev\":%u,\"va\":\"0x%llx\",\"hex\":\"", k->id, (unsigned long long)(b->va + o));
         emit_hex(f, pg, 4096);
         fputs("\"}\n", f);
      }
   }
   fprintf(f, "{\"ev\":\"ring\",\"dev\":%u,\"n\":%u,\"hex\":\"", k->id, k->kicks);
   emit_hex(f, (const uint8_t *)cs, (size_t)n * 8);
   fputs("\"}\n", f);
   fflush(f);
}

static int
fake_device_create(const struct mali_gpu_info *gpu, struct mali_kdev **out)
{
   struct mali_kdev *k = calloc(1, sizeof(*k));
   if (!k)
      return -ENOMEM;
   pthread_mutex_init(&k->lock, NULL);
   pthread_mutex_init(&k->wait_lock, NULL);
   pthread_condattr_t ca; /* initialised once here, so a failed timer start never re-inits it; monotonic for the timed wait */
   pthread_condattr_init(&ca);
   pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
   pthread_cond_init(&k->slow_cv, &ca);
   pthread_cond_init(&k->cnt_cv, &ca);
   pthread_condattr_destroy(&ca);
   const char *f = getenv("MALI_FAULT_INJECT"), *sl = getenv("MALI_FAKE_SLOW_US"), *cu = getenv("MALI_FAKE_CS_US"), *wf = getenv("MALI_FAKE_WAIT_FAIL");
   k->fault_at = f ? strtoul(f, NULL, 10) : 0;
   k->slow_us = sl ? (unsigned)strtoul(sl, NULL, 10) : 0;
   k->cs_us = cu ? (unsigned)strtoul(cu, NULL, 10) : 0;
   k->wait_fail_at = wf ? strtoul(wf, NULL, 10) : 0;
   k->next_va = 0x5f00000000ull;
   k->id = g_fake_ndev++;
   *out = k;
   return 0;
}

static void
fake_device_destroy(struct mali_kdev *k)
{
   if (!k)
      return;
   if (k->slow_started) {
      pthread_mutex_lock(&k->lock);
      k->slow_stop = true;
      pthread_cond_signal(&k->slow_cv);
      pthread_mutex_unlock(&k->lock);
      pthread_join(k->slow_thr, NULL);
   }
   while (k->gates) {
      struct fake_gate *g = k->gates;
      k->gates = g->next;
      close(g->fd);
      free(g);
   }
   pthread_cond_destroy(&k->slow_cv);
   pthread_cond_destroy(&k->cnt_cv);
   pthread_mutex_destroy(&k->lock);
   for (unsigned i = 0; i < k->nbos; i++)
      free(k->bos[i].phash);
   free(k->bos);
   free(k);
}

static int
fake_map(struct mali_kdev *k, int fd, size_t size, uint32_t flags, struct mali_bo *out)
{
   void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (p == MAP_FAILED)
      return -errno;
   pthread_mutex_lock(&k->lock);
   uint64_t va = k->next_va;
   k->next_va += size + 4096;
   pthread_mutex_unlock(&k->lock);
   *out = (struct mali_bo){.gpu_va = va, .cpu = p, .size = size, .flags = flags, .dmabuf_fd = fd};
   pthread_mutex_lock(&k->lock);
   reg_bo(k, va, size, flags, 0, p);
   pthread_mutex_unlock(&k->lock);
   return 0;
}

static int
fake_bo_alloc(struct mali_kdev *k, size_t size, uint32_t flags, struct mali_bo *out)
{
   if (getenv("MALI_FAKE_BADFLAGS"))   /* self-test of the flag rules: every BO asks for a combination the kernel would silently downgrade */
      flags |= MALI_BO_EVENT | MALI_BO_CACHED;
   const char *rule = fake_flag_rule(size, flags);
   if (rule) {
      fprintf(stderr, "mali-fake RULE VIOLATION: bo_alloc(size %zu, flags 0x%x): %s\n", size, flags, rule);
      return -EINVAL;
   }
   size = (size + 4095) & ~(size_t)4095;
   if (size > (1ull << 32))
      return -ENOMEM;
   int fd = (int)syscall(SYS_memfd_create, "mali-fake-bo", 1u /* MFD_CLOEXEC */); /* no libc wrapper below API 30 */
   if (fd < 0)
      return -errno;
   if (ftruncate(fd, size)) {
      int e = errno;
      close(fd);
      return -e;
   }
   int r = fake_map(k, fd, size, flags, out);
   if (r) {
      close(fd);
      return r;
   }
   if (!(flags & MALI_BO_EXPORT)) {
      close(fd);
      out->dmabuf_fd = -1;
   }
   return 0;
}

static int
fake_bo_import(struct mali_kdev *k, int fd, size_t size, uint32_t flags, struct mali_bo *out)
{
   size = (size + 4095) & ~(size_t)4095;
   struct stat st;
   if (fstat(fd, &st) || (size_t)st.st_size < size)
      return -EINVAL;
   int d = fcntl(fd, F_DUPFD_CLOEXEC, 3);
   if (d < 0)
      return -errno;
   int r = fake_map(k, d, size, flags | MALI_BO_EXPORT, out);
   if (!r) {
      pthread_mutex_lock(&k->lock);
      for (unsigned i = 0; i < k->nbos; i++)
         if (k->bos[i].live && k->bos[i].va == out->gpu_va)
            k->bos[i].imported = true;
      pthread_mutex_unlock(&k->lock);
   }
   if (r)
      close(d);
   return r;
}

static void
fake_bo_free(struct mali_kdev *k, struct mali_bo *bo)
{
   pthread_mutex_lock(&k->lock);
   for (unsigned i = 0; i < k->nbos; i++)
      if (k->bos[i].live && k->bos[i].kind == 0 && k->bos[i].va == bo->gpu_va)
         k->bos[i].live = false;
   pthread_mutex_unlock(&k->lock);
   if (bo->cpu)
      munmap(bo->cpu, bo->size);
   if (bo->dmabuf_fd >= 0)
      close(bo->dmabuf_fd);
   bo->cpu = NULL;
   bo->dmabuf_fd = -1;
}

/* Test hook (tests/t_resources.c): live (allocated, not freed) buffer BOs of this device, so a free through the wrong device is visible. */
unsigned
mali_fake_live_bos(struct mali_kdev *k)
{
   unsigned n = 0;
   pthread_mutex_lock(&k->lock);
   for (unsigned i = 0; i < k->nbos; i++)
      n += k->bos[i].live && k->bos[i].kind == 0;
   pthread_mutex_unlock(&k->lock);
   return n;
}

static void
fake_bo_cache(struct mali_kdev *k, const struct mali_bo *bo, size_t off, size_t len, bool invalidate)
{
   __sync_synchronize();
}

/* Software rasteriser (mali_soft.c): the CPU mapping of a live BO range. The registry is the fake backend's memory model. */
static void *
fake_va_cpu(struct mali_kdev *k, uint64_t va, size_t size)
{
   void *p = NULL;
   pthread_mutex_lock(&k->lock);
   for (unsigned i = 0; i < k->nbos; i++) {
      struct fake_bo *b = &k->bos[i];
      if (!b->live || !b->cpu || b->kind != 0)
         continue;
      if (va >= b->va && va + size <= b->va + b->size) {
         p = (uint8_t *)b->cpu + (va - b->va);
         break;
      }
   }
   pthread_mutex_unlock(&k->lock);
   return p;
}

static int
fake_bo_export(struct mali_kdev *k, const struct mali_bo *bo)
{
   if (bo->dmabuf_fd < 0)
      return -EINVAL;
   int fd = fcntl(bo->dmabuf_fd, F_DUPFD_CLOEXEC, 3);
   return fd < 0 ? -errno : fd;
}

static uint64_t
now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* CPU address of a live, mapped BO's 8 bytes at va (k->lock held), NULL when no BO holds it (freed since the kick). */
static uint64_t *
cs_model_target(struct mali_kdev *k, uint64_t va)
{
   for (unsigned b = 0; b < k->nbos; b++)
      if (k->bos[b].live && k->bos[b].cpu && va >= k->bos[b].va && va + 8 <= k->bos[b].va + k->bos[b].size)
         return (uint64_t *)((uint8_t *)k->bos[b].cpu + (va - k->bos[b].va));
   return NULL;
}

static bool
fake_has_observable_imports(struct mali_kdev *k)
{
   const char *v = getenv("MALI_FAKE_OBSERVABLE_IMPORT");
   bool found = v && !strcmp(v, "1");
   pthread_mutex_lock(&k->lock);
   for (unsigned i = 0; i < k->nbos; i++)
      found |= k->bos[i].live && k->bos[i].imported && k->bos[i].cpu;
   pthread_mutex_unlock(&k->lock);
   return found;
}

static int
fake_submit_ext_gate(struct mali_kdev *k, int fd)
{
   const char *v = getenv("MALI_FAKE_REJECT_EXT_GATE");
   if (v && !strcmp(v, "1"))
      return -ENOSYS;
   struct fake_gate *g = malloc(sizeof(*g));
   if (!g)
      return -ENOMEM;
   g->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
   if (g->fd < 0) {
      int err = errno;
      free(g);
      return -err;
   }
   pthread_mutex_lock(&k->lock);
   g->next = k->gates;
   k->gates = g;
   pthread_mutex_unlock(&k->lock);
   return 0;
}

static void *
slow_thread(void *arg)
{
   struct mali_kdev *k = arg;
   pthread_mutex_lock(&k->lock);
   for (;;) {
      struct slow_ev *e = k->slow_q;
      if (!e) {
         if (k->slow_stop)
            break;
         pthread_cond_wait(&k->slow_cv, &k->lock);
         continue;
      }
      struct fake_gate **p = &e->gates;
      while (*p) {
         struct fake_gate *g = *p;
         struct pollfd pf = {g->fd, POLLIN, 0};
         if (k->slow_stop || (poll(&pf, 1, 0) > 0 && (pf.revents & POLLIN))) {
            *p = g->next;
            /* Optional test eventfd: acknowledge actual gate retirement. */
            const char *ack = getenv("MALI_FAKE_GATE_ACK_FD");
            if (!k->slow_stop && ack) {
               uint64_t one = 1;
               if (write(atoi(ack), &one, sizeof(one)) < 0) {}
            }
            close(g->fd);
            free(g);
         } else {
            p = &g->next;
         }
      }
      if (e->gates && !k->slow_stop) {
         uint64_t wake = now_ns() + 10000000ull;
         struct timespec ts = {(time_t)(wake / 1000000000ull), (long)(wake % 1000000000ull)};
         pthread_cond_timedwait(&k->slow_cv, &k->lock, &ts);
         continue;
      }
      /* Sleep until due, but wake on destroy (slow_stop is rechecked under the lock): then everything left is signalled at once. */
      if (!k->slow_stop && now_ns() < e->due_ns) {
         struct timespec ts = {(time_t)(e->due_ns / 1000000000ull), (long)(e->due_ns % 1000000000ull)};
         pthread_cond_timedwait(&k->slow_cv, &k->lock, &ts); /* CLOCK_MONOTONIC condvar; re-evaluate the head after any wake */
         continue;
      }
      k->slow_q = e->next;
      if (!k->slow_q)
         k->slow_tail = NULL;
      if (e->fd < 0) {   /* counter event (MALI_FAKE_CS_US): the GPU reached this SYNC_ADD64 */
         uint64_t *ctr = cs_model_target(k, e->va);
         if (ctr)
            __atomic_add_fetch(ctr, e->add, __ATOMIC_SEQ_CST);
         k->pending_adds--;
         pthread_cond_broadcast(&k->cnt_cv);
         free(e);
         continue;
      }
      uint64_t one = 1;
      if (write(e->fd, &one, sizeof(one)) < 0) {}
      close(e->fd);
      free(e);
   }
   pthread_mutex_unlock(&k->lock);
   return NULL;
}

/* Append an event to the timer queue (k->lock held). Due times stay monotonic: the queue is one in-order GPU, so nothing completes
 * before the work queued ahead of it (with MALI_FAKE_CS_US a fence never signals before the frames submitted before it). */
static bool
slow_push_locked(struct mali_kdev *k, struct slow_ev *e)
{
   if (!k->slow_started) {
      if (pthread_create(&k->slow_thr, NULL, slow_thread, k))
         return false;
      k->slow_started = true;
   }
   if (k->cs_us && k->slow_tail && e->due_ns < k->slow_tail->due_ns)
      e->due_ns = k->slow_tail->due_ns;
   /* The first event after a foreign gate carries it; all later events queue behind it. */
   e->gates = k->gates;
   k->gates = NULL;
   if (k->slow_tail)
      k->slow_tail->next = e;
   else
      k->slow_q = e;
   k->slow_tail = e;
   pthread_cond_signal(&k->slow_cv);
   return true;
}

/* MALI_FAKE_CS_US: walk the kicked stream with a register file (MOVE48, MOVE32, ADD_IMM64) and queue every SYNC_ADD64 as a counter
 * event, each one cs_us of GPU time after the previous. A target without a CPU mapping is ignored. k->lock held. */
static void
cs_model_kick(struct mali_kdev *k, const uint64_t *cs, unsigned n)
{
   uint32_t r[256] = {0};
   for (unsigned i = 0; i < n; i++) {
      const uint64_t w = cs[i];
      const unsigned op = (unsigned)(w >> 56), d = (unsigned)(w >> 48) & 0xff;
      if (op == 1 && d < 255) {          /* MOVE48 */
         r[d] = (uint32_t)w;
         r[d + 1] = (uint32_t)(w >> 32) & 0xffff;
      } else if (op == 2) {              /* MOVE32 */
         r[d] = (uint32_t)w;
      } else if (op == 17 && d < 255) {  /* ADD_IMM64 */
         const unsigned src = (unsigned)(w >> 40) & 0xff;
         uint64_t v = (src < 255 ? r[src] | (uint64_t)r[src + 1] << 32 : 0) + (uint64_t)(int64_t)(int32_t)(uint32_t)w;
         r[d] = (uint32_t)v;
         r[d + 1] = (uint32_t)(v >> 32);
      } else if (op == 51) {             /* SYNC_ADD64 */
         const unsigned ar = (unsigned)(w >> 40) & 0xff, dr = (unsigned)(w >> 32) & 0xff;
         if (ar >= 255 || dr >= 255)
            continue;
         const uint64_t va = r[ar] | (uint64_t)r[ar + 1] << 32, add = r[dr] | (uint64_t)r[dr + 1] << 32;
         uint64_t *cpu = cs_model_target(k, va);
         struct slow_ev *e = cpu ? calloc(1, sizeof(*e)) : NULL;
         if (!e)
            continue;
         uint64_t now = now_ns();
         k->busy_ns = (k->busy_ns > now ? k->busy_ns : now) + (uint64_t)k->cs_us * 1000;
         *e = (struct slow_ev){.fd = -1, .due_ns = k->busy_ns, .va = va, .add = add};
         if (slow_push_locked(k, e))
            k->pending_adds++;
         else {
            __atomic_add_fetch(cpu, add, __ATOMIC_SEQ_CST);   /* no timer thread: the GPU is instant */
            free(e);
         }
      }
   }
}

/* Queue the delayed signal of eventfd copy `fd` (takes ownership); false: fall back to signalling now. */
static bool
slow_queue(struct mali_kdev *k, int fd, unsigned us)
{
   struct slow_ev *e = calloc(1, sizeof(*e));
   if (!e)
      return false;
   e->fd = fd;
   e->due_ns = now_ns() + (uint64_t)us * 1000;
   pthread_mutex_lock(&k->lock);
   if (k->cs_us && e->due_ns < k->busy_ns)
      e->due_ns = k->busy_ns;   /* the fence follows the work submitted before it */
   if (!slow_push_locked(k, e)) {
      pthread_mutex_unlock(&k->lock);
      free(e);
      return false;
   }
   pthread_mutex_unlock(&k->lock);
   return true;
}

static int
fake_submit_signal(struct mali_kdev *k, int *fence_fd)
{
   pthread_mutex_lock(&k->lock);
   bool bad = k->lost || (k->fault_at && k->submits + 1 == k->fault_at);
   if (bad)
      k->lost = true;
   else
      k->submits++;
   unsigned slow = k->slow_us;
   bool queued = k->gates || k->slow_q;
   pthread_mutex_unlock(&k->lock);
   if (bad)
      return -EIO;

   int fd = eventfd((slow || queued) ? 0 : 1, EFD_CLOEXEC | EFD_NONBLOCK);
   if (fd < 0)
      return -errno;
   if (slow || queued) {
      int d = dup(fd);
      if (d >= 0 && !slow_queue(k, d, slow)) {
         close(d);
         close(fd);
         return -ENOMEM;
      } else if (d < 0) {
         int err = errno;
         close(fd);
         return -err;
      }
   }
   *fence_fd = fd;
   return 0;
}

static int
fake_fence_wait(struct mali_kdev *k, int fence_fd, int timeout_ms)
{
   /* Like kbase_fence_wait: one waiter at a time in <= 20 ms slices, so a poll that needs the lock can stall behind a blocking waiter. */
   struct pollfd pf = {fence_fd, POLLIN, 0};
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   for (;;) {
      struct timespec t1;
      clock_gettime(CLOCK_MONOTONIC, &t1);
      long long el = (t1.tv_sec - t0.tv_sec) * 1000ll + (t1.tv_nsec - t0.tv_nsec) / 1000000;
      long long left = timeout_ms < 0 ? 1000000 : timeout_ms - el;
      if (left < 0)
         left = 0;
      int slice = left > 20 ? 20 : (int)left;
      pthread_mutex_lock(&k->wait_lock);
      int r = poll(&pf, 1, slice);
      pthread_mutex_unlock(&k->wait_lock);
      if (r < 0 && errno == EINTR)
         continue;
      if (r < 0)
         return -errno;
      if (r > 0)
         return (pf.revents & POLLERR) ? -EIO : 0;
      if (timeout_ms >= 0 && left <= slice)
         return -ETIMEDOUT;
   }
}

static bool
fake_device_lost(struct mali_kdev *k)
{
   return k && k->lost;
}

/* M9: the fake GPU accepts and ignores frame command streams (nothing renders); counters are never advanced. */
static int
fake_submit_cs(struct mali_kdev *k, const uint64_t *cs, unsigned n)
{
   pthread_mutex_lock(&k->lock);
   bool lost = k->lost;
   k->cs_submits++;
   k->cs_instr += n;
   dump_kick(k, cs, n);
   if (k->cs_us && !lost)
      cs_model_kick(k, cs, n);
   pthread_mutex_unlock(&k->lock);
   return lost ? -EIO : 0;
}

static int
fake_wait_counter(struct mali_kdev *k, const volatile uint64_t *c, uint64_t target, int timeout_ms)
{
   pthread_mutex_lock(&k->lock);
   if (k->wait_fail_at && ++k->waits >= k->wait_fail_at)
      k->wait_dead = k->lost = true;   /* MALI_FAKE_WAIT_FAIL: this wait and every later one fail, like a lost device */
   if (k->wait_dead) {
      pthread_mutex_unlock(&k->lock);
      return -ETIMEDOUT;
   }
   if (k->cs_us) {
      /* MALI_FAKE_CS_US: block until the timer thread performed the adds up to target (CLOCK_MONOTONIC condvar) */
      uint64_t dl = now_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000ull;
      while (*c < target && k->pending_adds) {
         if (now_ns() >= dl) {
            pthread_mutex_unlock(&k->lock);
            return -ETIMEDOUT;
         }
         struct timespec ts = {(time_t)(dl / 1000000000ull), (long)(dl % 1000000000ull)};
         pthread_cond_timedwait(&k->cnt_cv, &k->lock, &ts);
      }
   }
   /* Nothing (left) executes: the wait stands for the GPU retiring the frames, so advance the event counter (else hw_retire spins on a
    * full in-flight list). With MALI_FAKE_CS_US this is only reached for a target no queued SYNC_ADD64 leads to. */
   if (*c < target)
      *(volatile uint64_t *)c = target;
   pthread_mutex_unlock(&k->lock);
   return 0;
}

static int
fake_heap_create(struct mali_kdev *k, uint32_t chunk, uint32_t initial, uint32_t max, struct mali_heap *out)
{
   *out = (struct mali_heap){.ctx_va = 0xf0000000ull, .first_chunk_va = 0xf1000000ull, .chunk_size = chunk};
   pthread_mutex_lock(&k->lock);
   reg_bo(k, out->ctx_va, 4096, 0, 1, NULL);
   reg_bo(k, out->first_chunk_va, chunk ? chunk : 4096, 0, 1, NULL);
   pthread_mutex_unlock(&k->lock);
   return 0;
}

static void
fake_heap_destroy(struct mali_kdev *k, struct mali_heap *heap)
{
}

/* The fake GPU counter is CLOCK_MONOTONIC_RAW in ns (ts_hz stays 0: period 1.0). */
static int
fake_gpu_timestamp(struct mali_kdev *k, uint64_t *ticks)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
   *ticks = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
   return 0;
}

const struct mali_backend_ops mali_backend_fake = {
   .name = "fake",
   .probe = fake_probe,
   .device_create = fake_device_create,
   .device_destroy = fake_device_destroy,
   .bo_alloc = fake_bo_alloc,
   .bo_import = fake_bo_import,
   .bo_free = fake_bo_free,
   .bo_cache = fake_bo_cache,
   .bo_export = fake_bo_export,
   .va_cpu = fake_va_cpu,
   .submit_signal = fake_submit_signal,
   .submit_ext_gate = fake_submit_ext_gate,
   .has_observable_imports = fake_has_observable_imports,
   .fence_wait = fake_fence_wait,
   .device_lost = fake_device_lost,
   .gpu_timestamp = fake_gpu_timestamp,
   .submit_cs = fake_submit_cs,
   .wait_counter = fake_wait_counter,
   .heap_create = fake_heap_create,
   .heap_destroy = fake_heap_destroy,
};

const struct mali_backend_ops *
mali_backend_select(void)
{
   const char *sel = getenv("MALI_BACKEND");

   if (sel != NULL && strcmp(sel, "fake") == 0)
      return &mali_backend_fake;

   return &mali_backend_kbase;
}
