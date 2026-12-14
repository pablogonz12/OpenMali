/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "meta_cmd_host.h"
#include <assert.h>
#include <stdatomic.h>
#include <time.h>

static atomic_uint registry_allocs, registry_locks;
static _Thread_local bool fail_registry;

void *host_registry_realloc(void *p, size_t n)
{
   atomic_fetch_add(&registry_allocs, 1);
   return fail_registry ? NULL : realloc(p, n);
}
void *host_registry_calloc(size_t n, size_t s)
{
   atomic_fetch_add(&registry_allocs, 1);
   return fail_registry ? NULL : calloc(n, s);
}
int host_registry_lock(pthread_mutex_t *m)
{
   atomic_fetch_add(&registry_locks, 1);
   return pthread_mutex_lock(m);
}
void vk_command_buffer_set_error(struct vk_command_buffer *cmd, VkResult r)
{
   if (!cmd->error) cmd->error = r;
}
void mali_cmd_push_frame(struct mali_cmd_buffer *cmd, const struct mali_frame *f)
{
   assert(f->compute && f->profile_meta);
   cmd->pushed++;
}
void mali_cmd_push_frame_deferred(struct mali_cmd_buffer *cmd, const struct mali_frame *f)
{
   mali_cmd_push_frame(cmd, f);
}
void mali_meta_list_free(struct mali_meta_list *l)
{
   for (unsigned i = 0; i < l->n; i++) free(l->j[i].inline_data);
   free(l->j);
   memset(l, 0, sizeof *l);
}

#ifndef META_CMD_BENCH
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint allocated, released;
static _Thread_local int fail_resource;
static _Thread_local struct mali_meta_mem *seen;

static void *resource_alloc(void *user, size_t size, size_t align, uint64_t *va)
{
   (void)user;
   if (fail_resource == 2) return NULL;
   void *p;
   if (posix_memalign(&p, align, size)) return NULL;
   memset(p, 0, size);
   *va = (uintptr_t)p;
   atomic_fetch_add(&allocated, 1);
   return p;
}
static void resource_free(void *user, void *p, uint64_t va, size_t size)
{
   (void)user;
   assert((uintptr_t)p == va && size == 64);
   atomic_fetch_add(&released, 1);
   free(p);
}
static void *resource_realloc(void *p, size_t size)
{
   return fail_resource == 1 ? NULL : realloc(p, size);
}
static struct mali_meta_dev g_dev = {.alloc = resource_alloc, .free = resource_free};
static bool g_dev_set = true;
/* Verbatim mali_meta.c allocation-list growth and release, emitted by the runner. */
#define realloc resource_realloc
#include "meta_mem.inc"
#undef realloc

