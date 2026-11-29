/* SPDX-License-Identifier: MIT */
#ifndef MALI_RING_WAIT_H
#define MALI_RING_WAIT_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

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
