/* SPDX-License-Identifier: MIT */
/* Mesa GenXML descriptor decode, only for the synthetic v13 resolve gate. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "v13_pack.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fixture failed: %s\n", #c); return 1; } } while (0)
#define READ(one) CHECK(fread(&(one), 1, sizeof(one), stdin) == sizeof(one))

static int job(void)
{
   MALI_SHADER_PROGRAM_PACKED_T sp;
   MALI_RESOURCE_PACKED_T rp[2];
   struct MALI_SHADER_PROGRAM s;
   struct MALI_RESOURCE r[2];
   READ(sp);
   READ(rp);
   CHECK(fgetc(stdin) == EOF);
   MALI_SHADER_PROGRAM_unpack(&sp, &s);
   MALI_RESOURCE_unpack(&rp[0], &r[0]);
   MALI_RESOURCE_unpack(&rp[1], &r[1]);
   CHECK(s.type == MALI_DESCRIPTOR_TYPE_SHADER && s.stage == MALI_SHADER_STAGE_COMPUTE && s.binary);
   CHECK(r[0].contains_descriptors && r[0].address && r[0].size == 544);
   CHECK(r[1].contains_descriptors && r[1].address && r[1].size == 64);
   CHECK(r[0].address != r[1].address);
   printf("{\"binary\":%" PRIu64 ",\"set\":%" PRIu64 "}\n", s.binary, r[1].address);
   return 0;
}

static int buffers(void)
{
   MALI_BUFFER_PACKED_T bp[2];
   struct MALI_BUFFER b[2];
   READ(bp);
   CHECK(fgetc(stdin) == EOF);
   for (unsigned i = 0; i < 2; i++) {
      MALI_BUFFER_unpack(&bp[i], &b[i]);
      CHECK(b[i].type == MALI_DESCRIPTOR_TYPE_BUFFER && b[i].buffer_type == MALI_BUFFER_TYPE_SIMPLE);
      CHECK(b[i].address && b[i].size && !b[i].size_hi && !b[i].stride);
   }
   printf("{\"src\":%" PRIu64 ",\"src_len\":%" PRIu64 ",\"dst\":%" PRIu64 ",\"dst_len\":%" PRIu64 "}\n",
          b[0].address, b[0].size, b[1].address, b[1].size);
   return 0;
}

static int fbd(void)
{
   MALI_FRAMEBUFFER_POINTER_PACKED_T qp;
   MALI_FRAMEBUFFER_PACKED_T fp;
   MALI_RGB_RENDER_TARGET_PACKED_T rp;
   struct MALI_FRAMEBUFFER_POINTER q;
   struct MALI_FRAMEBUFFER_PARAMETERS f;
   struct MALI_RGB_RENDER_TARGET r;
   READ(qp); READ(fp); READ(rp);
   CHECK(fgetc(stdin) == EOF);
   MALI_FRAMEBUFFER_POINTER_unpack(&qp, &q);
   MALI_FRAMEBUFFER_PARAMETERS_unpack(&fp.PARAMETERS, &f);
   MALI_RGB_RENDER_TARGET_unpack(&rp, &r);
   CHECK(q.type && q.pointer && q.render_target_count == 1 && !q.zs_crc_extension_present);
   CHECK(f.width == 256 && f.height == 256 && f.sample_count == 4 && f.render_target_count == 1 && !f.has_zs_crc_extension);
   CHECK(r.write_enable && r.writeback_format == MALI_COLOR_FORMAT_R8G8B8A8 &&
         r.writeback_block_format == MALI_BLOCK_FORMAT_LINEAR && r.writeback_msaa == MALI_MSAA_LAYERED);
   CHECK(r.writeback_buffer.base && r.writeback_buffer.row_stride == 1024 &&
         !r.writeback_buffer.surface_stride_hi && r.writeback_buffer.surface_stride == 262144);
   printf("{\"fbd\":%" PRIu64 ",\"base\":%" PRIu64 ",\"stride\":%u}\n",
          q.pointer, r.writeback_buffer.base, r.writeback_buffer.surface_stride);
   return 0;
}

int main(int argc, char **argv)
{
   CHECK(argc == 2);
   if (!strcmp(argv[1], "job")) return job();
   if (!strcmp(argv[1], "buffers")) return buffers();
   if (!strcmp(argv[1], "fbd")) return fbd();
   return 1;
}
