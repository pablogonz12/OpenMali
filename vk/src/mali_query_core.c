/* SPDX-License-Identifier: MIT */
/* M13 query pool core, see mali_query_core.h. */
#include <errno.h>
#include <string.h>

#include "mali_query_core.h"

static int
range_ok(const struct mali_qpool *p, uint32_t first, uint32_t count)
{
   return first <= p->count && count <= p->count - first;
}

int
mali_qpool_host_reset(const struct mali_qpool *p, uint32_t first, uint32_t count)
{
   if (!range_ok(p, first, count))
      return -EINVAL;
   memset((uint8_t *)p->cpu + (uint64_t)first * MALI_QUERY_ENTRY, 0, mali_qpool_size(count));
   return 0;
}

static const uint32_t *
query_entry(const struct mali_qpool *p, uint32_t q)
{
   return (const uint32_t *)((const uint8_t *)p->cpu + (uint64_t)q * MALI_QUERY_ENTRY);
}

static inline void
copy_value(uint8_t *o, const uint32_t *e, unsigned es)
{
   if (es == 8) {
      memcpy(o, e + 2, 8);
   } else {
      uint32_t v = e[3] ? 0xffffffffu : e[2];
      memcpy(o, &v, 4);
   }
}

/* Specialize the common ready prefix by result width. Stop on the first
 * gap and leave partial results and waiting to the general path. */
static inline uint32_t
copy_ready(const struct mali_qpool *p, uint32_t first, uint32_t count, uint8_t *data,
           uint64_t stride, uint32_t flags, unsigned es)
{
   const uint64_t one = 1;
   for (uint32_t i = 0; i < count; i++) {
      const uint32_t *e = query_entry(p, first + i);
      if (!__atomic_load_n(e, __ATOMIC_ACQUIRE))
         return i;
      uint8_t *o = data + i * stride;
      copy_value(o, e, es);
      if (flags & MALI_QF_AVAIL)
         memcpy(o + es, &one, es);
   }
   return count;
}

static inline int
read_results(const struct mali_qpool *p, uint32_t first, uint32_t count, size_t data_size, void *data, uint64_t stride, uint32_t flags,
             uint32_t *blocked)
{
   bool is64 = flags & MALI_QF_64BIT;
   uint32_t es = is64 ? 8 : 4, elem = es * ((flags & MALI_QF_AVAIL) ? 2 : 1);
   if (!range_ok(p, first, count) || (count > 1 && (stride < elem || (stride & (es - 1)))))
      return -EINVAL;
   if (count && (uint64_t)(count - 1) * stride + elem > data_size)
      return -EINVAL;
   uint32_t i = is64 ? copy_ready(p, first, count, data, stride, flags, 8)
                     : copy_ready(p, first, count, data, stride, flags, 4);
   if (blocked && i < count) {
      *blocked = i;
      return 1;
   }

   int ret = 0;
   for (; i < count; i++) {
      const uint32_t *e = query_entry(p, first + i);
      uint32_t avail = __atomic_load_n(&e[0], __ATOMIC_ACQUIRE);
      if (!avail) {
         /* WAIT requires availability even with PARTIAL. */
         if (!(flags & MALI_QF_PARTIAL) || (flags & MALI_QF_WAIT))
            ret = 1;
      }
      uint8_t *o = (uint8_t *)data + i * stride;
      if (avail || (flags & MALI_QF_PARTIAL))
         copy_value(o, e, es);
      if (flags & MALI_QF_AVAIL) {
         uint64_t a = avail ? 1 : 0;
         memcpy(o + es, &a, es);   /* little endian: low word first, high word 0 */
      }
   }
   return ret;
}

int
mali_qpool_get_results(const struct mali_qpool *p, uint32_t first, uint32_t count, size_t data_size, void *data, uint64_t stride, uint32_t flags)
{
   return read_results(p, first, count, data_size, data, stride, flags, NULL);
}

int
mali_qpool_get_results_wait(const struct mali_qpool *p, uint32_t first, uint32_t count, size_t data_size, void *data, uint64_t stride, uint32_t flags,
                            int (*poll)(void *), void *user)
{
   if (!(flags & MALI_QF_WAIT) || !poll)
      return mali_qpool_get_results(p, first, count, data_size, data, stride, flags);

   /* Once blocked, probe only availability and remember the first missing
    * entry. The final normal read rechecks the entire range (including any
    * entry reset while waiting) and publishes all results with acquire loads. */
   uint32_t cursor = 0;
   int r = read_results(p, first, count, data_size, data, stride, flags, &cursor);
   while (r == 1) {
      int pr = poll(user);
      if (pr) {
         if (pr == MALI_QWAIT_TIMEOUT) {
            /* VK_NOT_READY still reports available values and availability.
             * Also catch completion on the deadline. Never reread after loss. */
            r = mali_qpool_get_results(p, first, count, data_size, data, stride, flags);
            if (!r)
               return 0;
         }
         return pr;
      }
      while (cursor < count && __atomic_load_n(query_entry(p, first + cursor), __ATOMIC_ACQUIRE))
         cursor++;
      if (cursor == count)
         r = read_results(p, first, count, data_size, data, stride, flags, &cursor);
   }
   return r;
}

int
mali_qpool_plan_reset(struct mali_meta_list *l, const struct mali_qpool *p, uint32_t first, uint32_t count)
{
   if (!range_ok(p, first, count))
      return -EINVAL;
   struct mali_meta_surf s = { p->va, mali_qpool_size(p->count), (uint64_t)first * MALI_QUERY_ENTRY, 0, 0 };
   return mali_meta_plan_fill(l, &s, mali_qpool_size(count), 0);
}

int
mali_qpool_plan_copy(struct mali_meta_list *l, const struct mali_qpool *p, const struct mali_meta_surf *dst, uint32_t first, uint32_t count,
                     uint64_t dst_off, uint64_t stride, uint32_t flags)
{
   if (!range_ok(p, first, count))
      return -EINVAL;
   struct mali_meta_surf s = { p->va, mali_qpool_size(p->count), 0, 0, 0 };
   return mali_meta_plan_qcopy(l, &s, dst, first, count, dst_off, stride, flags);
}

struct mali_op
mali_qpool_op_timestamp(const struct mali_qpool *p, uint32_t q)
{
   return (struct mali_op){ MALI_OP_TIMESTAMP, mali_qpool_value_va(p, q), mali_qpool_entry_va(p, q), 1 };
}

struct mali_op
mali_qpool_op_end(const struct mali_qpool *p, uint32_t q)
{
   return (struct mali_op){ MALI_OP_AVAIL, mali_qpool_entry_va(p, q), 0, 1 };
}
