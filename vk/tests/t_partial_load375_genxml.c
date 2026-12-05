/* SPDX-License-Identifier: MIT */
/* Test-only: decode full captured R40-reachable single-sample color FBDs. */
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include "v13_pack.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "partial-load fixture: %s\n", #c); return 1; } } while (0)
int main(void)
{
   MALI_FRAMEBUFFER_POINTER_PACKED_T qp;
   MALI_FRAMEBUFFER_PACKED_T fp;
   MALI_RGB_RENDER_TARGET_PACKED_T cp;
   struct MALI_FRAMEBUFFER_POINTER tag;
   struct MALI_FRAMEBUFFER_PARAMETERS f;
   struct MALI_RGB_RENDER_TARGET c;
   CHECK(fread(&qp,1,sizeof qp,stdin)==sizeof qp);
   CHECK(fread(&fp,1,sizeof fp,stdin)==sizeof fp);
   CHECK(fread(&cp,1,sizeof cp,stdin)==sizeof cp && fgetc(stdin)==EOF);
   MALI_FRAMEBUFFER_POINTER_unpack(&qp,&tag);
   MALI_FRAMEBUFFER_PARAMETERS_unpack(&fp.PARAMETERS,&f);
   MALI_RGB_RENDER_TARGET_unpack(&cp,&c);
   CHECK(tag.type && !tag.zs_crc_extension_present && tag.render_target_count==1 && tag.pointer);
   CHECK(f.width==256 && f.height==256 && f.sample_count==1 && f.render_target_count==1);
   CHECK(f.effective_tile_size==4096 && !f.has_zs_crc_extension && !f.crc_read_enable && !f.crc_write_enable);
   CHECK(f.pre_frame_0==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER && f.pre_frame_1==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER &&
         f.post_frame==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER && !f.frame_shader_dcds);
   CHECK(c.internal_format==MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8 && c.writeback_format==MALI_COLOR_FORMAT_R8G8B8A8 &&
         c.writeback_msaa==MALI_MSAA_SINGLE && c.writeback_block_format==MALI_BLOCK_FORMAT_LINEAR && c.write_enable);
   CHECK(c.writeback_buffer.base && c.writeback_buffer.row_stride==1024 && c.writeback_buffer.surface_stride_hi==0 &&
         c.writeback_buffer.surface_stride==262144);
   printf("{\"fbd\":%" PRIu64 ",\"color\":%" PRIu64 ",\"span\":%" PRIu64
          ",\"box\":[%u,%u,%u,%u]}\n",tag.pointer,c.writeback_buffer.base,c.writeback_buffer.surface_stride,
          f.bound_min_x,f.bound_min_y,f.bound_max_x,f.bound_max_y);
   return 0;
}
