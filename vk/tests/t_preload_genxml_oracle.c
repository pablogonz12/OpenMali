/* SPDX-License-Identifier: MIT */
/* Decode fragment-reachable descriptors with Mesa's public v13 schema.
 * Limited to the single-sample color LOAD, no-Z/S INTERSECT gate. */
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "v13_pack.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fixture failed: %s\n", #c); return 1; } } while (0)
int main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   if (!strcmp(argv[1],"frame")) {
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
      CHECK(f.bound_min_x==0 && f.bound_min_y==0 && f.bound_max_x==255 && f.bound_max_y==255);
      CHECK(f.effective_tile_size==4096 && !f.has_zs_crc_extension && !f.crc_read_enable && !f.crc_write_enable);
      CHECK(!f.hsr_prepass_enable && !f.hsr_prepass_interleaving_enable && !f.hsr_prepass_filter_enable &&
            !f.hsr_hierarchical_optimizations_enable);
      CHECK(f.pre_frame_1==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER && f.post_frame==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER);
      CHECK(c.internal_format==MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8 && c.writeback_format==MALI_COLOR_FORMAT_R8G8B8A8 &&
            c.writeback_msaa==MALI_MSAA_SINGLE && c.writeback_block_format==MALI_BLOCK_FORMAT_LINEAR && c.write_enable);
      CHECK(c.writeback_buffer.base && c.writeback_buffer.row_stride==1024 && c.writeback_buffer.surface_stride==262144);
      if (f.pre_frame_0==MALI_PRE_POST_FRAME_SHADER_MODE_INTERSECT) {
         CHECK(f.frame_shader_dcds && f.frame_shader_dcds%64==0);
         CHECK(!c.clean_tile_write_enable);
      } else {
         CHECK(f.pre_frame_0==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER);
         CHECK(!f.frame_shader_dcds && c.clean_tile_write_enable);
      }
      printf("{\"fbd\":%" PRIu64 ",\"dcd\":%" PRIu64 ",\"mode0\":%u}\n",
             tag.pointer, f.frame_shader_dcds, (unsigned)f.pre_frame_0);
      return 0;
   }
   if (!strcmp(argv[1],"draw")) {
      MALI_DRAW_PACKED_T a[3];
      struct MALI_DRAW d;
      CHECK(fread(a,1,sizeof a,stdin)==sizeof a && fgetc(stdin)==EOF);
      const MALI_DRAW_PACKED_T zero={0};
      CHECK(memcmp(a+1,&zero,sizeof zero)==0 && memcmp(a+2,&zero,sizeof zero)==0);
      MALI_DRAW_unpack(a,&d);
      CHECK(d.flags_0.clean_fragment_write && !d.flags_0.multisample_enable && d.flags_1.render_target_mask==1 &&
            d.flags_1.sample_mask==0xffff && d.blend_count==1);
      CHECK(d.fragment_resources && d.fragment_shader && d.thread_storage && d.fragment_fau.pointer && d.fragment_fau.count);
      const uint64_t table=d.fragment_resources & ~63ull;
      const uint64_t table_words=d.fragment_resources & 63ull;
      CHECK(table && table_words && table_words%MALI_RESOURCE_TABLE_SIZE_ALIGNMENT==0);
      printf("{\"resources\":%" PRIu64 ",\"resource_bytes\":%" PRIu64 ",\"shader\":%" PRIu64
             ",\"tsd\":%" PRIu64 ",\"fau\":%" PRIu64 ",\"fau_bytes\":%u}\n",
             table, table_words*8, d.fragment_shader, d.thread_storage, d.fragment_fau.pointer, d.fragment_fau.count*8);
      return 0;
   }
   return 2;
}
