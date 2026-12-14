/* SPDX-License-Identifier: MIT */
#ifndef MALI_RING_WAIT_H
#define MALI_RING_WAIT_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

struct mali_gate_budget {
   uint64_t start_ms;
   uint64_t completed;
   uint64_t target;
};

/* Reset while blocked, and once more when an opening is observed. This gives
 * the queue a full runnable budget even if the gate opened between polls. */
static inline bool
mali_gate_budget_expired(struct mali_gate_budget *b, uint64_t now_ms, uint64_t limit_ms,
                         uint64_t completed, uint64_t target)
{
   if (completed < target || completed != b->completed || target != b->target) {
      b->start_ms = now_ms;
      b->completed = completed;
      b->target = target;
      return false;
   }
   return now_ms - b->start_ms >= limit_ms;
}

/* -EAGAIN means keep polling; a fault always wins over space or a gate. */
static inline int
mali_ring_wait_decide(bool faulted, bool space, bool expired, uint64_t completed, uint64_t target)
{
   if (faulted)
      return -EIO;
   if (space)
      return 0;
   if (expired && completed >= target)
      return -ETIMEDOUT;
   return -EAGAIN;
}
#endif
