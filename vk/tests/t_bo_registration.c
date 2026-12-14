/* SPDX-License-Identifier: MIT */
/* A BO must join the real kbase backend's cache-sync registry before it is
 * returned to its caller. Exercise registry allocation failures through the
 * public backend operations, with libkbase's fake kernel (no GPU execution).
 * Linker wrapping keeps allocation failure injection out of production code. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kbase.h"
#include "mali_backend.h"

extern unsigned kb_fake_mem_alloc_count(void), kb_fake_mem_free_count(void);
extern unsigned kb_fake_memsync_count(uint64_t va);
extern int kb_fake_gpu_write(uint64_t va, size_t off, const void *src, size_t len);
void *__real_realloc(void *ptr, size_t size);

static bool fail_next_realloc;
static unsigned injected, failures;
static size_t released_bytes;
static unsigned release_calls;

void *__wrap_realloc(void *ptr, size_t size)
{
   if (fail_next_realloc) {
      fail_next_realloc = false;
      injected++;
      errno = ENOMEM;
      return NULL;
   }
   return __real_realloc(ptr, size);
}

#define CHECK(expr) do { \
   if (!(expr)) { \
      fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); \
      failures++; \
   } \
} while (0)

static void release_cb(void *data, size_t size)
{
   (void)data;
   release_calls++;
   released_bytes += size;
}

static int open_fds(void)
{
   DIR *dir = opendir("/proc/self/fd");
   if (!dir)
      return -1;
   int n = 0;
   struct dirent *entry;
   while ((entry = readdir(dir)))
      if (entry->d_name[0] != '.')
         n++;
   closedir(dir);
   return n;
}

/* The fake kernel holds a separate GPU shadow until a device-to-CPU MEM_SYNC.
 * Checking the bytes catches a successful allocation omitted from the registry;
 * counting an ioctl alone would not establish even this host-model visibility. */
static void check_sync(struct mali_kdev *k, struct mali_bo *bo, int fence)
{
   const struct mali_backend_ops *b = &mali_backend_kbase;
   uint32_t expected = 0x1234abcd;
   *(uint32_t *)bo->cpu = 0;
   CHECK(b->bo_host_touch(k, bo) == 0);
   CHECK(kb_fake_gpu_write(bo->gpu_va, 0, &expected, sizeof expected) == 0);
   b->bo_wrote(k, bo);
   unsigned before = kb_fake_memsync_count(bo->gpu_va);
   CHECK(b->fence_wait(k, fence, 10) == 0);
   CHECK(kb_fake_memsync_count(bo->gpu_va) > before);
   CHECK(*(uint32_t *)bo->cpu == expected);
}

struct test_case {
   const char *name;
   uint32_t flags;
   unsigned survivors;
   bool pooled, imported;
};

