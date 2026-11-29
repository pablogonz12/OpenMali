/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include "../src/mali_earlyzs.h"

int main(void)
{
   const struct {
      struct mali_earlyzs_input in;
      unsigned kill, update;
   } cases[] = {
      {{0}, 0, 0},
      {{.tests_always_pass = true}, 2, 0},
      {{.tests_always_pass = true, .discard = true, .zs_write_or_query = true}, 2, 3},
      {{.discard = true}, 0, 0},
      {{.discard = true, .zs_write_or_query = true}, 0, 3},
      {{.writes_coverage = true, .zs_write_or_query = true}, 0, 3},
      {{.alpha_to_coverage = true}, 0, 3},
      {{.writes_zs = true}, 3, 3},
      {{.side_effects = true}, 3, 0},
      {{.writes_zs = true, .discard = true, .early_tests = true}, 0, 0},
      {{.alpha_to_coverage = true, .early_tests = true, .tests_always_pass = true}, 0, 0},
   };
   for (unsigned n = 0; n < sizeof cases / sizeof cases[0]; n++) {
      struct mali_earlyzs_result r = mali_earlyzs_decide(cases[n].in);
      assert(r.kill == cases[n].kill && r.update == cases[n].update);
   }
   return 0;
}
