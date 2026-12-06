/* SPDX-License-Identifier: MIT */
/* Mesa v13 decoder for single-sample D32/S8 stencil LOAD with one RGB RT. */
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "v13_pack.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fixture failed: %s\n", #c); return 1; } } while (0)
int main(void)
{
   MALI_FRAMEBUFFER_POINTER_PACKED_T qp;
   MALI_FRAMEBUFFER_PACKED_T fp;
   MALI_ZS_CRC_EXTENSION_PACKED_T ep;
   MALI_RGB_RENDER_TARGET_PACKED_T cp;
   struct MALI_FRAMEBUFFER_POINTER tag;
   struct MALI_FRAMEBUFFER_PARAMETERS f;
   struct MALI_ZS_CRC_EXTENSION z;
   struct MALI_RGB_RENDER_TARGET c;
   CHECK(fread(&qp,1,sizeof qp,stdin)==sizeof qp);
   CHECK(fread(&fp,1,sizeof fp,stdin)==sizeof fp);
   CHECK(fread(&ep,1,sizeof ep,stdin)==sizeof ep);
   CHECK(fread(&cp,1,sizeof cp,stdin)==sizeof cp && fgetc(stdin)==EOF);
   MALI_FRAMEBUFFER_POINTER_unpack(&qp,&tag);
   MALI_FRAMEBUFFER_PARAMETERS_unpack(&fp.PARAMETERS,&f);
   MALI_ZS_CRC_EXTENSION_unpack(&ep,&z);
   MALI_RGB_RENDER_TARGET_unpack(&cp,&c);
   CHECK(tag.type && tag.zs_crc_extension_present && tag.render_target_count==1 && tag.pointer);
   CHECK(f.width==256 && f.height==256 && f.sample_count==1 && f.render_target_count==1);
   CHECK(f.bound_min_x==0 && f.bound_min_y==0 && f.bound_max_x==255 && f.bound_max_y==255);
   CHECK(f.effective_tile_size==4096 && f.has_zs_crc_extension && !f.crc_read_enable && !f.crc_write_enable);
   CHECK(!f.hsr_prepass_enable && !f.hsr_prepass_interleaving_enable && !f.hsr_prepass_filter_enable &&
         !f.hsr_hierarchical_optimizations_enable);
   CHECK(f.pre_frame_0==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER && f.pre_frame_1==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER &&
         f.post_frame==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER && !f.frame_shader_dcds);
   CHECK(f.z_internal_format==MALI_Z_INTERNAL_FORMAT_D32 && f.z_write_enable && f.s_write_enable &&
         !f.z_preload_enable && !f.s_preload_enable);
   CHECK(z.zs.write_format==MALI_ZS_FORMAT_D32 && z.zs.msaa==MALI_MSAA_SINGLE &&
         z.zs.block_format==MALI_BLOCK_FORMAT_LINEAR && z.zs.row_stride==1024 && z.zs.surface_stride_hi==0 &&
         z.zs.surface_stride==262144);
   CHECK(z.s.write_format==MALI_S_FORMAT_S8 && z.s.msaa==MALI_MSAA_SINGLE &&
         z.s.block_format==MALI_BLOCK_FORMAT_LINEAR && z.s.row_stride==256 && z.s.surface_stride_hi==0 &&
         z.s.surface_stride==65536);
   CHECK(c.internal_format==MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8 && c.writeback_format==MALI_COLOR_FORMAT_R8G8B8A8 &&
         c.writeback_msaa==MALI_MSAA_SINGLE && c.writeback_block_format==MALI_BLOCK_FORMAT_LINEAR && c.write_enable &&
         c.writeback_buffer.row_stride==1024 && c.writeback_buffer.surface_stride_hi==0 && c.writeback_buffer.surface_stride==262144);
   CHECK(z.zs.base && z.s.base && c.writeback_buffer.base);
   CHECK(z.zs.base!=z.s.base && z.zs.base!=c.writeback_buffer.base && z.s.base!=c.writeback_buffer.base);
   CHECK(z.zs.clean_tile_write_enable && z.s.clean_tile_write_enable && c.clean_tile_write_enable);
   printf("{\"fbd\":%" PRIu64 ",\"depth\":%" PRIu64 ",\"stencil\":%" PRIu64 ",\"color\":%" PRIu64
          ",\"depth_bytes\":%" PRIu64 ",\"stencil_bytes\":%" PRIu64 ",\"color_bytes\":%" PRIu64 ",\"z_clear\":%g,\"s_clear\":%u}\n",
          tag.pointer,z.zs.base,z.s.base,c.writeback_buffer.base,z.zs.surface_stride,z.s.surface_stride,
          c.writeback_buffer.surface_stride,f.z_clear,f.s_clear);
   return 0;
}