static int run_case(const struct test_case *test)
{
   const struct mali_backend_ops *b = &mali_backend_kbase;
   const unsigned arch = (unsigned)strtoul(getenv("KB_FAKE_ARCH"), NULL, 10);
   struct mali_gpu_info gpu = {.arch_major = arch, .uapi_major = 1,
                              .uapi_minor = arch >= 13 ? 30 : 21, .core_count = 2};
   struct mali_kdev *k = NULL;
   struct mali_bo live[64] = {0};
   const size_t size = 8192;
   int fd_before = open_fds();
   CHECK(fd_before >= 0);
   int r = b->device_create(&gpu, &k);
   CHECK(r == 0);
   if (r)
      fprintf(stderr, "device_create returned %d: %s\n", r, kb_last_error());
   if (!k)
      return 1;
   b->bo_pool_watch(k, release_cb, NULL);

   if (test->pooled) {
      struct mali_bo cached = {0};
      CHECK(b->bo_alloc(k, size, test->flags, &cached) == 0);
      if (!cached.priv)
         return 1;
      b->bo_free(k, &cached);
      CHECK(cached.pooled);
   }
   for (unsigned i = 0; i < test->survivors; i++) {
      CHECK(b->bo_alloc(k, 4096, MALI_BO_COH, &live[i]) == 0);
      if (!live[i].priv)
         return 1;
      *(uint32_t *)live[i].cpu = 0x1000 + i;
   }

   int imported_fd = test->imported ? kb_dmaheap_alloc(KB_HEAP_SYSTEM, size) : -1;
   CHECK(!test->imported || imported_fd >= 0);
   unsigned alloc_before = kb_fake_mem_alloc_count();
   unsigned free_before = kb_fake_mem_free_count();
   int operation_fds = open_fds();
   struct mali_bo out = {.dmabuf_fd = -1};
   fail_next_realloc = true;
   r = test->imported ? b->bo_import(k, imported_fd, size, 0, &out) :
                       b->bo_alloc(k, size, test->flags, &out);
   CHECK(injected == 1 && !fail_next_realloc);
   fail_next_realloc = false;
   CHECK(r == -ENOMEM);
   CHECK(!out.priv && !out.cpu && !out.gpu_va && !out.size && out.dmabuf_fd == -1);
   CHECK(kb_fake_mem_free_count() == free_before + 1);
   CHECK(open_fds() == operation_fds);
   CHECK(kb_fake_mem_alloc_count() == alloc_before +
         (!test->pooled && !test->imported && !(test->flags & MALI_BO_EXPORT)));
   if (test->imported)
      CHECK(fcntl(imported_fd, F_GETFD) >= 0);
   if (test->pooled) {
      CHECK(release_calls == 1 && released_bytes == size);
      CHECK(b->bo_pool_purge(k, (size_t)-1) == 0);
      CHECK(release_calls == 1 && released_bytes == size);
   }

   /* Permit the unpatched baseline to finish without dereferencing an import
    * that already failed. A false-success allocation still belongs to us. */
   if (!r)
      b->bo_free(k, &out);
   for (unsigned i = 0; i < test->survivors; i++)
      CHECK(*(uint32_t *)live[i].cpu == 0x1000 + i);

   struct mali_bo retry = {.dmabuf_fd = -1};
   r = test->imported ? b->bo_import(k, imported_fd, size, 0, &retry) :
                       b->bo_alloc(k, size, test->flags, &retry);
   CHECK(r == 0 && retry.priv);
   int fence = eventfd(1, EFD_CLOEXEC);
   CHECK(fence >= 0);
   if (!r && fence >= 0) {
      check_sync(k, &retry, fence);
      if (test->survivors) {
         check_sync(k, &live[0], fence);
         check_sync(k, &live[test->survivors - 1], fence);
      }
   }
   if (test->pooled)
      CHECK(release_calls == 1 && released_bytes == size);
   if (fence >= 0)
      close(fence);
   if (!r)
      b->bo_free(k, &retry);
   for (unsigned i = 0; i < test->survivors; i++)
      b->bo_free(k, &live[i]);
   if (imported_fd >= 0)
      close(imported_fd);
   b->device_destroy(k);
   CHECK(open_fds() == fd_before);
   return failures != 0;
}

int main(void)
{
   if (!getenv("KB_FAKE_ARCH"))
      setenv("KB_FAKE_ARCH", "11", 1);
   setenv("MALI_BO_POOL_MB", "8", 1);
   setenv("MALI_BO_COHERENT_LOCAL", "1", 1);
   setenv("MALI_INT_NOCOH", "0", 1);
   const struct test_case cases[] = {
      {"initial native", 0, 0, false, false},
      {"initial cached", MALI_BO_CACHED, 0, false, false},
      {"initial host-lazy", MALI_BO_HOSTLAZY, 0, false, false},
      {"initial event", MALI_BO_EVENT, 0, false, false},
      {"initial executable", MALI_BO_EXEC, 0, false, false},
      {"initial export", MALI_BO_EXPORT, 0, false, false},
      {"initial cached export", MALI_BO_EXPORT | MALI_BO_CACHED, 0, false, false},
      {"registry growth", MALI_BO_CACHED, 64, false, false},
      {"pooled registry growth", MALI_BO_HOSTLAZY | MALI_BO_CACHED, 64, true, false},
      {"initial import", 0, 0, false, true},
      {"import registry growth", 0, 64, false, true},
   };
   unsigned failed = 0;
   for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
      /* Each fixture gets independent fake-kernel region and queue tables. */
      fflush(NULL);
      pid_t child = fork();
      if (child == 0)
         return run_case(&cases[i]);
      if (child < 0)
         return 1;
      int status;
      pid_t waited;
      do waited = waitpid(child, &status, 0); while (waited < 0 && errno == EINTR);
      bool pass = waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
      printf("%s bo registration: %s\n", pass ? "ok" : "FAIL", cases[i].name);
      failed += !pass;
   }
   printf("{\"test\":\"t_bo_registration\",\"failed\":%u}\n", failed);
   return failed != 0;
}
