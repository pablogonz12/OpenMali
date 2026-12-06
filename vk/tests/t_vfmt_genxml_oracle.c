/* SPDX-License-Identifier: MIT */
/* Name the clear words and blend conversion in existing fake-v13 view-format traces. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "v13_pack.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fixture failed: %s\n", #c); return 1; } } while (0)
#define READ(one) CHECK(fread(&(one), 1, sizeof(one), stdin) == sizeof(one))

int main(int argc, char **argv)
{
   CHECK(argc == 2);
   bool srgb = !strcmp(argv[1], "srgb");
   bool linear = !strcmp(argv[1], "linear");
   bool quarter = !strcmp(argv[1], "quarter");
   CHECK(srgb || linear || quarter);
   uint32_t clear = srgb ? UINT32_C(0xffbcbcbc) : linear ? UINT32_C(0xff808080) : UINT32_C(0x40404040);

   MALI_FRAMEBUFFER_POINTER_PACKED_T qp;
   MALI_FRAMEBUFFER_PACKED_T fp;
   MALI_RGB_RENDER_TARGET_PACKED_T rp;
   MALI_BLEND_PACKED_T bp;
   MALI_INTERNAL_BLEND_PACKED_T ip;
   struct MALI_FRAMEBUFFER_POINTER q;
   struct MALI_FRAMEBUFFER_PARAMETERS f;
   struct MALI_RGB_RENDER_TARGET r;
   struct MALI_BLEND b;
   struct MALI_INTERNAL_BLEND i;
   READ(qp); READ(fp); READ(rp); READ(bp); READ(ip);
   CHECK(fgetc(stdin) == EOF);

   MALI_FRAMEBUFFER_POINTER_unpack(&qp, &q);
   MALI_FRAMEBUFFER_PARAMETERS_unpack(&fp.PARAMETERS, &f);
   MALI_RGB_RENDER_TARGET_unpack(&rp, &r);
   MALI_BLEND_unpack(&bp, &b);
   MALI_INTERNAL_BLEND_unpack(&ip, &i);

   CHECK(q.type && q.pointer && q.render_target_count == 1 && !q.zs_crc_extension_present);
   CHECK(f.width == 256 && f.height == 256 && f.sample_count == 1 && f.render_target_count == 1 &&
         !f.has_zs_crc_extension && f.bound_min_x == 0 && f.bound_min_y == 0 && f.bound_max_x == 255 && f.bound_max_y == 255);
   CHECK(r.write_enable && r.writeback_mode == MALI_WRITEBACK_MODE_COMPAT &&
         r.internal_format == MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8 &&
         r.writeback_format == MALI_COLOR_FORMAT_R8G8B8A8 && r.writeback_block_format == MALI_BLOCK_FORMAT_LINEAR &&
         r.writeback_msaa == MALI_MSAA_SINGLE);
   CHECK(r.writeback_buffer.base && r.writeback_buffer.row_stride == 1024 &&
         !r.writeback_buffer.surface_stride_hi && r.writeback_buffer.surface_stride == 262144);
   CHECK(r.clear.color_0 == clear);
   CHECK(r.clear.color_1 == clear);
   CHECK(r.clear.color_2 == clear);
   CHECK(r.clear.color_3 == clear);

   CHECK(b.enable && b.equation.color_mask == 15 && b.internal.mode == MALI_BLEND_MODE_OPAQUE &&
         b.internal.fixed_function.rt == 0 && b.internal.fixed_function.num_comps == 4 &&
         !b.internal.fixed_function.conversion.raw);
   unsigned fmt = b.internal.fixed_function.conversion.memory_format;
   /* The generated v13 header's pixel-format helper names bit 20 sRGB.
    * This is the conversion format, not the separate Blend or RT srgb flags. */
   unsigned want = (MALI_RGBA8_TB << 12) | MALI_RGB_COMPONENT_ORDER_RGBA | (srgb ? 1u << 20 : 0u);
   CHECK(fmt == want);
   CHECK(i.mode == b.internal.mode && i.fixed_function.rt == b.internal.fixed_function.rt &&
         i.fixed_function.num_comps == b.internal.fixed_function.num_comps && !i.fixed_function.conversion.raw &&
         i.fixed_function.conversion.memory_format == fmt);
   CHECK(!memcmp(&bp.opaque[2], &ip, sizeof(ip)));

   printf("{\"fbd\":%" PRIu64 ",\"attachment\":%" PRIu64 ",\"bytes\":%u,"
          "\"clear\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "],"
          "\"conversion_format\":%u,\"conversion_srgb\":%s,\"rt_srgb_flag\":%s,\"blend_srgb_flag\":%s}\n",
          q.pointer, r.writeback_buffer.base, r.writeback_buffer.surface_stride,
          r.clear.color_0,r.clear.color_1,r.clear.color_2,r.clear.color_3,fmt,
          fmt & (1u<<20) ? "true" : "false", r.srgb ? "true" : "false", b.srgb ? "true" : "false");
   return 0;
}
