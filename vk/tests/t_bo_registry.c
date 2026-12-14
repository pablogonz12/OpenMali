/* SPDX-License-Identifier: MIT */
/* Include the real backend to check its private dense-registry invariants.
 * No test-only registry interface or metadata is exposed by the driver. */
#include "../src/mali_backend_kbase.c"

#include <sys/eventfd.h>

extern int kb_fake_gpu_write(uint64_t va, size_t off, const void *src, size_t len);
int __real_kb_ioctl_fd(int fd, unsigned long req, void *arg);

static unsigned failures, checks;
static uint64_t digest = 1469598103934665603ull;
static bool trace_sync;
static uint64_t sync_trace[512];
static unsigned sync_count;

#define CHECK(expr) do { \
   checks++; \
   if (!(expr)) { \
      if (failures < 10) \
         fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); \
      failures++; \
   } \
} while (0)

int __wrap_kb_ioctl_fd(int fd, unsigned long req, void *arg)
{
   if (trace_sync && _IOC_TYPE(req) == KBASE_IOCTL_TYPE && _IOC_NR(req) == 15) {
      const struct { uint64_t handle, user_addr, size; uint8_t type; } *ms = arg;
      CHECK(ms->type == 2 && sync_count < sizeof(sync_trace) / sizeof(sync_trace[0]));
      if (sync_count < sizeof(sync_trace) / sizeof(sync_trace[0]))
         sync_trace[sync_count++] = ms->handle;
   }
   return __real_kb_ioctl_fd(fd, req, arg);
}

static void hash_word(uint64_t word)
{
   digest = (digest ^ word) * 1099511628211ull;
}

static unsigned random_u32(unsigned *state)
{
   *state ^= *state << 13;
   *state ^= *state >> 17;
   *state ^= *state << 5;
   return *state;
}

/* The old removal rule, kept as an independent ordering oracle. */
static void reference_remove(struct kb_bo **ref, unsigned *n, struct kb_bo *bo)
{
   for (unsigned i = 0; i < *n; i++) {
      if (ref[i] == bo) {
         ref[i] = ref[--*n];
         return;
      }
   }
   CHECK(false);
}

static void check_registry(struct mali_kdev *k, struct kb_bo **ref, unsigned n)
{
   CHECK(k->nbos == n);
   for (unsigned i = 0; i < n; i++) {
      CHECK(k->bos[i] == ref[i]);
      CHECK(((struct mali_kbo *)ref[i])->registry_index == i);
      hash_word(ref[i]->gpu_va);
   }
   for (unsigned i = 0; i < k->npool; i++)
      CHECK(((struct mali_kbo *)k->pool[i].bo)->registry_index == UINT_MAX);
}

static void test_registry(void)
{
   enum { N = 513 };
   struct mali_kdev k = {0};
   struct kb_bo *records[N], *ref[N];
   bool live[N] = {0};
   unsigned n = 0;
   CHECK(pthread_mutex_init(&k.bo_lock, NULL) == 0);
   for (unsigned i = 0; i < N; i++) {
      records[i] = bo_record_alloc();
      if (!records[i])
         abort();
      records[i]->gpu_va = i + 1;
   }

   /* Reallocate the pointer array several times, then remove the first, last,
    * middle and permuted entries. The metadata must survive pointer-array
    * relocation, and a moved tail must be removable using its new position. */
   unsigned rng = 0x7d3129abu;
   for (unsigned mode = 0; mode < 4; mode++) {
      for (unsigned i = 0; i < N; i++) {
         CHECK(track_bo(&k, records[i], true));
         ref[n++] = records[i];
         check_registry(&k, ref, n);
      }
      while (n) {
         unsigned index = mode == 0 ? 0 : mode == 1 ? n - 1 :
                          mode == 2 ? n / 2 : random_u32(&rng) % n;
         struct kb_bo *bo = ref[index];
         CHECK(track_bo(&k, bo, false));
         reference_remove(ref, &n, bo);
         CHECK(((struct mali_kbo *)bo)->registry_index == UINT_MAX);
         check_registry(&k, ref, n);
      }
   }

   /* Re-register records repeatedly at new positions, as pool reuse does. */
   for (unsigned step = 0; step < 12000; step++) {
      unsigned id = random_u32(&rng) % N;
      if (live[id]) {
         CHECK(track_bo(&k, records[id], false));
         reference_remove(ref, &n, records[id]);
         CHECK(((struct mali_kbo *)records[id])->registry_index == UINT_MAX);
      } else {
         CHECK(track_bo(&k, records[id], true));
         ref[n++] = records[id];
      }
      live[id] = !live[id];
      CHECK(records[id]->gpu_va == id + 1);
      check_registry(&k, ref, n);
   }
   while (n) {
      struct kb_bo *bo = ref[n - 1];
      CHECK(track_bo(&k, bo, false));
      reference_remove(ref, &n, bo);
   }
   check_registry(&k, ref, 0);
   for (unsigned i = 0; i < N; i++)
      free(records[i]);
   free(k.bos);
   pthread_mutex_destroy(&k.bo_lock);
}

