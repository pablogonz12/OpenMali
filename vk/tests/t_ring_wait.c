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
   struct mali_gate_budget b = {.start_ms = 0};
   ok &= !mali_gate_budget_expired(&b, 9999, 10000, 0, 1);
   ok &= !mali_gate_budget_expired(&b, 30000, 10000, 0, 1);
   /* The gate opens just before the old deadline: a complete new budget. */
   ok &= !mali_gate_budget_expired(&b, 39999, 10000, 1, 1);
   ok &= !mali_gate_budget_expired(&b, 49998, 10000, 1, 1);
   ok &= mali_gate_budget_expired(&b, 49999, 10000, 1, 1);
   /* A later gate, including one seen only after it opened, restarts it. */
   ok &= !mali_gate_budget_expired(&b, 50000, 10000, 2, 2);
   ok &= !mali_gate_budget_expired(&b, 59999, 10000, 2, 2);
   ok &= mali_gate_budget_expired(&b, 60000, 10000, 2, 2);
   printf("{\"test\":\"ring_wait_decision\",\"pass\":%s}\n", ok ? "true" : "false");
   return ok ? 0 : 1;
}
