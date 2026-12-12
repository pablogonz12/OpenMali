/* SPDX-License-Identifier: MIT */
/* Supported formats allow experimental 4x MSAA by default. A value beginning with 0
 * restricts the driver to 1x. Keep the limits, format queries, image creation and
 * pipeline checks in sync. The sampleRateShading feature is advertised separately. */
#ifndef MALI_MSAA_H
#define MALI_MSAA_H

#include <stdbool.h>
#include <stdlib.h>

static inline bool
mali_experimental_msaa(void)
{
   const char *e = getenv("MALI_EXPERIMENTAL_MSAA");
   return !(e && e[0] == '0');   /* default on: =0 keeps the 1x-only limits and pipeline rules */
}

#endif
