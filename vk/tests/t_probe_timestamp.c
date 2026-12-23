/* SPDX-License-Identifier: MIT */
/* Exercise real kbase probes and calibration against the fake kernel. Supply
 * synthetic device identities and TIMEINFO samples, count calls, never gate on time. */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "kbase.h"
#include "kbase_uapi.h"
#include "mali_backend.h"

extern const struct mali_backend_ops mali_backend_kbase;
static struct stat node = {.st_mode = S_IFCHR, .st_dev = 1, .st_ino = 2, .st_rdev = 3, .st_ctim = {4, 5}};
static bool stat_fails;
static struct kb_gpu_props props = {.gpu_id = 0xb0020000, .arch_major = 11};
static unsigned major = 1, minor = 21, samples, hz = 13000000;

int __wrap_fstat(int fd, struct stat *st)
{
   if (stat_fails)
      return -1;
   *st = node;
   return 0;
}

const struct kb_gpu_props *__wrap_kb_props(const struct kb_ctx *ctx)
{
   return &props;
}

void __wrap_kb_uapi_version(const struct kb_ctx *ctx, unsigned *maj, unsigned *min)
{
   *maj = major;
   *min = minor;
}

int __real_ioctl(int fd, unsigned long req, ...);
int __wrap_ioctl(int fd, unsigned long req, ...)
{
   va_list ap;
   va_start(ap, req);
   void *arg = va_arg(ap, void *);
   va_end(ap);
   if (req != KBASE_IOCTL_GET_CPU_GPU_TIMEINFO)
      return __real_ioctl(fd, req, arg);
   union kbase_ioctl_get_cpu_gpu_timeinfo *ti = arg;
   unsigned tick = samples++ % 2;
   ti->out.sec = 1;
   ti->out.nsec = tick * 20000000;
   ti->out.timestamp = tick * (hz / 50);
   return 0;
}

static void check_probe(unsigned expected, int line)
{
   struct mali_gpu_info info = {0};
   unsigned before = samples;
   int rc = mali_backend_kbase.probe(&info);
   if (rc || info.node_rdev != (stat_fails ? 0 : node.st_rdev) ||
       info.ts_hz != hz || samples - before != expected) {
      fprintf(stderr, "FAIL probe at line %d: rc=%d, hz=%llu (want %u), samples=%u (want %u)\n",
              line, rc, (unsigned long long)info.ts_hz, hz, samples - before, expected);
      exit(1);
   }
}
#define PROBE(n) check_probe(n, __LINE__)

static void *other_thread(void *arg)
{
   PROBE(2);
   PROBE(0);
   return NULL;
}

int main(void)
{
   PROBE(2);
   PROBE(0);
   pid_t child = fork();
   if (child < 0)
      return 1;
   if (!child) {
      PROBE(2);
      PROBE(0);
      _exit(0);
   }
   int status;
   if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
      return 1;
   pthread_t worker;
   if (pthread_create(&worker, NULL, other_thread, NULL) || pthread_join(worker, NULL))
      return 1;
   PROBE(0);

   hz = 26000000;
   node.st_ino++; PROBE(2);
   node.st_dev++; PROBE(2);
   node.st_rdev++; PROBE(2);
   node.st_ctim.tv_nsec++; PROBE(2);
   props.gpu_id++; PROBE(2);
   minor = 30; PROBE(2);
   PROBE(0);

   node.st_ino++;
   hz = 0; PROBE(2);
   hz = 13000000; PROBE(2);
   PROBE(0);
   stat_fails = true; PROBE(2); PROBE(2);
   stat_fails = false; PROBE(2);
   node.st_mode = S_IFREG; PROBE(2); PROBE(2);
   node.st_mode = S_IFCHR;
   node.st_ino = 0; PROBE(2); PROBE(2);
   node.st_ino = 2;
   node.st_rdev = 0; PROBE(2); PROBE(2);
   node.st_rdev = 3;
   major = 0; PROBE(2); PROBE(2);
   major = 1;
   props.gpu_id = 0; PROBE(2); PROBE(2);
   puts("ok    per-thread timestamp calibration, identity changes, failed samples and fork");
   return 0;
}
