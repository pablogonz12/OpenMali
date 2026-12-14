/* SPDX-License-Identifier: MIT */
/* Independent Mesa v13 decoder: 4x RGBA8 sample storage, not a resolve or pixel test. */
#include <inttypes.h>
#include <stdio.h>
#include "v13_pack.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fixture failed: %s\n", #c); return 1; } } while (0)
int main(void)
{
   MALI_FRAMEBUFFER_POINTER_PACKED_T qp;
   MALI_FRAMEBUFFER_PACKED_T fp;
   MALI_RGB_RENDER_TARGET_PACKED_T rp;
   struct MALI_FRAMEBUFFER_POINTER tag;
   struct MALI_FRAMEBUFFER_PARAMETERS f;
   struct MALI_RGB_RENDER_TARGET c;
   CHECK(fread(&qp, 1, sizeof qp, stdin) == sizeof qp);
   CHECK(fread(&fp, 1, sizeof fp, stdin) == sizeof fp);
   CHECK(fread(&rp, 1, sizeof rp, stdin) == sizeof rp && fgetc(stdin) == EOF);
   MALI_FRAMEBUFFER_POINTER_unpack(&qp, &tag);
   MALI_FRAMEBUFFER_PARAMETERS_unpack(&fp.PARAMETERS, &f);
   MALI_RGB_RENDER_TARGET_unpack(&rp, &c);

   CHECK(tag.type && tag.pointer && tag.render_target_count == 1 && !tag.zs_crc_extension_present);
   CHECK(f.width == 256 && f.height == 256 && f.render_target_count == 1);
   CHECK(f.bound_min_x == 0 && f.bound_min_y == 0 && f.bound_max_x == 255 && f.bound_max_y == 255);
   CHECK(f.sample_count == 4);
   CHECK(f.sample_pattern == MALI_SAMPLE_PATTERN_ROTATED_4X_GRID);
   CHECK(f.effective_tile_size == 1024);
   CHECK(f.sample_locations && !(f.sample_locations & 63));
   CHECK(!f.has_zs_crc_extension && !f.crc_read_enable && !f.crc_write_enable);
   CHECK(!f.z_write_enable && !f.s_write_enable && !f.z_preload_enable && !f.s_preload_enable);
   CHECK(!f.hsr_prepass_enable && !f.hsr_prepass_interleaving_enable && !f.hsr_prepass_filter_enable &&
         !f.hsr_hierarchical_optimizations_enable);
   CHECK(f.pre_frame_0 == MALI_PRE_POST_FRAME_SHADER_MODE_NEVER && f.pre_frame_1 == MALI_PRE_POST_FRAME_SHADER_MODE_NEVER &&
         f.post_frame == MALI_PRE_POST_FRAME_SHADER_MODE_NEVER && !f.frame_shader_dcds);
   CHECK(c.writeback_mode == MALI_WRITEBACK_MODE_COMPAT && c.write_enable && c.clean_tile_write_enable);
   CHECK(c.internal_format == MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8 &&
         c.writeback_format == MALI_COLOR_FORMAT_R8G8B8A8 && c.writeback_block_format == MALI_BLOCK_FORMAT_LINEAR);
   CHECK(c.writeback_msaa == MALI_MSAA_LAYERED);
   CHECK(c.writeback_buffer.base && !(c.writeback_buffer.base & 63));
   CHECK(c.writeback_buffer.row_stride == 1024 && c.writeback_buffer.surface_stride_hi == 0 &&
         c.writeback_buffer.surface_stride == 262144);
   printf("{\"fbd\":%" PRIu64 ",\"sample_locations\":%" PRIu64 ",\"color\":%" PRIu64
          ",\"samples\":%u,\"sample_pattern\":%u,\"tile_pixels\":%u,\"row_stride\":%u,\"plane_bytes\":%u}\n",
          tag.pointer, f.sample_locations, c.writeback_buffer.base, f.sample_count, f.sample_pattern,
          f.effective_tile_size, c.writeback_buffer.row_stride, c.writeback_buffer.surface_stride);
   return 0;
}
