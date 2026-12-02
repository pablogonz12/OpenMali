/* SPDX-License-Identifier: MIT */
#include "mali_crc.h"

atomic_bool mali_crc_off;

void
mali_crc_fault(void)
{
   atomic_store(&mali_crc_off, true);
}
