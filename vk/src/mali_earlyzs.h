/* SPDX-License-Identifier: MIT */
#ifndef MALI_EARLYZS_H
#define MALI_EARLYZS_H

#include <stdbool.h>

/* Valhall DCD encodings. Adapted from the decision in pan_earlyzs.c. */
enum mali_zs_mode { MALI_ZS_EARLY = 0, MALI_ZS_WEAK = 2, MALI_ZS_LATE = 3 };
struct mali_earlyzs_input {
   bool writes_zs, discard, writes_coverage, alpha_to_coverage;
   bool early_tests, side_effects, zs_write_or_query, tests_always_pass;
};
struct mali_earlyzs_result { unsigned kill, update; };

static inline struct mali_earlyzs_result
mali_earlyzs_decide(struct mali_earlyzs_input i)
{
   bool late_update = i.writes_zs || i.alpha_to_coverage ||
      ((i.discard || i.writes_coverage || i.alpha_to_coverage) && i.zs_write_or_query);
   bool late_kill = i.writes_zs || i.side_effects;
   if (i.early_tests)
      return (struct mali_earlyzs_result){ MALI_ZS_EARLY, MALI_ZS_EARLY };
   unsigned early = i.tests_always_pass ? MALI_ZS_WEAK : MALI_ZS_EARLY;
   return (struct mali_earlyzs_result){ late_kill ? MALI_ZS_LATE : early,
                                        late_update ? MALI_ZS_LATE : early };
}
#endif
