/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include "kbase_draw.h"
int main(void)
{
   assert(kb_draw_dcd1(0, 1) == 0x10000u);
   assert(kb_draw_dcd1(5, 1) == 0x10005u);
   assert(kb_draw_dcd1(0xffff, 0) == 0xffffu);
   return 0;
}