static int materialize(struct mali_meta_mem *m)
{
   seen = m;
   if (fail_resource == 3) return -ENOTSUP;
   uint64_t va;
   pthread_mutex_lock(&g_lock);
   void *p = mem_alloc(m, 64, 64, &va);
   pthread_mutex_unlock(&g_lock);
   return p ? 0 : -ENOMEM;
}
int mali_meta_preload(struct mali_meta_mem *m, enum mali_preload_kind kind,
                     const struct mali_preload_src *src, struct mali_draw *d)
{
   (void)kind; (void)src; (void)d;
   return materialize(m);
}
int mali_meta_materialize(const struct mali_meta_job *j, struct mali_meta_mem *m, struct mali_dispatch *d)
{
   (void)j; (void)d;
   return materialize(m);
}
static int preload(struct mali_cmd_buffer *cmd)
{
   struct mali_preload_src src = {0};
   struct mali_draw d = {0};
   return mali_meta_vk_preload(cmd, MALI_PRELOAD_COLOUR, &src, &d);
}
static struct mali_meta_list jobs(unsigned n)
{
   struct mali_meta_list l = {.j = calloc(n, sizeof *l.j), .n = n, .cap = n};
   assert(l.j);
   return l;
}
static void lifecycle(void)
{
   struct mali_cmd_buffer a = {0}, b = {0};
   host_forget(&a);
   assert(preload(&a) == 0);
   struct mali_meta_mem *ma = seen;
   assert(preload(&b) == 0 && seen != ma);
   assert(preload(&a) == 0 && seen == ma && ma->n == 2);
   host_forget(&b);
   assert(ma->n == 2 && ma->a[0].cpu && ma->a[1].cpu);
   struct mali_meta_list l = jobs(3);
   mali_meta_vk_emit(&a, &l, 0);
   assert(!l.j && !l.n && a.pushed == 3 && a.vk.error == VK_SUCCESS && ma->n == 5);
   host_forget(&a);
   host_forget(&a);
   assert(preload(&a) == 0 && seen->n == 1);
   host_forget(&a);
   assert(atomic_load(&allocated) == atomic_load(&released));
}
static void failures(void)
{
   for (int failure = 1; failure <= 3; failure++) {
      struct mali_cmd_buffer cmd = {0};
      fail_resource = failure;
      assert(preload(&cmd) == (failure == 3 ? -ENOTSUP : -ENOMEM));
      if (failure == 2) assert(seen->a && !seen->n && seen->cap);
      host_forget(&cmd);
      assert(!cmd.meta_mem.a && !cmd.meta_mem.n && !cmd.meta_mem.cap);
      struct mali_meta_list l = jobs(2);
      mali_meta_vk_emit(&cmd, &l, 0);
      assert(!l.j && !cmd.pushed);
      assert(cmd.vk.error == (failure == 3 ? VK_ERROR_FEATURE_NOT_PRESENT : VK_ERROR_OUT_OF_DEVICE_MEMORY));
      host_forget(&cmd);
      assert(!cmd.meta_mem.a && !cmd.meta_mem.n && !cmd.meta_mem.cap);
      fail_resource = 0;
      assert(preload(&cmd) == 0 && seen->n == 1);
      host_forget(&cmd);
      assert(!cmd.meta_mem.a && !cmd.meta_mem.n && !cmd.meta_mem.cap);
   }
   struct mali_cmd_buffer cmd = {0};
   struct mali_meta_list l = jobs(1);
   mali_meta_vk_emit(&cmd, &l, -ENOMEM);
   assert(cmd.vk.error == VK_ERROR_OUT_OF_HOST_MEMORY && !l.j && !cmd.pushed);
   host_forget(&cmd);
   assert(atomic_load(&allocated) == atomic_load(&released));
}
static void *independent_recording(void *unused)
{
   (void)unused;
   /* Each worker owns a separate command pool and all of its command buffers. */
   struct mali_cmd_buffer cmd[16] = {0};
   for (unsigned round = 0; round < 40; round++) {
      for (unsigned i = 0; i < 16; i++) {
         assert(preload(&cmd[i]) == 0 && seen->n == 1);
         assert(preload(&cmd[i]) == 0 && seen->n == 2);
      }
      for (unsigned i = 0; i < 16; i++) host_forget(&cmd[i]);
   }
   return NULL;
}
int main(int argc, char **argv)
{
   if (argc == 2 && !strcmp(argv[1], "--no-registry")) {
      struct mali_cmd_buffer cmd = {0};
      fail_registry = true;
      int r = preload(&cmd);
      struct mali_meta_list l = jobs(2);
      mali_meta_vk_emit(&cmd, &l, 0);
      host_forget(&cmd);
      host_forget(&cmd);
      if (r || cmd.vk.error || cmd.pushed != 2 || l.j ||
          atomic_load(&registry_allocs) || atomic_load(&registry_locks)) {
         fprintf(stderr, "bookkeeping still needs registry work: result=%d allocations=%u locks=%u\n",
                 r, atomic_load(&registry_allocs), atomic_load(&registry_locks));
         return 1;
      }
      assert(atomic_load(&allocated) == atomic_load(&released));
      puts("meta command bookkeeping: zero registry allocations/locks, first use succeeds");
      return 0;
   }
   assert(argc == 1);
   lifecycle();
   failures();
   pthread_t t[8];
   for (unsigned i = 0; i < 8; i++) assert(!pthread_create(&t[i], NULL, independent_recording, NULL));
   for (unsigned i = 0; i < 8; i++) assert(!pthread_join(t[i], NULL));
   assert(atomic_load(&allocated) == atomic_load(&released));
   printf("meta command lifecycle: pass; allocations=%u releases=%u registry_allocations=%u registry_locks=%u state_bytes=%zu\n",
          atomic_load(&allocated), atomic_load(&released), atomic_load(&registry_allocs),
          atomic_load(&registry_locks), sizeof(struct mali_meta_mem));
   return 0;
}
#else
/* Timings isolate wrapper/registry work. The same opaque no-op resource seam is
 * linked without LTO for both sources; no shader, GPU allocation or GPU work. */
__attribute__((noinline)) int
mali_meta_preload(struct mali_meta_mem *m, enum mali_preload_kind kind,
                 const struct mali_preload_src *src, struct mali_draw *d)
{
   (void)kind; (void)src; (void)d;
   __asm__ volatile("" : : "r"(m) : "memory");
   return 0;
}
int mali_meta_materialize(const struct mali_meta_job *j, struct mali_meta_mem *m, struct mali_dispatch *d)
{
   (void)j; (void)m; (void)d;
   return 0;
}
void mali_meta_mem_release(struct mali_meta_mem *m) { memset(m, 0, sizeof *m); }
static uint64_t now(void)
{
   struct timespec t;
   assert(!clock_gettime(CLOCK_MONOTONIC, &t));
   return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
int main(int argc, char **argv)
{
   assert(argc == 3);
   unsigned active = (unsigned)strtoul(argv[1], NULL, 10);
   unsigned iterations = (unsigned)strtoul(argv[2], NULL, 10);
   assert(active && iterations);
   struct mali_cmd_buffer *cmd = calloc(active, sizeof *cmd);
   assert(cmd);
   struct mali_preload_src src = {0};
   struct mali_draw d = {0};
   for (unsigned i = 0; i < active; i++)
      assert(!mali_meta_vk_preload(&cmd[i], MALI_PRELOAD_COLOUR, &src, &d));
   uint64_t start = now();
   unsigned index = 0;
   for (unsigned i = 0; i < iterations; i++) {
      assert(!mali_meta_vk_preload(&cmd[index], MALI_PRELOAD_COLOUR, &src, &d));
      if (++index == active) index = 0;
   }
   uint64_t elapsed = now() - start;
   for (unsigned i = 0; i < active; i++) host_forget(&cmd[i]);
   free(cmd);
   printf("{\"active\":%u,\"iterations\":%u,\"elapsed_ns\":%llu}\n", active, iterations, (unsigned long long)elapsed);
   return 0;
}
#endif
