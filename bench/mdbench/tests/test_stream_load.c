// SPDX-License-Identifier: MIT
/* Exercise the real CLI and load planner without opening a Vulkan loader or device. */
#define main mdbench_application_main
#include "../src/mdbench.c"
#undef main

int main(void)
{
   struct {
      char *scene, *stream;
      double scale;
      int uploads, capped;
   } cases[] = {
      {"mixed", NULL, 1, 0, 0}, {"mixed", "0", 1, 0, 0},
      {"mixed", "1", 1, 1, 0}, {"mixed", "6", 2, 8, 4},
      {"cube", "2", 1, 2, 0}, {"stream", NULL, 1, 1, 0},
      {"stream:2", NULL, 2, 4, 0}, {"stream", "0", 1, 0, 0},
   };
   for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      char *argv[] = {"mdbench", "--scene", cases[i].scene, "--stream", cases[i].stream, NULL};
      O.stream = -1;  /* original parse default; each row represents a fresh invocation */
      parse_args(cases[i].stream ? 5 : 3, argv);
      int capped = 0;
      Load load = make_load(cases[i].scale, 1, &capped);
      if (load.stream != cases[i].uploads || (capped & 4) != cases[i].capped) {
         fprintf(stderr, "%s (--stream %s, scale %.1f): expected %d uploads/cap %d, got %d/%d\n",
                 cases[i].scene, cases[i].stream ? cases[i].stream : "unset", cases[i].scale,
                 cases[i].uploads, cases[i].capped, load.stream, capped & 4);
         return 1;
      }
   }
   puts("mdbench: stream load cases passed");
   return 0;
}
