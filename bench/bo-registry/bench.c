/* SPDX-License-Identifier: MIT */
/* Host-only registry microbenchmark. Full production backend, no kernel calls
 * in timed regions. track_before.h is the exact previous track_bo body. */
#include "mali_backend_kbase.c"
#include "track_before.h"
#include <sched.h>

__attribute__((noinline)) static void before_remove(struct mali_kdev *k, struct kb_bo *bo)
{
   (void)before_track_bo(k, bo, false);
}

__attribute__((noinline)) static void after_remove(struct mali_kdev *k, struct kb_bo *bo)
{
   (void)track_bo(k, bo, false);
}

static uint64_t now_ns(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC_RAW, &t);
   return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}

static unsigned random_u32(unsigned *state)
{
   *state ^= *state << 13;
   *state ^= *state >> 17;
   *state ^= *state << 5;
   return *state;
}

static double run(struct mali_kdev *k, struct mali_kbo *records, const unsigned *order,
                  unsigned n, unsigned repetitions, bool indexed, bool front)
{
   uint64_t total = 0;
   void (*remove_bo)(struct mali_kdev *, struct kb_bo *) = indexed ? after_remove : before_remove;
   for (unsigned r = 0; r < repetitions; r++) {
      k->nbos = n;
      for (unsigned i = 0; i < n; i++) {
         k->bos[i] = &records[i].kb;
         records[i].registry_index = i;
      }
      uint64_t start = now_ns();
      if (front) {
         for (unsigned i = 0; i < n; i++)
            remove_bo(k, k->bos[0]);
      } else {
         for (unsigned i = 0; i < n; i++)
            remove_bo(k, &records[order[i]].kb);
      }
      total += now_ns() - start;
      if (k->nbos)
         abort();
   }
   return (double)total / ((uint64_t)n * repetitions);
}

static uint64_t comparisons(unsigned n, const unsigned *order, bool front)
{
   unsigned *ids = malloc(n * sizeof(*ids));
   uint64_t total = 0;
   unsigned left = n;
   for (unsigned i = 0; i < n; i++)
      ids[i] = i;
   for (unsigned j = 0; j < n; j++) {
      unsigned id = front ? ids[0] : order[j];
      for (unsigned i = 0; i < left; i++) {
         total++;
         if (ids[i] == id) {
            ids[i] = ids[--left];
            break;
         }
      }
   }
   free(ids);
   return total;
}

int main(void)
{
   cpu_set_t allowed, pinned;
   CPU_ZERO(&allowed);
   if (sched_getaffinity(0, sizeof(allowed), &allowed))
      return 1;
   int cpu;
   for (cpu = 0; cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &allowed); cpu++) {}
   CPU_ZERO(&pinned);
   CPU_SET(cpu, &pinned);
   if (sched_setaffinity(0, sizeof(pinned), &pinned))
      return 1;
   printf("{\"cpu\":%d,\"kb_bo_bytes\":%zu,\"record_bytes\":%zu,\"compiler\":\"%s\"}\n",
          cpu, sizeof(struct kb_bo), sizeof(struct mali_kbo), __VERSION__);
   const struct { unsigned n, mode; } cases[] = {
      {8, 2}, {64, 3}, {512, 3}, {4096, 0}, {4096, 3},
   };
   const char *names[] = {"front", "reverse", "forward", "permuted"};
   for (unsigned s = 0; s < sizeof(cases) / sizeof(cases[0]); s++) {
      unsigned n = cases[s].n, mode = cases[s].mode, repetitions = 200000 / n;
      struct mali_kbo *records = calloc(n, sizeof(*records));
      struct mali_kdev k = {.capbos = n, .bos = malloc(n * sizeof(*k.bos))};
      unsigned *order = malloc(n * sizeof(*order));
      if (!records || !k.bos || !order)
         return 1;
      pthread_mutex_init(&k.bo_lock, NULL);
      {
         unsigned rng = 0x7d3129abu;
         for (unsigned i = 0; i < n; i++)
            order[i] = mode == 1 ? n - 1 - i : i;
         if (mode == 3) {
            for (unsigned i = n - 1; i; i--) {
               unsigned j = random_u32(&rng) % (i + 1), tmp = order[i];
               order[i] = order[j];
               order[j] = tmp;
            }
         }
         uint64_t visits = comparisons(n, order, mode == 0);
         (void)run(&k, records, order, n, repetitions / 10 + 1, false, mode == 0);
         (void)run(&k, records, order, n, repetitions / 10 + 1, true, mode == 0);
         for (unsigned pair = 0; pair < 11; pair++) {
            double ns[2];
            for (unsigned turn = 0; turn < 2; turn++) {
               unsigned indexed = (pair + turn) & 1;
               ns[indexed] = run(&k, records, order, n, repetitions, indexed, mode == 0);
            }
            printf("{\"n\":%u,\"order\":\"%s\",\"pair\":%u,\"repetitions\":%u,"
                   "\"before_ns\":%.6f,\"after_ns\":%.6f,\"old_comparisons\":%llu}\n",
                   n, names[mode], pair, repetitions, ns[0], ns[1], (unsigned long long)visits);
         }
      }
      pthread_mutex_destroy(&k.bo_lock);
      free(order);
      free(k.bos);
      free(records);
   }
   return 0;
}
