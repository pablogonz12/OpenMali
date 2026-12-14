/* SPDX-License-Identifier: MIT */
/* Independent Mesa genxml oracle. This verifies selected decoded fields only:
 * separate D24X8/S8 and RGBA8, single-sample and no HSR, AFRC, CRC or special
 * v13 pre/post modes. It does not declare broader arch13 compatibility. */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#if ORACLE_V13
#include "v13_pack.h"
#else
#include "v11_pack.h"
#endif
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fixture failed: %s\n", #c); return 1; } } while (0)
int main(int argc, char **argv)
{
   if ((argc != 3 && argc != 4) || (strcmp(argv[1],"11") && strcmp(argv[1],"13")) ||
       (strcmp(argv[2],"clear") && strcmp(argv[2],"load")))
      return 2;
   const unsigned arch=(unsigned)atoi(argv[1]);
   const bool load=!strcmp(argv[2],"load");
   MALI_FRAMEBUFFER_PARAMETERS_PACKED_T p;
   MALI_ZS_CRC_EXTENSION_PACKED_T z;
   MALI_RGB_RENDER_TARGET_PACKED_T rt;
   /* Aggregate Framebuffer has 56 bytes of padding after its Parameters
    * section; extra ZS/CRC and RGB RT structs are the public lengths. */
   uint8_t bytes[MALI_FRAMEBUFFER_LENGTH + MALI_ZS_CRC_EXTENSION_LENGTH + MALI_RGB_RENDER_TARGET_LENGTH];
   CHECK(fread(bytes,1,sizeof bytes,stdin)==sizeof bytes && fgetc(stdin)==EOF);
   memcpy(&p,bytes+MALI_FRAMEBUFFER_SECTION_PARAMETERS_OFFSET,sizeof p);
   memcpy(&z,bytes+MALI_FRAMEBUFFER_LENGTH,sizeof z);
   memcpy(&rt,bytes+MALI_FRAMEBUFFER_LENGTH+MALI_ZS_CRC_EXTENSION_LENGTH,sizeof rt);
   /* The two corruption controls alter only the copy passed to the software
    * decoder; the descriptor is never used by any hardware. */
   if (argc==4) {
      if (!strcmp(argv[3],"bad-hsr") && ORACLE_V13)
         p.opaque[0] |= 1u << 11;
      else if (!strcmp(argv[3],"bad-depth"))
         z.opaque[0] = (z.opaque[0] & ~15u) | MALI_ZS_FORMAT_D16;
      else return 2;
   }
   struct MALI_FRAMEBUFFER_PARAMETERS f;
   struct MALI_ZS_CRC_EXTENSION d;
   struct MALI_RGB_RENDER_TARGET c;
   MALI_FRAMEBUFFER_PARAMETERS_unpack(&p,&f);
   MALI_ZS_CRC_EXTENSION_unpack(&z,&d);
   MALI_RGB_RENDER_TARGET_unpack(&rt,&c);
#if ORACLE_V13
   CHECK(!f.hsr_prepass_enable && !f.hsr_prepass_interleaving_enable &&
         !f.hsr_prepass_filter_enable && !f.hsr_hierarchical_optimizations_enable);
#endif
   CHECK(f.width==256 && f.height==256 && f.bound_min_x==0 && f.bound_min_y==0 &&
         f.bound_max_x==255 && f.bound_max_y==255);
   CHECK(f.sample_count==1 && f.sample_pattern==MALI_SAMPLE_PATTERN_SINGLE_SAMPLED);
   CHECK(f.effective_tile_size==(arch==13?4096u:1024u) &&
         f.color_buffer_allocation==(arch==13?16384u:4096u));
   CHECK(f.render_target_count==1 && f.has_zs_crc_extension && f.z_write_enable &&
         !f.s_write_enable && !f.z_preload_enable && !f.s_preload_enable);
   CHECK(f.pre_frame_0==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER && f.pre_frame_1==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER &&
         f.post_frame==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER && f.frame_shader_dcds==0);
   CHECK(f.z_internal_format==MALI_Z_INTERNAL_FORMAT_D24 && f.z_clear==(load?0.0f:1.0f));
   CHECK(!f.crc_read_enable && !f.crc_write_enable);
   CHECK(f.tiler==0x5f00400000ull && f.sample_locations==0x5f00500000ull);
   CHECK(d.zs.write_format==MALI_ZS_FORMAT_D24X8 && d.zs.block_format==MALI_BLOCK_FORMAT_LINEAR &&
         d.zs.msaa==MALI_MSAA_SINGLE && d.zs.clean_tile_write_enable && d.zs.base==0x5f00200000ull &&
         d.zs.row_stride==1024 && d.zs.surface_stride_hi==0 && d.zs.surface_stride==262144);
   CHECK(d.s.write_format==MALI_S_FORMAT_S8 && d.s.block_format==MALI_BLOCK_FORMAT_LINEAR &&
         d.s.base==0x5f00300000ull && d.s.row_stride==256 && d.s.surface_stride==65536);
   CHECK(c.internal_format==MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8 &&
         c.writeback_format==MALI_COLOR_FORMAT_R8G8B8A8 && c.writeback_block_format==MALI_BLOCK_FORMAT_LINEAR &&
         c.writeback_msaa==MALI_MSAA_SINGLE && c.write_enable && c.clean_tile_write_enable);
   CHECK(c.writeback_buffer.base==0x5f00100000ull && c.writeback_buffer.row_stride==1024 &&
         c.writeback_buffer.surface_stride_hi==0 && c.writeback_buffer.surface_stride==262144);
   printf("arch=%u oracle=v%u case=%s z=D24X8 S8-store=off RGB=RGBA8 bbox=256x256 tile=%u pre-frame=never pass\n",
          arch, ORACLE_V13 ? 13 : 11, argv[2], f.effective_tile_size);
   return 0;
}
