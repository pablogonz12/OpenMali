/* SPDX-License-Identifier: MIT */
#ifndef MALI_EARLYZS_H
#define MALI_EARLYZS_H

#include <stdbool.h>

/* Valhall DCD encodings. */
enum mali_zs_mode { MALI_ZS_EARLY = 0, MALI_ZS_WEAK = 2, MALI_ZS_LATE = 3 };
struct mali_earlyzs_input {
   bool writes_zs, discard, writes_coverage, alpha_to_coverage;
   bool early_tests, side_effects, zs_write_or_query, tests_always_pass;
};
struct mali_earlyzs_result { unsigned kill, update; };

static inline struct mali_earlyzs_result
mali_earlyzs_decide(struct mali_earlyzs_input i)
{
   /* Explicit early tests take priority over every shader coverage change. */
   if (i.early_tests)
      return (struct mali_earlyzs_result){ MALI_ZS_EARLY, MALI_ZS_EARLY };
   struct mali_earlyzs_result result;
   result.kill = i.tests_always_pass ? MALI_ZS_WEAK : MALI_ZS_EARLY;
   result.update = MALI_ZS_EARLY;
   /* A fragment-written test value must be available before either action. */
   if (i.writes_zs)
      result.kill = result.update = MALI_ZS_LATE;
   /* Global stores must execute even on fragments that fail the tests. */
   if (i.side_effects)
      result.kill = MALI_ZS_LATE;
   /* Coverage can change the set of samples written or counted. Alpha to
    * coverage also requires a late update on Valhall without such writes. */
   if (i.alpha_to_coverage ||
       (i.zs_write_or_query && (i.discard || i.writes_coverage)))
      result.update = MALI_ZS_LATE;
   return result;
}
#endif