static bool backend_alloc(struct mali_kdev *k, unsigned kind, struct mali_bo *out)
{
   const struct mali_backend_ops *b = &mali_backend_kbase;
   static const uint32_t flags[] = {
      MALI_BO_COH, MALI_BO_HOSTLAZY | MALI_BO_CACHED,
      MALI_BO_EXPORT | MALI_BO_CACHED, 0, MALI_BO_EVENT, MALI_BO_EXEC,
   };
   if (kind == 3) {
      int fd = kb_dmaheap_alloc(KB_HEAP_SYSTEM, 4096);
      CHECK(fd >= 0);
      if (fd < 0)
         return false;
      int r = b->bo_import(k, fd, 4096, 0, out);
      close(fd);
      CHECK(r == 0);
      return r == 0;
   }
   int r = b->bo_alloc(k, 4096, flags[kind], out);
   CHECK(r == 0);
   return r == 0;
}

static void check_backend_sync(struct mali_kdev *k, struct kb_bo **ref, unsigned n,
                               unsigned epoch, int fence)
{
   const struct mali_backend_ops *b = &mali_backend_kbase;
   /* Every live BO is observable. A missing registry entry leaves stale bytes
    * in the fake kernel's CPU view; exact ioctl order also checks the swap rule. */
   for (unsigned i = 0; i < n; i++) {
      struct mali_bo view = {.priv = ref[i], .cpu = ref[i]->cpu, .gpu_va = ref[i]->gpu_va,
                             .size = ref[i]->size};
      CHECK(b->bo_host_touch(k, &view) == 0);
      uint32_t value = (uint32_t)ref[i]->gpu_va ^ (epoch * 0x1020304u);
      *(uint32_t *)ref[i]->cpu = ~value;
      CHECK(kb_fake_gpu_write(ref[i]->gpu_va, 0, &value, sizeof(value)) == 0);
      b->bo_wrote(k, &view);
   }
   sync_count = 0;
   trace_sync = true;
   CHECK(b->fence_wait(k, fence, 10) == 0);
   trace_sync = false;
   CHECK(sync_count == n);
   for (unsigned i = 0; i < n; i++) {
      CHECK(sync_trace[i] == ref[i]->gpu_va);
      uint32_t value = (uint32_t)ref[i]->gpu_va ^ (epoch * 0x1020304u);
      CHECK(*(uint32_t *)ref[i]->cpu == value);
      hash_word(sync_trace[i]);
      hash_word(*(uint32_t *)ref[i]->cpu);
   }
}

static void test_backend(void)
{
   enum { N = 144 };
   const struct mali_backend_ops *b = &mali_backend_kbase;
   unsigned arch = (unsigned)strtoul(getenv("KB_FAKE_ARCH"), NULL, 10);
   struct mali_gpu_info gpu = {.arch_major = arch, .uapi_major = 1,
                              .uapi_minor = arch >= 13 ? 30 : 21, .core_count = 2};
   struct mali_kdev *k = NULL;
   struct mali_bo bos[N] = {0};
   struct kb_bo *ref[N];
   unsigned order[N], n = 0, rng = 0xacaad37bu;
   int r = b->device_create(&gpu, &k);
   CHECK(r == 0);
   if (r)
      return;
   int fence = eventfd(1, EFD_CLOEXEC);
   CHECK(fence >= 0);
   if (fence < 0)
      abort();
   for (unsigned i = 0; i < N; i++) {
      if (!backend_alloc(k, i % 6, &bos[i]))
         abort();
      ref[n++] = bos[i].priv;
      order[i] = i;
   }
   check_registry(k, ref, n);
   check_backend_sync(k, ref, n, 1, fence);
   for (unsigned i = N - 1; i; i--) {
      unsigned j = random_u32(&rng) % (i + 1), tmp = order[i];
      order[i] = order[j];
      order[j] = tmp;
   }
   for (unsigned i = 0; i < N / 2; i++) {
      unsigned id = order[i];
      reference_remove(ref, &n, bos[id].priv);
      b->bo_free(k, &bos[id]);
      CHECK(bos[id].priv == NULL);
      check_registry(k, ref, n);
   }
   check_backend_sync(k, ref, n, 2, fence);
   for (unsigned i = 0; i < N / 2; i++) {
      unsigned id = order[i];
      if (!backend_alloc(k, id % 6, &bos[id]))
         abort();
      ref[n++] = bos[id].priv;
      check_registry(k, ref, n);
   }
   check_backend_sync(k, ref, n, 3, fence);
   for (unsigned i = 0; i < N; i++) {
      unsigned id = order[i];
      reference_remove(ref, &n, bos[id].priv);
      b->bo_free(k, &bos[id]);
      check_registry(k, ref, n);
   }
   check_backend_sync(k, ref, n, 4, fence);
   CHECK(k->npool > 0);
   CHECK(b->bo_pool_purge(k, (size_t)-1) > 0);
   CHECK(k->npool == 0);
   close(fence);
   b->device_destroy(k);
}

int main(int argc, char **argv)
{
   if (!getenv("KB_FAKE_ARCH"))
      setenv("KB_FAKE_ARCH", "11", 1);
   setenv("MALI_BO_POOL_MB", "8", 1);
   setenv("MALI_BO_COHERENT_LOCAL", "1", 1);
   setenv("MALI_INT_NOCOH", "0", 1);
   test_registry();
   if (!(argc == 2 && !strcmp(argv[1], "--registry-only")))
      test_backend();
   printf("{\"test\":\"t_bo_registry\",\"checks\":%u,\"failed\":%u,"
          "\"digest\":\"%016llx\"}\n", checks, failures, (unsigned long long)digest);
   return failures != 0;
}
