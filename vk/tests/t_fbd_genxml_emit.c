/* SPDX-License-Identifier: MIT */
/* Emits the 256x256, single-sample depth-LOAD fixture using the real packer. */
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "mali_cs_emit.h"
#include "kbase_fb.h"
bool mali_crc_enabled;
int main(int argc, char **argv)
{
   if (argc != 3 || (strcmp(argv[1],"11") && strcmp(argv[1],"13")) ||
       (strcmp(argv[2],"clear") && strcmp(argv[2],"load")))
      return 2;
   const unsigned arch = (unsigned)atoi(argv[1]);
   const bool load = !strcmp(argv[2],"load");
   const struct mali_env env = {.arch=arch, .tile_log2=arch == 13 ? 12 : 10};
   struct mali_frame f = {0};
   f.width = f.height = 256;
   f.area[2] = f.area[3] = 256;
   f.samples = 1;
   f.has_colour = f.has_zs = f.has_st = true;
   bool supported = false;
   f.colour.rt = mali_rtfmt_lookup(VK_FORMAT_R8G8B8A8_UNORM, &supported);
   if (!supported)
      return 3;
   f.colour.va = 0x5f00100000ull;
   f.colour.row_stride = 1024;
   f.colour.store = true;
   f.colour.clear = !load;
   f.zs.va = 0x5f00200000ull;
   f.zs.row_stride = 1024;
   f.zs.zs_format = KB_ZS_D24X8;
   f.zs.clear = !load;
   f.zs.clear_depth = 1.0f;
   f.zs.store = true;
   /* The depth test attaches the packed Vulkan D24S8 view, but stencil
    * load/store are DONT_CARE; the renderer treats S8 as another plane. */
   f.st.va = 0x5f00300000ull;
   f.st.row_stride = 256;
   f.st.clear = f.st.store = false;
   f.ndraws = load ? 3 : 1;
   f.pf_cand = f.pf_zs_load = load;
   f.pf_src_va = load ? f.colour.va : 0;
   if (mali_preload_mode(&f) != (load ? MALI_PF_ALWAYS_ZS_LOAD : MALI_PF_NONE))
      return 4;
   _Alignas(64) uint8_t bytes[KB_FB_DESC_SIZE_ZS] = {0};
   /* ALWAYS_ZS_LOAD is a full-area preload draw, so no frame-shader DCDs. */
   if (mali_render_pack_fbd(&env, &f, bytes, 0x5f00400000ull, 0x5f00500000ull))
      return 5;
   return fwrite(bytes,1,sizeof bytes,stdout)==sizeof bytes ? 0 : 6;
}
