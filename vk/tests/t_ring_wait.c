/* SPDX-License-Identifier: MIT */
/* The fake kernel retires ring kicks immediately, so test the timeout policy
 * separately; this does not model GPU ring saturation or a real fault. */
#include <stdio.h>
#include "mali_ring_wait.h"

int main(void)
{
   bool ok = true;
   ok &= mali_ring_wait_decide(false, false, false, 0, 1) == -EAGAIN;
   ok &= mali_ring_wait_decide(false, false, true, 0, 1) == -EAGAIN;
   ok &= mali_ring_wait_decide(false, true, true, 0, 1) == 0;
   ok &= mali_ring_wait_decide(false, false, true, 1, 1) == -ETIMEDOUT;
   ok &= mali_ring_wait_decide(false, true, true, 1, 1) == 0;
   ok &= mali_ring_wait_decide(true, false, true, 0, 1) == -EIO;
   ok &= mali_ring_wait_decide(true, true, false, 0, 1) == -EIO;
   printf("{\"test\":\"ring_wait_decision\",\"pass\":%s}\n", ok ? "true" : "false");
   return ok ? 0 : 1;
}
