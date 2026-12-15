// SPDX-License-Identifier: MIT
/* M8 test (offline): records the libkbase t_uniform scenes through the Vulkan entrypoints (command pool/buffer, vkCmdBeginRendering,
 * vkCmdBindPipeline, vkCmdSetViewport/Scissor, vkCmdBindVertexBuffers, vkCmdPushConstants, vkCmdDraw, vkCmdEndRendering) on the fake
 * ICD backend, submits them through libkbase's FAKE kbase backend (KB_FAKE_DUMP) and prints JSON lines. tests/cmp_cmd.py then diffs
 * the dump against the stream of libkbase's t_uniform / t_uniform_v13 and runs decode_stream.py's static rules.
 * Built twice: -DARCH=11 / -DARCH=13 (the core switches arch at runtime; only this test's shader tables are per arch).
 *   t_cmdNN --scene N        1 = uniform_scale_offset_colour, 2 = uniform_two_draws (t_uniform's scenes)
 *   t_cmdNN --extra          additional checks (clear-only frame, ClearAttachments, unsupported-feature errors, descriptor set, v-offset)
 * Env: KB_FAKE_DUMP / KB_FAKE_ARCH (libkbase backend_fake.c). */
#include <errno.h>
#include <limits.h>
#include <sys/ioctl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>

#include "mali_cmd.h"
#include "mali_image.h"
#include "mali_crc.h"
#include "mali_meta.h"
#include "mali_meta_vk.h"
#include "mali_query_core.h"
#include "mali_queue.h"
#include "mali_descriptor.h"
#include "vk_buffer.h"
#include "vk_command_buffer.h"

#include "kbase.h"
#include "kbase_uapi.h"
#include "kbase_draw.h"
#include "kbase_fb.h"
#include "kbase_samples.h"
#include "kbase_cs_v13.h"
VKAPI_ATTR void VKAPI_CALL mali_CmdBindIndexBuffer2KHR(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, VkIndexType);
#if ARCH == 13
#include "../../libkbase/tests/shaders_v13.h"
#else
#include "../../libkbase/tests/shaders_v11.h"
#endif

extern uint64_t kb_bo_extra_flags;

static int g_fail;
#define CHECK(cond, ...)                                                                                                       \
   do {                                                                                                                        \
      if (!(cond)) {                                                                                                           \
         g_fail++;                                                                                                             \
         printf("{\"test\":\"t_cmd%d\",\"pass\":false,\"error\":\"" #cond " | ", ARCH);                                        \
         printf(__VA_ARGS__);                                                                                                  \
         printf("\"}\n");                                                                                                      \
      }                                                                                                                        \
   } while (0)

/* Count CS growth and inject realloc failure only on the test thread. */
static _Thread_local bool count_realloc, fail_realloc;
static _Thread_local unsigned realloc_calls;
static _Thread_local bool fail_populated_realloc;
static _Thread_local unsigned populated_realloc_failures;
void *__real_realloc(void *ptr, size_t size);
void *__wrap_realloc(void *ptr, size_t size);
void *__wrap_realloc(void *ptr, size_t size)
{
   if (count_realloc)
      realloc_calls++;
   if (fail_realloc)
      return NULL;
   if (fail_populated_realloc && ptr) {
      populated_realloc_failures++;
      return NULL;
   }
   return __real_realloc(ptr, size);
}

/* Interpret only the memory operations in a compute CS: the fake backend does
 * not execute GPU instructions. VAs are synthetic and all accesses checked. */
struct numwg_mem { void *p[8]; size_t size[8]; unsigned n; uint32_t indirect[3]; };
static void *
numwg_alloc(void *user, size_t size, size_t align, uint64_t *va)
{
   struct numwg_mem *m = user;
   (void)align;
   if (m->n == 8 || size > 65536) return NULL;
   unsigned i = m->n++;
   m->p[i] = calloc(1, size);
   m->size[i] = size;
   *va = 0x100000 + (uint64_t)i * 0x10000;
   return m->p[i];
}
static void *
numwg_ptr(struct numwg_mem *m, uint64_t va, size_t size)
{
   if (va >= 0x100000 && va < 0x180000) {
      unsigned i = (va - 0x100000) / 0x10000;
      size_t off = (va - 0x100000) % 0x10000;
      if (i < m->n && off <= m->size[i] && size <= m->size[i] - off)
         return (char *)m->p[i] + off;
   }
   if (va == 0x300000 && size <= sizeof m->indirect) return m->indirect;
   return NULL;
}
static void
test_numwg_stream(void)
{
   const uint32_t expected[3] = {7, 11, 19};
   for (unsigned indirect = 0; indirect < 2; indirect++) {
      struct numwg_mem m = {0};
      memcpy(m.indirect, expected, sizeof expected);
      struct mali_hw hw = {.user = &m, .alloc = numwg_alloc, .env = {.arch = ARCH}};
      struct mali_compiled cs = {.bin_size = 8, .fau_count = 8, .fau_reserved = 8, .cs_num_workgroups = 1,
                                 .local_size = {1, 1, 1}, .push_const_bytes = 4};
      struct mali_frame f = {.compute = true};
      f.disp.cs = &cs;
      f.disp.cs_va = 0x400000;
      memcpy(f.disp.groups, expected, sizeof expected);
      f.disp.indirect_va = indirect ? 0x300000 : 0;
      f.disp.push[0] = 0xa5;
      uint64_t *stream = NULL;
      unsigned count = 0;
      int rc = mali_frame_build(&hw, &f, &stream, &count);
      CHECK(rc == 0, "numwg stream build indirect=%u rc=%d", indirect, rc);
      uint32_t reg[256] = {0};
      bool loaded = false, stored = false, load_wait = false, store_wait = false, ran = false;
      for (unsigned i = 0; !rc && i < count; i++) {
         uint64_t ins = stream[i];
         unsigned op = ins >> 56, dst = (ins >> 48) & 255, src = (ins >> 40) & 255;
         if (op == KB_CS_OP_MOVE32) reg[dst] = (uint32_t)ins;
         else if (op == KB_CS_OP_MOVE48) {
            uint64_t v = ins & 0xffffffffffffull;
            reg[dst] = v; reg[dst + 1] = v >> 32;
         } else if (op == KB_CS_OP_WAIT && ((ins >> 16) & 1)) {
            if (stored) store_wait = true;
            else if (loaded) load_wait = true;
         } else if (op == KB_CS_OP_LOAD_MULTIPLE || op == KB_CS_OP_STORE_MULTIPLE) {
            uint64_t va = reg[src] | (uint64_t)reg[src + 1] << 32;
            if (dst != 37 || ((ins >> 16) & 0xffff) != 7 || (int16_t)ins != 0) continue;
            uint32_t *p = numwg_ptr(&m, va, sizeof expected);
            CHECK(p != NULL, "numwg memory op has valid VA");
            if (!p) continue;
            if (op == KB_CS_OP_LOAD_MULTIPLE) {
               memcpy(&reg[dst], p, sizeof expected); loaded = true;
            } else {
               CHECK(load_wait, "indirect load waited before FAU store");
               memcpy(p, &reg[dst], sizeof expected); stored = true;
            }
         } else if (op == 4) {
            uint64_t va = (reg[8] | (uint64_t)reg[9] << 32) & 0x00ffffffffffffffull;
            uint32_t *p = numwg_ptr(&m, va, 20);
            CHECK(p && !memcmp(p, expected, sizeof expected), "indirect=%u FAU group counts", indirect);
            CHECK(p && ((uint8_t *)p)[16] == 0xa5, "indirect=%u push data preserved", indirect);
            CHECK(!memcmp(&reg[37], expected, sizeof expected), "indirect=%u job counts", indirect);
            CHECK(!indirect || (loaded && stored && store_wait), "indirect FAU store waited before run");
            ran = true;
            break;
         }
      }
      CHECK(ran, "indirect=%u RUN_COMPUTE reached", indirect);
      free(stream);
      for (unsigned i = 0; i < m.n; i++) free(m.p[i]);
   }
}

static void *
wls_alloc(void *user, size_t size, size_t align, uint64_t *va)
{
   struct numwg_mem *m = user;
   (void)align;
   if (m->n == 8 || size > 1024 * 1024) return NULL;
   unsigned i = m->n++;
   m->p[i] = calloc(1, size);
   m->size[i] = size;
   *va = 0x100000 + (uint64_t)i * 0x100000;
   return m->p[i];
}

static void
test_large_wls(void)
{
   struct numwg_mem m = {0};
   struct mali_hw hw = {.user = &m, .alloc = wls_alloc, .env = {.arch = ARCH}};
   struct mali_compiled cs = {.bin_size = 8, .fau_count = 8, .wls_size = 32768,
                              .local_size = {128, 1, 1}};
   struct mali_frame f = {.compute = true};
   f.disp.cs = &cs;
   f.disp.cs_va = 0x400000;
   f.disp.groups[0] = f.disp.groups[1] = f.disp.groups[2] = 1;
   uint64_t *stream = NULL;
   unsigned count = 0;
   int rc = mali_frame_build(&hw, &f, &stream, &count);
   CHECK(rc == 0, "32 KiB WLS build rc=%d", rc);
   CHECK(m.n == 6, "32 KiB WLS allocation count %u", m.n);
   if (m.n == 6) {
      uint32_t *tsd = m.p[4];
      CHECK(m.size[5] == 32768u * 16u, "32 KiB WLS size %zu", m.size[5]);
      CHECK(tsd[1] == (16u << 8), "32 KiB WLS descriptor %x", tsd[1]);
      CHECK(tsd[4] == 0x600000 && tsd[5] == 0, "32 KiB WLS address");
   }
   free(stream);
   for (unsigned i = 0; i < m.n; i++) free(m.p[i]);
}

#define W 256
#define H 256

/* E (#308): the region of the deferred MSAA resolve. The attachment view and the resolve view are independent views with
 * their own mip level and array layer, and Vulkan resolves only the pass's render area — not the whole attachment. A
 * shared level/layer or a whole-attachment rect writes the wrong mip of the resolve image and overwrites pixels outside
 * the render area, which the app expects to keep. */
static void
test_resolve_region(void)
{
   struct mali_frame f;
   memset(&f, 0, sizeof f);
   f.width = 64; f.height = 48;
   f.area[0] = 8; f.area[1] = 4; f.area[2] = 16; f.area[3] = 16;
   f.resolve_level = 2; f.resolve_layer = 1;
   f.resolve_dst_level = 1; f.resolve_dst_layer = 3;
   VkImageResolve2 r;
   mali_resolve_region(&f, &r);
   CHECK(r.srcSubresource.mipLevel == 2 && r.srcSubresource.baseArrayLayer == 1,
         "src subresource %u/%u, expected the attachment view 2/1", r.srcSubresource.mipLevel, r.srcSubresource.baseArrayLayer);
   CHECK(r.dstSubresource.mipLevel == 1 && r.dstSubresource.baseArrayLayer == 3,
         "dst subresource %u/%u: the resolve view's mip/layer (1/3) is ignored", r.dstSubresource.mipLevel, r.dstSubresource.baseArrayLayer);
   CHECK(r.dstSubresource.layerCount == 1 && r.dstSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT, "dst subresource shape");
   CHECK(r.srcOffset.x == 8 && r.srcOffset.y == 4 && r.dstOffset.x == 8 && r.dstOffset.y == 4,
         "resolve offsets %d,%d -> %d,%d, expected the render area origin 8,4", r.srcOffset.x, r.srcOffset.y, r.dstOffset.x, r.dstOffset.y);
   CHECK(r.extent.width == 16 && r.extent.height == 16 && r.extent.depth == 1,
         "resolve extent %ux%u: covers the whole attachment instead of the 16x16 render area", r.extent.width, r.extent.height);
   /* no render area: BeginRendering leaves area[] zero, which means the whole attachment */
   memset(f.area, 0, sizeof f.area);
   mali_resolve_region(&f, &r);
   CHECK(r.extent.width == 64 && r.extent.height == 48 && r.srcOffset.x == 0 && r.srcOffset.y == 0 && r.dstOffset.x == 0,
         "no render area: %ux%u at %d,%d, expected the whole 64x48 attachment", r.extent.width, r.extent.height, r.srcOffset.x, r.srcOffset.y);
   int32_t area[] = {8, 4, 80, 40};
   CHECK(mali_resolve_1x_clamp(&r, area, 64, 48, 32, 20), "clipped resolve disappeared");
   CHECK(r.srcOffset.x == 8 && r.dstOffset.y == 4 && r.extent.width == 24 && r.extent.height == 16,
         "clipped resolve %d,%d %ux%u", r.srcOffset.x, r.srcOffset.y, r.extent.width, r.extent.height);
   area[0] = 40;
   CHECK(!mali_resolve_1x_clamp(&r, area, 64, 48, 32, 20), "out-of-bounds resolve was not skipped");
   r.srcSubresource.baseArrayLayer = 2;
   r.dstSubresource.baseArrayLayer = 3;
   mali_resolve_1x_slices(&r, true, true);
   CHECK(r.srcOffset.z == 2 && r.dstOffset.z == 3 &&
         r.srcSubresource.baseArrayLayer == 0 && r.dstSubresource.baseArrayLayer == 0,
         "3D slices not mapped to z offsets");
   r.srcOffset.z = r.dstOffset.z = 0;
   r.srcSubresource.baseArrayLayer = 2;
   r.dstSubresource.baseArrayLayer = 3;
   mali_resolve_1x_slices(&r, false, true);
   CHECK(r.srcOffset.z == 0 && r.srcSubresource.baseArrayLayer == 2 &&
         r.dstOffset.z == 3 && r.dstSubresource.baseArrayLayer == 0,
         "2D array layer was not preserved");
}

static void
test_resolve_view_formats(void)
{
   struct mali_image src = {0}, dst = {0};
   struct mali_image_desc d = {.format = VK_FORMAT_R8G8B8A8_UNORM, .type = VK_IMAGE_TYPE_2D,
      .extent = {16, 16, 1}, .levels = 1, .layers = 1, .samples = 1};
   CHECK(!mali_image_layout_init(ARCH, &d, &src.lay), "source layout");
   CHECK(!mali_image_layout_init(ARCH, &d, &dst.lay), "destination layout");
   src.va = 0x100000;
   dst.va = 0x200000;
   VkImageBlit2 r = {.sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
      .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .srcOffsets = {{0, 0, 0}, {16, 16, 1}}, .dstOffsets = {{0, 0, 0}, {16, 16, 1}}};
   struct mali_meta_list l = {0};
   int err = mali_meta_plan_blit_views(&l, &src, &dst, &r,
                                       VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM);
   CHECK(!err && l.n == 1 && (l.j[0].push[20] & 8), "mutable BGRA view must swap channels");
   mali_meta_list_free(&l);
   d.format = VK_FORMAT_B8G8R8A8_UNORM;
   CHECK(!mali_image_layout_init(ARCH, &d, &dst.lay), "BGRA destination layout");
   err = mali_meta_plan_blit_views(&l, &src, &dst, &r,
                                   VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM);
   CHECK(!err && l.n == 1 && !(l.j[0].push[20] & 8), "matching views must not swap channels");
   mali_meta_list_free(&l);
   d.type = VK_IMAGE_TYPE_3D;
   d.extent.depth = 4;
   CHECK(!mali_image_layout_init(ARCH, &d, &src.lay), "3D source layout");
   CHECK(!mali_image_layout_init(ARCH, &d, &dst.lay), "3D destination layout");
   r.srcOffsets[0].z = 2; r.srcOffsets[1].z = 3;
   r.dstOffsets[0].z = 3; r.dstOffsets[1].z = 4;
   err = mali_meta_plan_blit_views(&l, &src, &dst, &r,
                                   VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM);
   CHECK(!err && l.n == 1 &&
         l.j[0].bind[0].va + l.j[0].push[0] == src.va + 2 * src.lay.plane[0].slice[0].surface_stride &&
         l.j[0].bind[1].va + l.j[0].push[3] == dst.va + 3 * dst.lay.plane[0].slice[0].surface_stride,
         "3D blit must select each view slice");
   mali_meta_list_free(&l);
}

static const float k_pos[12] = {-0.5f, -0.5f, 0, 1, 0.5f, -0.5f, 0, 1, 0, 0.5f, 0, 1};

struct draw { float so[4]; float z; float col[4]; };
struct scene { unsigned nd; struct draw d[2]; };
static const struct scene k_scenes[2] = {
   {1, {{{0.5f, 0.5f, 0.25f, -0.25f}, 0.5f, {0.8f, 0.4f, 0.2f, 1.0f}}}},
   {2, {{{0.5f, 0.5f, -0.5f, 0.0f}, 0.5f, {0.2f, 0.6f, 1.0f, 1.0f}}, {{0.5f, 0.5f, 0.5f, 0.0f}, 0.5f, {1.0f, 0.5f, 0.0f, 1.0f}}}},
};

/* ---- libkbase side: arena, queue, heap, shader BO, render target ---- */
struct fx {
   struct kb_ctx *ctx;
   struct kb_arena ar;
   struct kb_bo geo, shd, sync, rt, vb, prel;   /* prel: --loadstore compiled preload shaders */
   struct kb_tiler_heap heap;
   struct kb_queue q;
   unsigned nsubmit;
};
static struct fx F;
static const VkViewport *g_test_viewport;
static const char *g_viewport_case;
static uint32_t g_viewport_expected[2];

/* provoking-vertex test hook: the frame build allocates the sample table, then the tiler context (KB_TILER_CTX_SIZE), ..., the FBD (KB_FB_DESC_SIZE_ZS) */
static uint32_t *g_tctx;
static uint8_t *g_fbd;
static int g_after_smp;
static bool g_crc_fault_after_decision;
void mali_test_crc_after_decision(void);
void mali_test_crc_after_decision(void)
{
   if (g_crc_fault_after_decision) {
      g_crc_fault_after_decision = false;
      mali_crc_fault();
   }
}
static void *hw_alloc(void *u, size_t n, size_t al, uint64_t *va)
{
   void *p = kb_arena_alloc(&((struct fx *)u)->ar, n, al, va);
   if (n == sizeof kb_sample_positions) { g_after_smp = 1; return p; }
   if (g_after_smp && n == KB_TILER_CTX_SIZE) g_tctx = p;
   if (n == KB_FB_DESC_SIZE_ZS) g_fbd = p;
   g_after_smp = 0;
   return p;
}
static void hw_job_begin(void *u) { kb_arena_begin(&((struct fx *)u)->ar); }
static int hw_submit(void *u, const uint64_t *cs, unsigned n)
{
   struct fx *f = u;
   f->nsubmit++;
#if ARCH == 13
   if (g_viewport_case) {
      uint32_t regs[2] = {0, 0};
      unsigned seen = 0, runs = 0;
      for (unsigned i = 0; i < n; i++) {
         unsigned op = cs[i] >> 56, reg = (cs[i] >> 48) & 255;
         if (op == 2 && reg >= KB13_IDVS_VIEWPORT_HIGH && reg <= KB13_IDVS_VIEWPORT_HIGH + 1) {
            regs[reg - KB13_IDVS_VIEWPORT_HIGH] = (uint32_t)cs[i];
            seen |= 1u << (reg - KB13_IDVS_VIEWPORT_HIGH);
         }
         if (op == 12) {
            runs++;
            CHECK(seen == 3 && regs[0] == g_viewport_expected[0] && regs[1] == g_viewport_expected[1],
                  "viewport %s box (%u,%u)-(%u,%u), expected (%u,%u)-(%u,%u)", g_viewport_case,
                  regs[0] & 65535, regs[0] >> 16, regs[1] & 65535, regs[1] >> 16,
                  g_viewport_expected[0] & 65535, g_viewport_expected[0] >> 16,
                  g_viewport_expected[1] & 65535, g_viewport_expected[1] >> 16);
         }
      }
      CHECK(runs > 0, "viewport %s: no RUN_IDVS2", g_viewport_case);
   }
   /* v13 BOs are COHERENT_LOCAL: CPU->device MEM_SYNC before every submit (V13-NEXT2.md), as rung2_v13.h */
   struct kb_bo *bs[3] = {&f->ar.bo, &f->geo, &f->vb};
   for (int i = 0; i < 3; i++) {
      struct { uint64_t handle, user_addr, size; uint8_t type, pad[7]; } ms = {bs[i]->gpu_va, (uint64_t)(uintptr_t)bs[i]->cpu, bs[i]->size, 1, {0}};
      ioctl(kb_fd(f->ctx), _IOW(KBASE_IOCTL_TYPE, 15, ms), &ms);
   }
#endif
   return kb_queue_submit(&f->q, cs, n, KB_KICK_IOCTL);
}

/* ---- fake resolvers: handles are small integers, never dereferenced ---- */
static struct mali_compiled g_vs, g_fs;
static struct mali_imm g_vimm[4], g_fimm[4];
static unsigned g_vp_bytes = 20, g_fp_bytes = 16;

static int res_pipeline(VkPipeline p, struct mali_gfx_state *o)
{
   if ((uintptr_t)p != 1)
      return -1;
   memset(o, 0, sizeof *o);
   o->vs = &g_vs;
   o->fs = &g_fs;
   o->vs_va = F.shd.gpu_va;
   o->fs_va = F.shd.gpu_va + 512;
   o->nattr = 1;
   o->attr[0] = (struct mali_attr){KB_PIXFMT_RGBA32F, 0, 0, 16};
   o->depth_func = KB_FUNC_ALWAYS;
   return 0;
}
static VkImageView g_resolve_test_view;
static struct mali_crc_state *g_resolve_crc;
static struct mali_image *g_crc_image;
static struct mali_image *g_crc_msaa_image;
static VkImageView g_crc_msaa_view, g_crc_resolve_view;
static int res_view(VkImageView v, struct mali_cmd_target *o)
{
   if (v && v == g_crc_msaa_view) {
      *o = (struct mali_cmd_target){.va = g_crc_msaa_image->va, .row_stride = W * 4,
         .width = W, .height = H, .samples = 4, .surface_stride = W * H * 4};
      return 0;
   }
   if (v && v == g_crc_resolve_view)
      return res_view((VkImageView)(uintptr_t)1, o);
   if ((uintptr_t)v == 12) {
      *o = (struct mali_cmd_target){.va = F.rt.gpu_va, .row_stride = W * 4,
         .width = W, .height = H, .samples = 1};
      return 0;
   }
   if ((uintptr_t)v == 10 || (uintptr_t)v == 11) {
      bool dst = (uintptr_t)v == 11;
      *o = (struct mali_cmd_target){.va = F.rt.gpu_va, .row_stride = W * 4,
         .width = W, .height = H, .samples = dst ? 1 : 4,
         .crc_state = dst ? g_resolve_crc : NULL};
      return 0;
   }
   /* --loadstore attachment handles: 1 = RGBA8 colour, 2 = D32F depth, 3 = D32F + S8 (depth and stencil, separate plane VAs),
    * 4 = D24X8 (LOAD is unsupported but NONE is not). Handle 2 is also the D32 depth-only view of --extra logicOp-retained. */
   if ((uintptr_t)v == 5) { /* 4x colour: 64 x 32 */
      *o = (struct mali_cmd_target){.va = 0x100000, .row_stride = 256, .width = 64, .height = 32,
                                    .samples = 4, .surface_stride = 8192};
      return 0;
   }
   if ((uintptr_t)v == 6) { /* 4x S8: 64 x 48, with a padded sample plane */
      *o = (struct mali_cmd_target){.va = 0x200000, .row_stride = 64, .width = 64, .height = 48,
                                    .is_zs = true, .has_s = true, .s_va = 0x200000, .s_row_stride = 64,
                                    .samples = 4, .surface_stride = 3328, .s_surface_stride = 3328};
      return 0;
   }
   if ((uintptr_t)v == 7) { /* 4x depth, separate from the S8 target */
      *o = (struct mali_cmd_target){.va = 0x300000, .row_stride = 256, .width = 64, .height = 48,
                                    .zs_format = 1, .is_zs = true, .samples = 4, .surface_stride = 12288};
      return 0;
   }
   if ((uintptr_t)v == 8 || (uintptr_t)v == 9) {
      *o = (struct mali_cmd_target){.va = 0x300000, .row_stride = 256, .width = 63, .height = 47,
         .zs_format = (uintptr_t)v == 8 ? 2 : 1, .is_zs = true, .has_s = true,
         .s_va = 0x200000, .s_row_stride = 64, .samples = 4,
         .surface_stride = 12032, .s_surface_stride = 3072};
      return 0;
   }
   if ((uintptr_t)v == 1 || (g_resolve_test_view && v == g_resolve_test_view)) {
      *o = (struct mali_cmd_target){.va = F.rt.gpu_va, .row_stride = W * 4, .width = W, .height = H, .rt = NULL};
      if ((uintptr_t)v == 1 && g_crc_image) {
         o->va = g_crc_image->va;
         o->samples = 1;
         o->crc_va = g_crc_image->crc_bo.gpu_va;
         o->crc_row_stride = g_crc_image->crc_row_stride;
         o->crc_state = g_crc_image->crc_state;
      }
      return 0;
   }
   if ((uintptr_t)v == 2 || (uintptr_t)v == 3 || (uintptr_t)v == 4) {
      bool st = (uintptr_t)v == 3;
      *o = (struct mali_cmd_target){.va = F.rt.gpu_va, .row_stride = W * 4, .width = W, .height = H, .rt = NULL,
                                    .zs_format = (uintptr_t)v == 4 ? 2 : 1,   /* 4: D24X8, where LOAD is unsupported but NONE is not */
                                    .is_zs = true, .has_s = st, .s_va = st ? F.rt.gpu_va + 192 * 1024 : 0,
                                    .s_row_stride = st ? W : 0, .samples = 1};
      return 0;
   }
   return -1;
}
static int res_image(VkImage i, struct mali_cmd_target *o) {
   if (g_crc_image && i == mali_image_to_handle(g_crc_image))
      return res_view((VkImageView)(uintptr_t)1, o);
   return res_view((VkImageView)i, o);
}
static int res_shader(const struct vk_shader *s, const struct mali_compiled **c, uint64_t *va) { return -1; }
/* M15 write tracking: the fill/update case below needs a stand-in for the VkDeviceMemory behind a handle (the
 * mark path only compares pointers); NULL everywhere else, which is what the other cases rely on. */
static struct mali_memory *g_fake_buf_mem;
static struct mali_memory *res_buffer_mem(VkBuffer b) { (void)b; return g_fake_buf_mem; }
static const struct mali_cmd_res_ops k_res = {res_pipeline, res_view, res_image, res_shader,
                                              NULL, NULL, res_buffer_mem, NULL, NULL};

/* ---- Vulkan helpers (through the ICD's own dispatch) ---- */
static PFN_vkVoidFunction (*gipa)(VkInstance, const char *);
static PFN_vkGetDeviceProcAddr gdpa;
static VkDevice dev;
#define DFN(n) PFN_vk##n n = (PFN_vk##n)gdpa(dev, "vk" #n); if (!n) { printf("{\"error\":\"no vk" #n "\"}\n"); exit(1); }

static struct vk_buffer *make_buffer(uint64_t va, uint64_t size)
{
   struct mali_device *md = mali_device_from_handle(dev);
   struct vk_buffer *b = calloc(1, sizeof *b);
   VkBufferCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT};
   vk_buffer_init(&md->vk, b, &ci);
   b->device_address = va;
   b->size = size;
   return b;
}

static struct vk_command_buffer *new_cmd(VkCommandPool pool, VkCommandBuffer *h)
{
   DFN(AllocateCommandBuffers);
   DFN(BeginCommandBuffer);
   VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                     .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkResult r = AllocateCommandBuffers(dev, &ai, h);
   CHECK(r == VK_SUCCESS, "alloc cmd %d", r);
   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   r = BeginCommandBuffer(*h, &bi);
   CHECK(r == VK_SUCCESS, "begin %d", r);
   struct vk_command_buffer *vc = vk_command_buffer_from_handle(*h);
   vc->dynamic_graphics_state.rs.depth_clip_enable = VK_MESA_DEPTH_CLIP_ENABLE_NOT_CLAMP;   /* Vulkan default (no pipeline here to set it) */
   return vc;
}

static void
test_resolve_mismatched_view(VkCommandPool pool)
{
   struct mali_image src = {0}, dst = {0};
   src.vk.format = VK_FORMAT_R8G8B8A8_UNORM;
   src.vk.mip_levels = 1;
   dst.vk.format = VK_FORMAT_R8_UNORM;
   dst.vk.mip_levels = 1;
   struct mali_image_view sv = {0}, dv = {0};
   sv.vk.base.type = dv.vk.base.type = VK_OBJECT_TYPE_IMAGE_VIEW;
   sv.vk.image = &src.vk;
   sv.vk.view_format = VK_FORMAT_R8G8B8A8_UNORM;
   dv.vk.image = &dst.vk;
   dv.vk.view_format = VK_FORMAT_R8G8B8A8_UNORM;
   g_resolve_test_view = mali_image_view_to_handle(&sv);
   VkCommandBuffer cb;
   struct vk_command_buffer *vc = new_cmd(pool, &cb);
   struct mali_cmd_buffer *m = mali_cmd_buffer_from_vk(vc);
   VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = g_resolve_test_view, .resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT,
      .resolveImageView = mali_image_view_to_handle(&dv),
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, {W, H}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
   mali_CmdBeginRendering(cb, &ri);
   CHECK(!m->cur.resolve_1x && !m->cur.resolve_dst, "mismatched resolve was recorded");
   mali_CmdEndRendering(cb);
   DFN(EndCommandBuffer);
   CHECK(EndCommandBuffer(cb) == VK_SUCCESS && m->nframes == 1,
         "mismatched resolve must skip without recording a copy");
   struct mali_crc_state snap = {0};
   pthread_mutex_init(&snap.lock, NULL);
   atomic_init(&snap.dead, false);
   dst.vk.format = VK_FORMAT_R8G8B8A8_UNORM;
   dst.crc_state = &snap;
   vc = new_cmd(pool, &cb);
   mali_CmdBeginRendering(cb, &ri);
   CHECK(atomic_load(&snap.dead), "resolve destination CRC must die at recording");
   atomic_store(&snap.dead, false);
   g_resolve_crc = &snap;
   ca.imageView = (VkImageView)(uintptr_t)10;
   ca.resolveImageView = (VkImageView)(uintptr_t)11;
   ca.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   vc = new_cmd(pool, &cb);
   mali_CmdBeginRendering(cb, &ri);
   CHECK(atomic_load(&snap.dead), "inline MSAA resolve destination CRC must die at recording");
   g_resolve_crc = NULL;
   pthread_mutex_destroy(&snap.lock);
   g_resolve_test_view = VK_NULL_HANDLE;
}

static VkRenderingInfo rendering_info(VkRenderingAttachmentInfo *ca, bool clear)
{
   *ca = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = (VkImageView)(uintptr_t)1,
                                     .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                     .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   /* t_uniform clear colour: bytes 0x10,0x20,0x40,0x80 */
   ca->clearValue.color.float32[0] = 0x10 / 255.0f;
   ca->clearValue.color.float32[1] = 0x20 / 255.0f;
   ca->clearValue.color.float32[2] = 0x40 / 255.0f;
   ca->clearValue.color.float32[3] = 0x80 / 255.0f;
   return (VkRenderingInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {W, H}}, .layerCount = 1,
                            .colorAttachmentCount = 1, .pColorAttachments = ca};
}

static bool g_ops_in_pass;
static bool g_crc_clear_in_pass;
static uint64_t g_occ_va;   /* --m13: occlusion counter address set after BeginRendering (mali_cmd_set_occlusion) */

static void record_scene(VkCommandBuffer cb, const struct scene *sc, VkBuffer vbuf)
{
   DFN(CmdSetViewport);
   DFN(CmdSetViewportWithCount);
   DFN(CmdSetScissor);
   DFN(CmdBindVertexBuffers);
   DFN(CmdPushConstants);
   DFN(CmdDraw);
   DFN(CmdBindPipeline);
   VkRenderingAttachmentInfo ca;
   VkRenderingInfo ri = rendering_info(&ca, true);
   mali_CmdBeginRendering(cb, &ri);
   if (g_crc_clear_in_pass) {
      VkClearAttachment a = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
      VkClearRect rect = {.rect = {{0, 0}, {W, H}}, .layerCount = 1};
      mali_CmdClearAttachments(cb, 1, &a, 1, &rect);
   }
   if (g_occ_va)
      mali_cmd_set_occlusion(mali_cmd_buffer_from_vk(vk_command_buffer_from_handle(cb)), g_occ_va, MALI_OCC_MODE_COUNTER);
   CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)(uintptr_t)1);
   VkViewport vp = {0, 0, W, H, 0.0f, 1.0f};
   if (g_test_viewport)
      vp = *g_test_viewport;
   VkRect2D scr = {{0, 0}, {W, H}};
   if (g_test_viewport)
      CmdSetViewportWithCount(cb, 1, &vp);
   else
      CmdSetViewport(cb, 0, 1, &vp);
   CmdSetScissor(cb, 0, 1, &scr);
   VkDeviceSize off = 0;
   CmdBindVertexBuffers(cb, 0, 1, &vbuf, &off);
   for (unsigned i = 0; i < sc->nd; i++) {
      /* VS push block (scale/offset vec4 + z), FS push block (colour vec4): 20 and 16 bytes, like the t_uniform shaders */
      float vpush[5] = {sc->d[i].so[0], sc->d[i].so[1], sc->d[i].so[2], sc->d[i].so[3], sc->d[i].z};
      CmdPushConstants(cb, VK_NULL_HANDLE, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof vpush, vpush);
      CmdPushConstants(cb, VK_NULL_HANDLE, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof sc->d[i].col, sc->d[i].col);
      CmdDraw(cb, 3, 1, 0, 0);
   }
   if (g_ops_in_pass) {
      struct mali_op e = {.kind = MALI_OP_AVAIL, .va = F.vb.gpu_va + 448, .val = 1};
      mali_cmd_push_ops(mali_cmd_buffer_from_vk(vk_command_buffer_from_handle(cb)), &e, 1);
   }
   mali_CmdEndRendering(cb);
}

/* Check the record itself and expand onto dirty storage, including a full-width
 * record between short ones and a high-offset write surviving later low writes. */
static void
test_push_prefix(VkBuffer vb)
{
   DFN(CmdPushConstants);
   DFN(EndCommandBuffer);
   DFN(BeginCommandBuffer);
   DFN(CreateCommandPool);
   DFN(DestroyCommandPool);
   DFN(CmdDraw);
   VkCommandPool pool;
   VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   CHECK(CreateCommandPool(dev, &pci, NULL, &pool) == VK_SUCCESS, "push pool");
   VkCommandBuffer cb;
   struct mali_cmd_buffer *cmd = mali_cmd_buffer_from_vk(new_cmd(pool, &cb));
   uint32_t marker = 0xbada5510u;
   CmdPushConstants(cb, VK_NULL_HANDLE, VK_SHADER_STAGE_COMPUTE_BIT, 252, 4, &marker);
   CmdPushConstants(cb, VK_NULL_HANDLE, VK_SHADER_STAGE_FRAGMENT_BIT, 28, 4, &marker);
   record_scene(cb, &k_scenes[1], vb);
   CmdPushConstants(cb, VK_NULL_HANDLE, VK_SHADER_STAGE_VERTEX_BIT, 252, 4, &marker);
   record_scene(cb, &k_scenes[1], vb);
   CmdPushConstants(cb, VK_NULL_HANDLE, VK_SHADER_STAGE_FRAGMENT_BIT, 32, 4, &marker);
   record_scene(cb, &k_scenes[1], vb);
   CHECK(EndCommandBuffer(cb) == VK_SUCCESS && cmd->nframes == 3, "push frames %u", cmd->nframes);
   CHECK(sizeof(struct mali_bpush_short) == 64, "short push size");
   if (cmd->nframes != 3) {
      DestroyCommandPool(dev, pool, NULL);
      return;
   }
   for (unsigned f = 0; f < 3; f++) {
      CHECK(cmd->frames[f].ndraws == 2, "push draw count");
      for (unsigned i = 0; i < 2 && i < cmd->frames[f].ndraws; i++) {
         const struct mali_rec *r = &cmd->frames[f].draws[i];
         CHECK(r->short_push == (f == 0) && (r->dirty & MALI_D_PUSH), "push storage %u/%u", f, i);
         struct mali_draw x = {0};
         memset(x.push, 0xab, sizeof x.push);
         mali_draw_expand(&x, r);
         uint8_t expected[2][MALI_PUSH_MAX] = {0};
         const struct draw *d = &k_scenes[1].d[i];
         memcpy(expected[0], d->so, sizeof d->so);
         memcpy(expected[0] + 16, &d->z, sizeof d->z);
         memcpy(expected[1], d->col, sizeof d->col);
         memcpy(expected[1] + 28, &marker, 4);
         if (f >= 1)
            memcpy(expected[0] + 252, &marker, 4);
         if (f == 2)
            memcpy(expected[1] + 32, &marker, 4);
         CHECK(!memcmp(x.push, expected, sizeof expected), "push stage bytes %u/%u", f, i);
      }
   }

   /* Rerecord after a wide write. Model the XFB flags on the mock pipeline,
    * without changing the app push bytes or issuing any hardware work. */
   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   CHECK(BeginCommandBuffer(cb, &bi) == VK_SUCCESS, "push reset");
   cmd->vk.dynamic_graphics_state.rs.depth_clip_enable = VK_MESA_DEPTH_CLIP_ENABLE_NOT_CLAMP;
   record_scene(cb, &k_scenes[0], vb);
   VkRenderingAttachmentInfo ca;
   VkRenderingInfo ri = rendering_info(&ca, true);
   mali_CmdBeginRendering(cb, &ri);
   CmdDraw(cb, 3, 1, 0, 0);
   CmdDraw(cb, 3, 1, 0, 0);
   cmd->gfx.xfb = true;
   cmd->gfx.xfb_pc = 32;
   cmd->dirty |= MALI_D_PIPE;
   CmdDraw(cb, 3, 1, 0, 0);
   CmdDraw(cb, 3, 1, 0, 0);
   cmd->gfx.xfb = false;
   cmd->dirty |= MALI_D_PIPE;
   CmdDraw(cb, 3, 1, 0, 0);
   mali_CmdEndRendering(cb);
   CHECK(EndCommandBuffer(cb) == VK_SUCCESS && cmd->nframes == 2 && cmd->frames[1].ndraws == 5, "push reset frames");
   if (cmd->nframes == 2 && cmd->frames[1].ndraws == 5) {
      const struct mali_rec *r = cmd->frames[1].draws;
      CHECK(r[0].short_push && r[1].short_push && r[0].prefix == r[1].prefix &&
            !(r[1].dirty & MALI_D_PUSH), "reuse unchanged short push after reset");
      CHECK(!r[2].short_push && !r[3].short_push && (r[2].dirty & MALI_D_PUSH) &&
            (r[3].dirty & MALI_D_PUSH) && (r[3].dirty & MALI_D_PIPE), "refresh XFB state");
      CHECK(r[4].short_push && (r[4].dirty & MALI_D_PUSH), "restore app push after XFB");
   }
   DestroyCommandPool(dev, pool, NULL);
}

/* An actual bound, eligible image, with the existing fake view resolver and
 * command submission fixture. Run each case in a fresh process for counters. */
static void
test_crc_wiring(VkCommandPool pool, const char *route)
{
   DFN(CreateImage); DFN(GetImageMemoryRequirements); DFN(AllocateMemory);
   DFN(BindImageMemory); DFN(DestroyImage); DFN(FreeMemory); DFN(EndCommandBuffer);
   VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
   VkImage image = VK_NULL_HANDLE;
   CHECK(CreateImage(dev, &ci, NULL, &image) == VK_SUCCESS, "wiring image");
   if (!image) return;
   VkMemoryRequirements req;
   GetImageMemoryRequirements(dev, image, &req);
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size, .memoryTypeIndex = 0};
   VkDeviceMemory mem = VK_NULL_HANDLE;
   CHECK(AllocateMemory(dev, &ai, NULL, &mem) == VK_SUCCESS, "wiring memory");
   if (!mem) { DestroyImage(dev, image, NULL); return; }
   CHECK(BindImageMemory(dev, image, mem, 0) == VK_SUCCESS, "wiring bind");
   g_crc_image = mali_image_from_handle(image);
   CHECK(g_crc_image->crc_have, "wiring eligible CRC image");
   bool transfer = !strcmp(route, "copy_image") || !strcmp(route, "copy_buffer") ||
                   !strcmp(route, "blit") || !strcmp(route, "resolve") || !strcmp(route, "resolve_attachment");
   VkImage src = VK_NULL_HANDLE;
   VkDeviceMemory src_mem = VK_NULL_HANDLE;
   if (transfer && strcmp(route, "copy_buffer")) {
      ci.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      if (!strncmp(route, "resolve", 7)) ci.samples = VK_SAMPLE_COUNT_4_BIT;
      CHECK(CreateImage(dev, &ci, NULL, &src) == VK_SUCCESS, "source image");
      if (!src) goto cleanup;
      GetImageMemoryRequirements(dev, src, &req);
      ai.allocationSize = req.size;
      CHECK(AllocateMemory(dev, &ai, NULL, &src_mem) == VK_SUCCESS, "source memory");
      if (!src_mem) goto cleanup;
      CHECK(BindImageMemory(dev, src, src_mem, 0) == VK_SUCCESS, "source bind");
   }
   struct vk_buffer *vb = make_buffer(F.vb.gpu_va, sizeof k_pos);
   vb->usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
   VkCommandBuffer cb;
   struct vk_command_buffer *vc = new_cmd(pool, &cb);
   g_crc_clear_in_pass = !strcmp(route, "clear_attachments");
   record_scene(cb, &k_scenes[0], vk_buffer_to_handle(vb));
   g_crc_clear_in_pass = false;
   CHECK(EndCommandBuffer(cb) == VK_SUCCESS, "wiring full pass end");
   for (unsigned i = 0; i < 2; i++) {
      if (i && (transfer || !strcmp(route, "mrt") || !strcmp(route, "clear"))) {
         VkCommandBuffer route_cb;
         struct vk_command_buffer *route_vc = new_cmd(pool, &route_cb);
         if (!strcmp(route, "mrt")) {
            VkRenderingAttachmentInfo a[2];
            VkRenderingInfo ri = rendering_info(&a[0], true);
            a[1] = a[0];
            a[1].imageView = (VkImageView)(uintptr_t)12;
            ri.colorAttachmentCount = 2;
            mali_CmdBeginRendering(route_cb, &ri);
            mali_CmdEndRendering(route_cb);
         } else if (!strcmp(route, "clear")) {
            VkClearColorValue color = {0};
            VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            mali_CmdClearColorImage(route_cb, image, VK_IMAGE_LAYOUT_GENERAL, &color, 1, &range);
         } else if (!strcmp(route, "resolve_attachment")) {
            struct mali_image_view msaa = {0}, dst = {0};
            msaa.vk.base.type = dst.vk.base.type = VK_OBJECT_TYPE_IMAGE_VIEW;
            msaa.vk.image = &mali_image_from_handle(src)->vk;
            g_crc_msaa_image = mali_image_from_handle(src);
            dst.vk.image = &g_crc_image->vk;
            msaa.vk.view_format = dst.vk.view_format = VK_FORMAT_R8G8B8A8_UNORM;
            g_crc_msaa_view = mali_image_view_to_handle(&msaa);
            g_crc_resolve_view = mali_image_view_to_handle(&dst);
            VkRenderingAttachmentInfo a;
            VkRenderingInfo ri = rendering_info(&a, true);
            a.imageView = g_crc_msaa_view;
            a.resolveImageView = g_crc_resolve_view;
            a.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            mali_CmdBeginRendering(route_cb, &ri);
            CHECK(atomic_load(&g_crc_image->crc_state->dead), "MSAA resolve killed at BeginRendering");
            mali_CmdEndRendering(route_cb);
            g_crc_msaa_view = g_crc_resolve_view = VK_NULL_HANDLE;
            g_crc_msaa_image = NULL;
         } else {
            VkImageSubresourceLayers sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            if (!strcmp(route, "copy_image")) {
               DFN(CmdCopyImage);
               VkImageCopy r = {.srcSubresource = sub,
                  .dstSubresource = sub, .extent = {1, 1, 1}};
               CmdCopyImage(route_cb, src, VK_IMAGE_LAYOUT_GENERAL, image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
            } else if (!strcmp(route, "copy_buffer")) {
               DFN(CmdCopyBufferToImage);
               VkBufferImageCopy r = {.imageSubresource = sub, .imageExtent = {1, 1, 1}};
               CmdCopyBufferToImage(route_cb, vk_buffer_to_handle(vb), image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
            } else if (!strcmp(route, "blit")) {
               VkImageBlit2 r = {.sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2, .srcSubresource = sub,
                  .dstSubresource = sub, .srcOffsets = {{0, 0, 0}, {1, 1, 1}},
                  .dstOffsets = {{0, 0, 0}, {1, 1, 1}}};
               VkBlitImageInfo2 info = {.sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2, .srcImage = src,
                  .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL, .dstImage = image, .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL,
                  .regionCount = 1, .pRegions = &r, .filter = VK_FILTER_NEAREST};
               mali_CmdBlitImage2(route_cb, &info);
            } else {
               VkImageResolve2 r = {.sType = VK_STRUCTURE_TYPE_IMAGE_RESOLVE_2, .srcSubresource = sub,
                  .dstSubresource = sub, .extent = {1, 1, 1}};
               VkResolveImageInfo2 info = {.sType = VK_STRUCTURE_TYPE_RESOLVE_IMAGE_INFO_2, .srcImage = src,
                  .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL, .dstImage = image, .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL,
                  .regionCount = 1, .pRegions = &r};
               mali_CmdResolveImage2(route_cb, &info);
            }
         }
         CHECK(EndCommandBuffer(route_cb) == VK_SUCCESS, "route end");
         CHECK(mali_cmd_submit(route_vc) == VK_SUCCESS, "route submit");
         vc = new_cmd(pool, &cb);
         record_scene(cb, &k_scenes[0], vk_buffer_to_handle(vb));
         CHECK(EndCommandBuffer(cb) == VK_SUCCESS, "post-route full pass end");
      }
      g_fbd = NULL;
      CHECK(mali_cmd_submit(vc) == VK_SUCCESS && g_fbd, "wiring submit %u", i);
      if (g_fbd) {
         uint32_t flags; memcpy(&flags, g_fbd + 12 * 4, sizeof flags);
         uint32_t expected = i && (transfer || !strcmp(route, "mrt") || !strcmp(route, "clear")) ? 0 : (3u << 30);
         CHECK((flags & (3u << 30)) == expected, "%s flags %u", route, i);
      }
   }
   FILE *log = tmpfile(); int saved = dup(STDERR_FILENO);
   CHECK(log && saved >= 0, "wiring counter capture");
   if (log && saved >= 0) {
      fflush(stderr); dup2(fileno(log), STDERR_FILENO); mali_crc_dead_print();
      fflush(stderr); dup2(saved, STDERR_FILENO); close(saved);
      rewind(log); char line[1024] = {0}; if (!fgets(line, sizeof line, log)) line[0] = '\0';
      CHECK(strstr(line, !strcmp(route, "mrt") ? "dead_by_mrt=1" : "dead_by_mrt=0"), "wiring counter %s", line);
      CHECK(strstr(line, !strcmp(route, "clear") ? "dead_by_clear=1" : "dead_by_clear=0"), "wiring counter %s", line);
      if (transfer) {
         const char *key = !strncmp(route, "copy_", 5) ? "dead_by_copy=1" :
                           !strcmp(route, "blit") ? "dead_by_blit=1" : "dead_by_resolve=1";
         CHECK(strstr(line, key), "transfer CRC counter %s", line);
      }
      if (!transfer && strcmp(route, "mrt") && strcmp(route, "clear")) {
         for (const char *p = line; (p = strstr(p, "dead_by_")); p++) {
            const char *eq = strchr(p, '=');
            CHECK(eq && strtoull(eq + 1, NULL, 10) == 0, "positive CRC counter %s", line);
         }
      }
      fclose(log);
   }
   vk_buffer_finish(vb);
   free(vb);
cleanup:
   g_crc_image = NULL;
   if (src) DestroyImage(dev, src, NULL);
   if (src_mem) FreeMemory(dev, src_mem, NULL);
   DestroyImage(dev, image, NULL);
   FreeMemory(dev, mem, NULL);
}

struct gate_read_submit {
   PFN_vkQueueSubmit submit;
   VkQueue queue;
   VkSubmitInfo info;
   pthread_mutex_t lock;
   pthread_cond_t cv;
   bool done;
   VkResult result;
};

static void *
gate_read_worker(void *arg)
{
   struct gate_read_submit *t = arg;
   VkResult r = t->submit(t->queue, 1, &t->info, VK_NULL_HANDLE);
   pthread_mutex_lock(&t->lock);
   t->result = r;
   t->done = true;
   pthread_cond_signal(&t->cv);
   pthread_mutex_unlock(&t->lock);
   return NULL;
}

/* A protected CPU indirect argument page traps any read before its producer
 * makes the data available. Exercise both this submit's wait and a gate left
 * behind by an earlier, GPU-only submission. */
static void
test_gate_cpu_read(VkCommandPool pool, VkBuffer vb)
{
   DFN(GetDeviceQueue);
   DFN(CreateSemaphore);
   DFN(ImportSemaphoreFdKHR);
   DFN(DestroySemaphore);
   DFN(QueueSubmit);
   DFN(QueueWaitIdle);
   DFN(EndCommandBuffer);
   VkQueue queue;
   GetDeviceQueue(dev, 0, 0, &queue);
   long page_size = sysconf(_SC_PAGESIZE);
   uint32_t *args = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   CHECK(args != MAP_FAILED, "argument mapping");
   if (args == MAP_FAILED) return;
   VkCommandBuffer cpu, gpu;
   struct mali_cmd_buffer *c = mali_cmd_buffer_from_vk(new_cmd(pool, &cpu));
   record_scene(cpu, &k_scenes[0], vb);
   CHECK(c->nframes == 1 && c->frames[0].ndraws == 1, "recorded CPU frame");
   struct mali_rec *draw = &c->frames[0].draws[0];
   draw->ind = (const uint8_t *)args;
   draw->ind_n = 1;
   draw->ind_stride = 16;
   mali_frame_note_rec(&c->frames[0], draw);
   CHECK(c->frames[0].any_ind_cpu, "CPU indirect path");
   CHECK(EndCommandBuffer(cpu) == VK_SUCCESS, "end CPU cmd");
   new_cmd(pool, &gpu);
   record_scene(gpu, &k_scenes[0], vb);
   CHECK(EndCommandBuffer(gpu) == VK_SUCCESS, "end GPU cmd");
   for (int previous = 0; previous < 2; previous++) {
      int fd = eventfd(0, EFD_CLOEXEC);
      VkSemaphore sem;
      VkSemaphoreCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      CHECK(fd >= 0 && CreateSemaphore(dev, &ci, NULL, &sem) == VK_SUCCESS, "gate semaphore");
      int imported = dup(fd);
      VkImportSemaphoreFdInfoKHR ii = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
         .semaphore = sem, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
         .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, .fd = imported};
      CHECK(imported >= 0 && ImportSemaphoreFdKHR(dev, &ii) == VK_SUCCESS, "import gate");
      VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      if (previous) {
         struct gate_read_submit gt = {.submit = QueueSubmit, .queue = queue,
            .lock = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER,
            .info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
                     .pWaitSemaphores = &sem, .pWaitDstStageMask = &stage,
                     .commandBufferCount = 1, .pCommandBuffers = &gpu}};
         pthread_t gpu_thread;
         CHECK(!pthread_create(&gpu_thread, NULL, gate_read_worker, &gt), "GPU submit thread");
         struct timespec deadline;
         clock_gettime(CLOCK_REALTIME, &deadline);
         deadline.tv_nsec += 200000000;
         if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
         pthread_mutex_lock(&gt.lock);
         while (!gt.done && pthread_cond_timedwait(&gt.cv, &gt.lock, &deadline) == 0) {}
         bool async = gt.done;
         pthread_mutex_unlock(&gt.lock);
         if (!async) {
            uint64_t one = 1;
            if (write(fd, &one, sizeof(one)) < 0) {}
         }
         pthread_join(gpu_thread, NULL);
         CHECK(async && gt.result == VK_SUCCESS, "GPU-only submit must return asynchronously");
         pthread_cond_destroy(&gt.cv);
         pthread_mutex_destroy(&gt.lock);
         if (!async) return;
      }
      CHECK(!mprotect(args, page_size, PROT_NONE), "protect CPU arguments");
      struct gate_read_submit t = {.submit = QueueSubmit, .queue = queue,
         .lock = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER,
         .info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = previous ? 0 : 1,
                  .pWaitSemaphores = &sem, .pWaitDstStageMask = &stage,
                  .commandBufferCount = 1, .pCommandBuffers = &cpu}};
      pthread_t th;
      CHECK(!pthread_create(&th, NULL, gate_read_worker, &t), "CPU submit thread");
      struct timespec deadline;
      clock_gettime(CLOCK_REALTIME, &deadline);
      deadline.tv_nsec += 200000000;
      if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
      pthread_mutex_lock(&t.lock);
      while (!t.done && pthread_cond_timedwait(&t.cv, &t.lock, &deadline) == 0) {}
      bool early = t.done;
      pthread_mutex_unlock(&t.lock);
      CHECK(!mprotect(args, page_size, PROT_READ | PROT_WRITE), "unprotect CPU arguments");
      args[0] = 3; args[1] = 1; args[2] = args[3] = 0;
      uint64_t one = 1;
      CHECK(write(fd, &one, sizeof(one)) == sizeof(one), "producer signal");
      pthread_join(th, NULL);
      CHECK(!early && t.result == VK_SUCCESS, "CPU read ran before gate, previous=%d", previous);
      CHECK(QueueWaitIdle(queue) == VK_SUCCESS, "queue idle");
      pthread_cond_destroy(&t.cv);
      pthread_mutex_destroy(&t.lock);
      DestroySemaphore(dev, sem, NULL);
      close(fd);
   }
   munmap(args, page_size);
   printf("{\"test\":\"gate_cpu_read\",\"pass\":%s}\n", g_fail ? "false" : "true");
}

/* Exercise the real setters and snapshots without submitting the mock descriptor
 * handles. The next record must also stand alone after a skipped indirect draw. */
static void
test_bind_snapshots(VkCommandPool pool, VkBuffer vb)
{
   DFN(CmdBindVertexBuffers);
   DFN(CmdBindDescriptorSets);
   DFN(CmdDraw);
   DFN(EndCommandBuffer);
   VkCommandBuffer cb;
   struct mali_cmd_buffer *cmd = mali_cmd_buffer_from_vk(new_cmd(pool, &cb));
   record_scene(cb, &k_scenes[0], vb);
   VkRenderingAttachmentInfo ca;
   VkRenderingInfo ri = rendering_info(&ca, true);
   mali_CmdBeginRendering(cb, &ri);
   struct mali_dsl layout = {.dyn_count = 1};
   struct mali_dyn_buf dyn = {.va = 0x20000, .size = 128};
   struct mali_dset a = {.va = 0x10000, .bytes = 32, .arch = ARCH};
   struct mali_dset b = {.va = 0x11000, .bytes = 64, .arch = ARCH, .layout = &layout, .dyn = &dyn};
   a.base.type = b.base.type = VK_OBJECT_TYPE_DESCRIPTOR_SET;
   VkDescriptorSet set = mali_dset_to_handle(&a);
   CmdDraw(cb, 3, 1, 0, 0);
   CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_NULL_HANDLE, 0, 1, &set, 0, NULL);
   CmdDraw(cb, 3, 1, 0, 0);
   VkDeviceSize off = 4;
   CmdBindVertexBuffers(cb, 0, 1, &vb, &off);
   CmdDraw(cb, 3, 1, 0, 0);
   set = mali_dset_to_handle(&b);
   for (unsigned i = 0; i < 3; i++) {
      uint32_t offset = i ? 16 : 0;
      CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_NULL_HANDLE, 0, 1, &set, 1, &offset);
      CmdDraw(cb, 3, 1, 0, 0);
   }
   off = 8;
   CmdBindVertexBuffers(cb, 0, 1, &vb, &off);
   CmdDraw(cb, 3, 1, 0, 0);
   mali_CmdEndRendering(cb);
   CHECK(EndCommandBuffer(cb) == VK_SUCCESS && cmd->nframes == 2 && cmd->frames[1].ndraws == 7, "binding frames");
   if (cmd->nframes != 2 || cmd->frames[1].ndraws != 7)
      return;
   const struct mali_rec *r = cmd->frames[1].draws;
   CHECK(!r[0].dyn && !r[1].dyn && !r[2].dyn, "no empty dynamic blocks");
   CHECK(r[0].vb == r[1].vb && r[0].sets != r[1].sets, "sets only");
   CHECK(r[1].vb != r[2].vb && r[1].sets == r[2].sets, "vertex only");
   CHECK(r[2].vb == r[3].vb && r[2].sets != r[3].sets && r[3].dyn, "dynamic count");
   CHECK(r[3].sets == r[4].sets && r[3].dyn != r[4].dyn && r[4].dyn == r[5].dyn, "dynamic offsets");
   CHECK(r[5].vb != r[6].vb && r[5].sets == r[6].sets && r[5].dyn == r[6].dyn, "retain dynamic data");
   struct mali_draw x = {0};
   for (unsigned i = 0; i < 7; i++) {
      mali_draw_expand(&x, &r[i]);
      CHECK(x.vb_va[0] == F.vb.gpu_va + (i < 2 ? 0 : i < 6 ? 4 : 8), "expanded vertex %u", i);
      CHECK(x.nsets == (i != 0) && x.ndyn == (i >= 3), "expanded counts %u", i);
      if (i)
         CHECK(x.set_va[0] == (i < 3 ? a.va : b.va) && x.set_bytes[0] == (i < 3 ? a.bytes : b.bytes), "expanded set %u", i);
      if (i >= 3) {
         struct mali_hw_desc expected;
         mali_dyn_buf_pack(ARCH, &expected, &dyn, i == 3 ? 0 : 16);
         CHECK(!memcmp(x.dyn_desc[0], expected.w, sizeof expected.w), "expanded dyn %u", i);
      }
   }
   /* A count buffer can make an entire indirect record disappear before
    * its first command. Both the initial state and later changes must survive. */
   const uint32_t zero = 0, args[] = {3, 1, 0, 0};
   struct mali_rec records[7];
   memcpy(records, r, sizeof records);
   for (unsigned i = 0; i < 6; i++) {
      records[i].ind = (const uint8_t *)args;
      records[i].ind_stride = sizeof args;
      records[i].ind_n = 1;
      records[i].ind_count = &zero;
   }
   struct mali_frame expanded = {.draws = records, .ndraws = 7};
   int rc = mali_cmd_expand_indirect(&expanded);
   CHECK(!rc && expanded.ndraws == 1, "expand skipped counts");
   if (rc)
      return;
   if (expanded.ndraws == 1) {
      CHECK(expanded.draws[0].dirty == MALI_D_ALL, "carry skipped draw state");
      struct mali_draw replay = {0};
      mali_draw_expand(&replay, &expanded.draws[0]);
      CHECK(replay.vb_va[0] == x.vb_va[0] && replay.set_va[0] == x.set_va[0] &&
            replay.ndyn == 1 && !memcmp(replay.dyn_desc[0], x.dyn_desc[0], sizeof x.dyn_desc[0]), "binding carry");
   }
   free(expanded.draws);
}

/* scene with an op (SYNC_SET32 availability, the EndQuery op) recorded inside the render pass: it must retire after the pass frame */
static void record_scene_ops(VkCommandBuffer cb, const struct scene *sc, VkBuffer vbuf)
{
   g_ops_in_pass = true;
   record_scene(cb, sc, vbuf);
   g_ops_in_pass = false;
}

static void fill_compiled(void)
{
   memset(&g_vs, 0, sizeof g_vs);
   memset(&g_fs, 0, sizeof g_fs);
   g_vs.arch = g_fs.arch = ARCH;
   g_vs.bin = (uint8_t *)vs_uni_bin;
   g_vs.bin_size = VS_UNI_SIZE;
   g_vs.work_reg_count = VS_UNI_WORK_REG_COUNT;
   g_vs.preload = VS_UNI_PRELOAD;
   g_vs.fau_count = VS_UNI_FAU_COUNT;
   g_vs.fau_reserved = VS_UNI_FAU_RESERVED;
   g_vs.nimm = VS_UNI_NIMM;
   g_vs.push_const_bytes = g_vp_bytes;
   g_vs.vs_secondary_enable = VS_UNI_SECONDARY_ENABLE;
   g_vs.vs_secondary_offset = VS_UNI_SECONDARY_OFFSET;
   g_vs.vs_secondary_work_reg_count = VS_UNI_SECONDARY_WORK_REG_COUNT;
   g_vs.vs_secondary_preload = VS_UNI_SECONDARY_PRELOAD;
   g_vs.generic_size_B = VS_UNI_GENERIC_SIZE_B;
   for (unsigned i = 0; i < VS_UNI_NIMM; i++)
      g_vimm[i] = (struct mali_imm){vs_uni_imm[i][0], vs_uni_imm[i][1]};
   g_vs.imm = g_vimm;
   g_fs.bin = (uint8_t *)fs_uni_bin;
   g_fs.fs_can_fpk = 1;   /* uni.frag only writes colour; it has no discard, coverage or Z/S output */
   g_fs.bin_size = FS_UNI_SIZE;
   g_fs.work_reg_count = FS_UNI_WORK_REG_COUNT;
   g_fs.preload = FS_UNI_PRELOAD;
   g_fs.fau_count = FS_UNI_FAU_COUNT;
   g_fs.fau_reserved = FS_UNI_FAU_RESERVED;
   g_fs.nimm = FS_UNI_NIMM;
   g_fs.push_const_bytes = g_fp_bytes;
   g_fs.imm = g_fimm;
}

static int setup_kb(void)
{
   int r = kb_open(&F.ctx, NULL);
   if (r) { printf("{\"error\":\"kb_open %d %s\"}\n", r, kb_last_error()); return -1; }
#if ARCH == 13
   kb_bo_extra_flags = 0x800;
#endif
   int e = kb_bo_alloc(F.ctx, 64 * 1024, KB_BO_GPU_RD | KB_BO_GPU_WR, &F.ar.bo);
   e |= kb_bo_alloc(F.ctx, 4096 + 65536, KB_BO_GPU_RD | KB_BO_GPU_WR, &F.geo);
   e |= kb_bo_alloc(F.ctx, 4096, KB_BO_GPU_RD | KB_BO_GPU_EX, &F.shd);
   e |= kb_bo_alloc(F.ctx, 4096, KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, &F.sync);
   e |= kb_bo_alloc(F.ctx, W * H * 4, KB_BO_GPU_RD | KB_BO_GPU_WR, &F.rt);
   e |= kb_bo_alloc(F.ctx, 4096, KB_BO_GPU_RD | KB_BO_GPU_WR, &F.vb);
   e |= kb_bo_alloc(F.ctx, 64 * 1024, KB_BO_GPU_RD | KB_BO_GPU_EX, &F.prel);   /* --loadstore: mali_meta preload binaries */
   if (e) { printf("{\"error\":\"bo alloc\"}\n"); return -1; }
   memset(F.sync.cpu, 0, 4096);
   memset(F.geo.cpu, 0, 4096 + 65536);
   memset(F.shd.cpu, 0, 4096);
   memcpy(F.shd.cpu, vs_uni_bin, VS_UNI_SIZE);
   memcpy((char *)F.shd.cpu + 512, fs_uni_bin, FS_UNI_SIZE);
   memcpy(F.vb.cpu, k_pos, sizeof k_pos);
   if (kb_queue_create(F.ctx, NULL, &F.q)) { printf("{\"error\":\"queue\"}\n"); return -1; }
   if (kb_tiler_heap_create(F.ctx, 2u << 20, 1, 4, &F.heap)) { printf("{\"error\":\"heap\"}\n"); return -1; }
   return 0;
}

static int hw_submit_multi(void *u, const uint64_t *cs, unsigned n, unsigned nframes) { ((struct fx *)u)->nsubmit += nframes - 1; return hw_submit(u, cs, n); }   /* nsubmit counts frames */
static void hw_drain(void *u) { (void)u; }   /* fake submits are synchronous */

static struct mali_hw make_hw(void)
{
   struct mali_hw hw = {.user = &F, .alloc = hw_alloc, .job_begin = hw_job_begin, .submit = hw_submit, .submit_multi = hw_submit_multi, .drain = hw_drain};
   hw.env = (struct mali_env){.arch = ARCH,
#if ARCH == 13
                              .hmask = 0, .tile_log2 = 12, .tf_or = 0x40000,
#else
                              .hmask = 0xfe,
#endif
                              .slot = 3,
                              .heap_ctx_va = F.heap.ctx_va, .heap_first_chunk_va = F.heap.first_chunk_va,
                              .heap_chunk_size = F.heap.chunk_size, .geo_cpu = F.geo.cpu, .geo_va = F.geo.gpu_va,
                              .sync_va = F.sync.gpu_va};
   return hw;
}

static struct {
   const uint64_t *words[2];
   unsigned counts[2], submits, drains;
   uint32_t args[4];
} drain_spy;

static int
spy_submit_drain_batch(void *u, const uint64_t *words, unsigned count, unsigned frames)
{
   (void)u;
   unsigned index = drain_spy.submits++;
   CHECK(index < 2 && drain_spy.drains == index, "prefix must submit before drain and suffix after it");
   CHECK(frames == 1, "drain batch %u frame count=%u", index, frames);
   if (index < 2)
      CHECK(count == drain_spy.counts[index] && !memcmp(words, drain_spy.words[index], count * sizeof *words),
            "drain batch %u differs from expected frame, words=%u expected=%u", index, count, drain_spy.counts[index]);
   return 0;
}

static void
spy_drain_batch(void *u)
{
   (void)u;
   CHECK(drain_spy.submits == 1 && drain_spy.drains == 0, "drain must follow exactly one prefix submit");
   drain_spy.drains++;
   /* The producer's arguments become visible at retirement. Before drain
    * they specify an empty draw, which would change the suffix words. */
   drain_spy.args[0] = 6;
   drain_spy.args[1] = 1;
}

static void
test_submit_drain(const struct mali_frame *prefix, const struct mali_frame *invalid)
{
   struct mali_hw hw = make_hw();
   const struct kb_arena saved = F.ar;
   struct mali_frame batch[] = {*prefix, *prefix, *invalid};
   struct mali_rec direct = prefix->draws[0];
   direct.count = 6;
   direct.instance_count = 1;
   batch[1].draws = &direct;

   uint64_t *expected[2] = {0};
   memset(&drain_spy, 0, sizeof drain_spy);
   hw_job_begin(&F);
   int rc = mali_frame_build(&hw, &batch[0], &expected[0], &drain_spy.counts[0]);
   if (!rc)
      rc = mali_frame_build(&hw, &batch[1], &expected[1], &drain_spy.counts[1]);
   CHECK(!rc && drain_spy.counts[0] && drain_spy.counts[1], "drain reference builds rc=%d", rc);
   if (rc || !drain_spy.counts[0] || !drain_spy.counts[1])
      goto out;
   drain_spy.words[0] = expected[0];
   drain_spy.words[1] = expected[1];

   struct mali_rec indirect = prefix->draws[0];
   indirect.ind = (const uint8_t *)drain_spy.args;
   indirect.ind_n = 1;
   indirect.ind_stride = sizeof drain_spy.args;
   batch[1].draws = &indirect;
   mali_frame_note_rec(&batch[1], &indirect);
   CHECK(batch[1].any_ind_cpu, "drain test must use CPU indirect expansion");

   struct mali_hw spy = hw;
   spy.submit_multi = spy_submit_drain_batch;
   spy.drain = spy_drain_batch;
   mali_cmd_set_hw(&spy);
   for (unsigned late_error = 0; late_error < 2; late_error++) {
      F.ar = saved;
      memset(drain_spy.args, 0, sizeof drain_spy.args);
      drain_spy.submits = drain_spy.drains = 0;
      struct mali_cmd_buffer cmd = {.frames = batch, .nframes = 2 + late_error};
      VkResult result = mali_cmd_submit(&cmd.vk);
      VkResult want = late_error ? VK_ERROR_FEATURE_NOT_PRESENT : VK_SUCCESS;
      CHECK(result == want && drain_spy.submits == 2 - late_error && drain_spy.drains == 1,
            "drain batch late_error=%u result=%d submits=%u drains=%u",
            late_error, result, drain_spy.submits, drain_spy.drains);
   }
   mali_cmd_set_hw(&hw);
out:
   F.ar = saved;
   free(expected[0]);
   free(expected[1]);
}

static void
test_frame_append(void)
{
   enum { frames = 16 };
   struct mali_hw hw = make_hw();
   struct mali_frame f = {.width = W, .height = H, .area = {0, 0, W, H}, .has_colour = true, .samples = 1};
   f.colour.va = F.rt.gpu_va;
   f.colour.row_stride = W * 4;
   struct mali_draw d = {.gfx = {.vs = &g_vs, .fs = &g_fs, .prim = 8, .samples = 1},
                         .count = 3, .instance_count = 1};
   int rc = mali_frame_add_draw(&f, &d);
   CHECK(!rc, "append test draw setup");
   if (rc)
      return;

   /* Use identical descriptor addresses so even MOVEs of equal values in
    * successive frames must be present in each frame's byte comparison. */
   const struct kb_arena saved = F.ar;
   uint64_t *ref[frames] = {0};
   unsigned count[frames] = {0};
   struct mali_cs_buffer buf = {0};
   realloc_calls = 0;
   count_realloc = true;
   for (unsigned i = 0; i < frames; i++) {
      F.ar = saved;
      hw_job_begin(&F);
      rc = mali_frame_build(&hw, &f, &ref[i], &count[i]);
      CHECK(!rc && count[i], "standalone frame %u rc=%d", i, rc);
      if (rc || !count[i])
         goto out;
   }
   unsigned standalone_calls = realloc_calls;
   realloc_calls = 0;
   for (unsigned pass = 0; pass < 2; pass++) {
      unsigned offset = 0;
      buf.count = 0;
      for (unsigned i = 0; i < frames; i++) {
         F.ar = saved;
         hw_job_begin(&F);
         rc = mali_frame_append(&hw, &f, &buf);
         CHECK(!rc && buf.count == offset + count[i], "append frame %u rc=%d", i, rc);
         if (rc || buf.count != offset + count[i])
            goto out;
         CHECK(!memcmp(buf.words + offset, ref[i], count[i] * sizeof *buf.words),
               "frame %u bytes differ from standalone build", i);
         offset += count[i];
      }
      if (!pass) {
         CHECK(realloc_calls > 0 && realloc_calls < standalone_calls, "append should reduce CS realloc calls");
         printf("{\"test\":\"frame_append\",\"arch\":%d,\"standalone_growth\":%u,\"append_growth\":%u}\n",
                ARCH, standalone_calls, realloc_calls);
         realloc_calls = 0;
      } else {
         CHECK(!realloc_calls, "rewound stream should reuse all storage");
      }
   }

   /* Fill the available capacity with committed words to force growth on
    * the next frame's first instruction. */
   uint64_t *words = buf.words;
   unsigned capacity = buf.capacity;
   for (unsigned i = buf.count; i < capacity; i++)
      words[i] = i;
   buf.count = capacity;
   F.ar = saved;
   hw_job_begin(&F);
   fail_realloc = true;
   rc = mali_frame_append(&hw, &f, &buf);
   fail_realloc = false;
   CHECK(rc == MALI_FRAME_APPEND_HOST_OOM && buf.words == words && buf.count == capacity &&
         buf.capacity == capacity && realloc_calls == 1, "failed realloc must preserve buffer and stop emission");

   uint64_t *standalone = NULL;
   unsigned standalone_count = 0;
   F.ar = saved;
   hw_job_begin(&F);
   fail_realloc = true;
   rc = mali_frame_build(&hw, &f, &standalone, &standalone_count);
   fail_realloc = false;
   CHECK(rc == -ENOMEM && !standalone && !standalone_count, "standalone host allocation failure must return -ENOMEM");
   free(standalone);

   /* Invalid CPU indices fail after the frame head has emitted and grown
    * the buffer. The prefix must survive even if realloc moved it. */
   struct mali_frame invalid = f;
   struct mali_rec bad_draw = f.draws[0];
   struct mali_bpipe bad_pipe = *bad_draw.pipe;
   bad_pipe.gfx.poly_mode = 1;
   bad_draw.pipe = &bad_pipe;
   bad_draw.indexed = true;
   bad_draw.index_size = 4;
   bad_draw.index_va = 4096;
   invalid.draws = &bad_draw;
   F.ar = saved;
   hw_job_begin(&F);
   rc = mali_frame_append(&hw, &invalid, &buf);
   CHECK(rc == -EINVAL && buf.count == capacity && buf.capacity > capacity,
         "late build failure must retain grown allocation without committing words rc=%d", rc);
   unsigned offset = 0;
   for (unsigned i = 0; i < frames; i++) {
      CHECK(!memcmp(buf.words + offset, ref[i], count[i] * sizeof *buf.words), "failed append corrupted frame %u", i);
      offset += count[i];
   }
   for (unsigned i = offset; i < capacity; i++)
      CHECK(buf.words[i] == i, "failed append corrupted prefix word %u", i);

   struct mali_cs_buffer oversized = buf;
   unsigned limit = UINT_MAX / sizeof *buf.words;
   oversized.count = oversized.capacity = limit;
   F.ar = saved;
   hw_job_begin(&F);
   realloc_calls = 0;
   CHECK(mali_frame_append(&hw, &f, &oversized) == -EOVERFLOW &&
         oversized.words == buf.words && oversized.count == limit &&
         oversized.capacity == limit && !realloc_calls, "overflow must preserve buffer without allocating");

   struct mali_frame batch[] = {f, invalid};
   struct mali_cmd_buffer cmd = {.frames = batch, .nframes = 2};
   F.ar = saved;
   unsigned submitted = F.nsubmit;
   VkResult result = mali_cmd_submit(&cmd.vk);
   CHECK(result == VK_ERROR_FEATURE_NOT_PRESENT && F.nsubmit == submitted,
         "failed frame must discard pending batch, result=%d", result);

   struct mali_frame growth_batch[frames];
   for (unsigned i = 0; i < frames; i++)
      growth_batch[i] = f;
   cmd.frames = growth_batch;
   cmd.nframes = frames;
   F.ar = saved;
   populated_realloc_failures = 0;
   fail_populated_realloc = true;
   result = mali_cmd_submit(&cmd.vk);
   fail_populated_realloc = false;
   CHECK(populated_realloc_failures == 1 && result == VK_ERROR_OUT_OF_HOST_MEMORY &&
         F.nsubmit == submitted, "populated CS growth failure must report host OOM without submission, result=%d", result);

   F.ar = saved;
   F.ar.bo.size = 0;
   result = mali_cmd_submit(&cmd.vk);
   CHECK(result == VK_ERROR_OUT_OF_DEVICE_MEMORY && F.nsubmit == submitted,
         "descriptor arena failure must report device OOM without submission, result=%d", result);
   F.ar = saved;
   test_submit_drain(&f, &invalid);
out:
   count_realloc = false;
   F.ar = saved;
   free(buf.words);
   for (unsigned i = 0; i < frames; i++)
      free(ref[i]);
   mali_frame_finish(&f);
}

static void
test_null_index_poly(void)
{
   struct mali_hw hw = make_hw();
   for (unsigned mode = 1; mode <= 2; mode++) {
      struct mali_draw d = {0}, out;
      d.gfx.vs = &g_vs; d.gfx.fs = &g_fs;
      d.gfx.poly_mode = mode; d.gfx.poly_prim = 8;
      d.indexed = true; d.index_null = true; d.index_va = 4096;
      d.index_size = 4; d.first_index = 7; d.count = 3; d.instance_count = 1;
      struct mali_frame f = {.width = W, .height = H, .area = {0, 0, W, H},
                             .has_colour = true, .samples = 1};
      f.colour.va = F.rt.gpu_va; f.colour.row_stride = W * 4;
      CHECK(!mali_frame_add_draw(&f, &d), "null poly add");
      hw_job_begin(&F);
      uint64_t *cs = NULL; unsigned n = 0;
      int rc = mali_frame_build(&hw, &f, &cs, &n);
      CHECK(!rc, "null poly mode %u frame build rc=%d", mode, rc);
      free(cs);
      hw_job_begin(&F);
      rc = mali_poly_lines(&hw, &d, &out);
      CHECK(!rc && out.count == (mode == 1 ? 6u : 3u), "null poly mode %u rewrite rc=%d", mode, rc);
      if (!rc) {
         uint32_t *indices = (uint32_t *)((uint8_t *)F.ar.bo.cpu + (out.index_va - F.ar.bo.gpu_va));
         for (unsigned i = 0; i < out.count; i++)
            CHECK(indices[i] == 0, "null poly mode %u index %u = %u", mode, i, indices[i]);
      }
      d.index_null = false;
      CHECK(mali_poly_lines(&hw, &d, &out) == -EINVAL, "unmapped non-null poly mode %u", mode);
      uint32_t indices[] = {1, 2, 3};
      d.index_cpu = (const uint8_t *)indices; d.index_bytes = sizeof indices;
      CHECK(mali_poly_lines(&hw, &d, &out) == -EINVAL, "out of bounds non-null poly mode %u", mode);
      mali_frame_finish(&f);
   }
}

static void
test_triangle_coverage_flags(void)
{
   struct mali_frame f = {.width = W, .height = H, .area = {0, 0, W, H},
                          .has_colour = true, .samples = 4};
   f.colour.va = F.rt.gpu_va;
   f.colour.row_stride = W * 4;
   struct mali_compiled fs = g_fs;
   struct mali_draw draw = {0};
   draw.gfx.vs = &g_vs;
   draw.gfx.fs = &fs;
   draw.gfx.samples = 4;
   draw.gfx.prim = 8;
   draw.gfx.alpha_to_coverage = true;
   draw.fx.set = true;
   draw.fx.cull = 2;
   draw.fx.depth_clip = true;
   draw.fx.wmask = 15;
   draw.count = 3;
   CHECK(!mali_frame_add_draw(&f, &draw), "coverage triangle add");
   struct mali_hw hw = make_hw();
   hw_job_begin(&F);
   uint64_t *cs = NULL;
   unsigned n = 0;
   int rc = mali_frame_build(&hw, &f, &cs, &n);
   CHECK(!rc, "coverage triangle build rc=%d", rc);
   bool found = false;
   for (unsigned i = 0; !rc && i < n; i++) {
      if ((cs[i] >> 56) == KB_CS_OP_MOVE32 && ((cs[i] >> 48) & 255) == 57) {
         uint32_t flags = (uint32_t)cs[i];
         uint32_t want = (1u << 20) | (1u << 22) | (2u << 17);
         CHECK((flags & (want | (3u << 17))) == want, "triangle coverage/cull flags: 0x%x", flags);
         found = true;
      }
   }
   CHECK(found, "triangle DCD0 emitted");
   free(cs);
   mali_frame_finish(&f);
}

static void
test_crc_geometry_fault(bool during_pack)
{
   struct mali_frame f = {.width = W, .height = H, .area = {0, 0, W, H},
                          .has_colour = true, .samples = 1};
   struct mali_crc_state snap = {0};
   pthread_mutex_init(&snap.lock, NULL);
   atomic_init(&snap.dead, false);
   f.colour.va = F.rt.gpu_va;
   f.colour.row_stride = W * 4;
   f.colour.store = true;
   f.colour.crc_va = 0x1234567800ull;
   f.colour.crc_row_stride = 128;
   f.colour.crc_state = &snap;
   struct mali_draw draw = {0};
   draw.gfx.vs = &g_vs;
   draw.gfx.fs = &g_fs;
   draw.count = 3;
   CHECK(!mali_frame_add_draw(&f, &draw), "CRC geometry draw");
   CHECK(f.ndraws == 1, "CRC test has geometry");
   struct mali_hw hw = make_hw();
   g_crc_fault_after_decision = during_pack;
   for (unsigned i = 0; i < 2; i++) {
      if (i && !during_pack) mali_crc_fault();
      hw_job_begin(&F);
      g_fbd = NULL;
      uint64_t *cs = NULL;
      unsigned n = 0;
      int rc = mali_frame_build(&hw, &f, &cs, &n);
      CHECK(!rc && g_fbd, "CRC geometry frame build %u rc=%d", i, rc);
      if (g_fbd) {
         uint32_t flags;
         memcpy(&flags, g_fbd + 12 * 4, sizeof flags);
         CHECK((flags & (3u << 30)) == (i ? 0u : (3u << 30)),
               "CRC geometry flags before/after fault %u", i);
      }
      bool found = false;
      uint64_t ptr = 0;
      for (unsigned j = 0; j < n; j++) {
         if ((cs[j] >> 56) == KB_CS_OP_MOVE48 && ((cs[j] >> 48) & 255) == 40) {
            found = true;
            ptr = cs[j];
         }
      }
      CHECK(found, "CRC extension pointer present frame %u", i);
      CHECK(!!(ptr & 2u) == !i, "CRC extension pointer frame %u", i);
      free(cs);
   }
   CHECK(!g_crc_fault_after_decision, "fault hook fired");
   if (during_pack) {
      FILE *log = tmpfile(); int saved = dup(STDERR_FILENO);
      CHECK(log && saved >= 0, "CRC profile capture");
      if (log && saved >= 0) {
         fflush(stderr); dup2(fileno(log), STDERR_FILENO); mali_crc_prof_print();
         fflush(stderr); dup2(saved, STDERR_FILENO); close(saved);
         rewind(log); char line[1024] = {0};
         if (!fgets(line, sizeof line, log)) line[0] = '\0';
         CHECK(strstr(line, "passes=2 crc_write=1"), "profile uses captured decision: %s", line);
         fclose(log);
      }
   }
   CHECK(atomic_load(&snap.dead), "fault kills image at build");
   mali_frame_finish(&f);
   pthread_mutex_destroy(&snap.lock);
}

static void
test_crc_build_kill(const char *route)
{
   struct mali_frame f = {.width = W, .height = H, .area = {0, 0, W, H},
                          .has_colour = true, .samples = 1};
   struct mali_crc_state state = {0};
   pthread_mutex_init(&state.lock, NULL);
   atomic_init(&state.dead, false);
   f.colour.va = F.rt.gpu_va;
   f.colour.row_stride = W * 4;
   f.colour.store = true;
   f.colour.crc_va = 0x1234567800ull;
   f.colour.crc_row_stride = 128;
   f.colour.crc_state = &state;
   struct mali_draw draw = {0};
   draw.gfx.vs = &g_vs; draw.gfx.fs = &g_fs; draw.count = 3;
   CHECK(!mali_frame_add_draw(&f, &draw) && !mali_frame_add_draw(&f, &draw), "CRC route geometry");
   struct mali_hw hw = make_hw();
   for (unsigned phase = 0; phase < 3; phase++) {
      /* The command paths need Vulkan image/command-buffer fixtures absent
       * from this frame-builder harness. Exercise their common kill hook
       * directly; this does not test command-to-hook wiring. */
      if (phase == 1) {
         if (!strcmp(route, "mrt")) mali_crc_kill(&state, CRC_DEAD_MRT);
         if (!strcmp(route, "copy")) mali_crc_kill(&state, CRC_DEAD_COPY);
         if (!strcmp(route, "blit")) mali_crc_kill(&state, CRC_DEAD_BLIT);
         if (!strcmp(route, "resolve")) mali_crc_kill(&state, CRC_DEAD_RESOLVE);
         if (!strcmp(route, "clear")) mali_crc_kill(&state, CRC_DEAD_CLEAR);
      }
      f.area[2] = phase == 1 && !strcmp(route, "partial") ? W - 1 : W;
      f.pf_cand = phase == 1 && !strcmp(route, "intersect");
      f.pf_src_va = f.colour.va;
      hw_job_begin(&F); g_fbd = NULL;
      uint64_t *cs = NULL; unsigned n = 0;
      int rc = mali_frame_build(&hw, &f, &cs, &n);
      CHECK(!rc && g_fbd, "%s phase %u build rc=%d", route, phase, rc);
      if (g_fbd) {
         uint32_t flags; memcpy(&flags, g_fbd + 12 * 4, sizeof flags);
         CHECK((flags & (3u << 30)) == (phase == 0 ? (3u << 30) : 0),
               "%s phase %u CRC flags", route, phase);
      }
      free(cs);
   }
   CHECK(atomic_load(&state.dead), "%s permanently kills CRC", route);
   FILE *log = tmpfile();
   int saved = dup(STDERR_FILENO);
   CHECK(log && saved >= 0, "CRC counter capture");
   if (log && saved >= 0) {
      fflush(stderr); dup2(fileno(log), STDERR_FILENO);
      mali_crc_dead_print();
      fflush(stderr); dup2(saved, STDERR_FILENO); close(saved);
      rewind(log); char line[1024] = {0}; if (!fgets(line, sizeof line, log)) line[0] = '\0';
      char expected[64]; snprintf(expected, sizeof expected, "dead_by_%s=1", route);
      CHECK(strstr(line, expected), "%s counter: %s", route, line);
      fclose(log);
   }
   mali_frame_finish(&f);
   pthread_mutex_destroy(&state.lock);
}

static void
test_crc_default_stream(VkCommandPool pool)
{
   if (mali_crc_on()) return;
   VkCommandBuffer cb;
   struct vk_command_buffer *vc = new_cmd(pool, &cb);
   VkRenderingAttachmentInfo ca;
   VkRenderingInfo ri = rendering_info(&ca, true);
   ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   mali_CmdBeginRendering(cb, &ri);
   mali_CmdEndRendering(cb);
   struct mali_cmd_buffer *m = mali_cmd_buffer_from_vk(vc);
   CHECK(m->nframes == 1, "CRC default test frame");
   struct mali_frame f = m->frames[0];
   struct mali_crc_state state = {0};
   pthread_mutex_init(&state.lock, NULL);
   atomic_init(&state.dead, false);
   f.colour.crc_va = 0x1234567800ull;
   f.colour.crc_row_stride = 128;
   f.colour.crc_state = &state;
   struct mali_hw hw = make_hw();
   uint8_t first[KB_FB_DESC_SIZE_ZS];
   uint64_t ptr[2] = {0, 0};
   struct kb_arena saved = F.ar;
   for (unsigned k = 0; k < 2; k++) {
      if (k) { f.colour.crc_va = 0; f.colour.crc_row_stride = 0; f.colour.crc_state = NULL; }
      F.ar.off = 0;
      hw_job_begin(&F);
      g_fbd = NULL;
      uint64_t *cs = NULL;
      unsigned n = 0;
      CHECK(!mali_frame_build(&hw, &f, &cs, &n) && g_fbd, "CRC default build %u", k);
      if (g_fbd) {
         uint32_t flags;
         memcpy(&flags, g_fbd + 12 * 4, sizeof flags);
         CHECK((flags & (3u << 30)) == (k ? 0u : (1u << 31)), "CRC metadata flags %u", k);
         if (!k) memcpy(first, g_fbd, sizeof first);
         else CHECK(memcmp(first, g_fbd, sizeof first), "CRC metadata changes emitted FBD");
      }
      for (unsigned i = 0; i < n; i++)
         if ((cs[i] >> 56) == KB_CS_OP_MOVE48 && ((cs[i] >> 48) & 255) == 40)
            ptr[k] = cs[i] & 0xffffffffffffull;
      free(cs);
   }
   F.ar = saved;
   CHECK(ptr[0] && ptr[1] && (ptr[0] & 2u) && !(ptr[1] & 2u), "CRC metadata FBD_POINTER extension");
   pthread_mutex_destroy(&state.lock);
}

/* Clear words of the RAW (non-blendable) render targets: the packed pixel replicated like pan_pack_raw (mali_render.c raw_special_words) */
static void
check_clear_words(int fmt, const float c[4], uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3, const char *what)
{
   bool ok = false;
   const struct mali_rtfmt *rt = mali_rtfmt_lookup(fmt, &ok);
   uint32_t w[4] = { 0 };
   CHECK(ok && rt, "clear words %s: no row", what);
   if (!ok || !rt)
      return;
   mali_rtfmt_clear_words(rt, c, w);
   CHECK(w[0] == w0 && w[1] == w1 && w[2] == w2 && w[3] == w3, "clear words %s: %08x %08x %08x %08x want %08x %08x %08x %08x", what, w[0], w[1], w[2], w[3], w0, w1, w2, w3);
}

static void
test_clear_words(void)
{
   const float one[4] = { 1.0f, 0.0f, 0.0f, 1.0f }, neg[4] = { -1.0f, 1.0f, 0.0f, 1.0f };
   float f[4];
   uint32_t u[4];
   check_clear_words(VK_FORMAT_R8_SNORM, one, 0x7f7f7f7f, 0x7f7f7f7f, 0x7f7f7f7f, 0x7f7f7f7f, "R8_SNORM 1");
   check_clear_words(VK_FORMAT_R8_SNORM, neg, 0x81818181, 0x81818181, 0x81818181, 0x81818181, "R8_SNORM -1");
   check_clear_words(VK_FORMAT_R8G8_SNORM, neg, 0x7f817f81, 0x7f817f81, 0x7f817f81, 0x7f817f81, "R8G8_SNORM");
   check_clear_words(VK_FORMAT_R8G8B8A8_SNORM, neg, 0x7f007f81, 0x7f007f81, 0x7f007f81, 0x7f007f81, "R8G8B8A8_SNORM");
   check_clear_words(VK_FORMAT_A8B8G8R8_SNORM_PACK32, neg, 0x7f007f81, 0x7f007f81, 0x7f007f81, 0x7f007f81, "A8B8G8R8_SNORM");
   check_clear_words(VK_FORMAT_R16_UNORM, one, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, "R16_UNORM 1");
   check_clear_words(VK_FORMAT_R16G16_UNORM, one, 0x0000ffff, 0x0000ffff, 0x0000ffff, 0x0000ffff, "R16G16_UNORM");
   check_clear_words(VK_FORMAT_R16G16B16A16_UNORM, one, 0x0000ffff, 0xffff0000, 0x0000ffff, 0xffff0000, "R16G16B16A16_UNORM");
   check_clear_words(VK_FORMAT_R16_SNORM, one, 0x7fff7fff, 0x7fff7fff, 0x7fff7fff, 0x7fff7fff, "R16_SNORM 1");
   check_clear_words(VK_FORMAT_R16G16B16A16_SNORM, neg, 0x7fff8001, 0x7fff0000, 0x7fff8001, 0x7fff0000, "R16G16B16A16_SNORM");
   f[0] = 1.0f; f[1] = 2.0f; f[2] = -0.5f; f[3] = 4.0f;
   memcpy(u, f, sizeof u);
   check_clear_words(VK_FORMAT_R32_SFLOAT, f, u[0], u[0], u[0], u[0], "R32_SFLOAT");
   check_clear_words(VK_FORMAT_R32G32_SFLOAT, f, u[0], u[1], u[0], u[1], "R32G32_SFLOAT");
   check_clear_words(VK_FORMAT_R32G32B32A32_SFLOAT, f, u[0], u[1], u[2], u[3], "R32G32B32A32_SFLOAT");
   u[0] = 1; u[1] = 2; u[2] = 3; u[3] = 1;
   memcpy(f, u, sizeof f);
   check_clear_words(VK_FORMAT_A2B10G10R10_UINT_PACK32, f, 0x40300801, 0x40300801, 0x40300801, 0x40300801, "A2B10G10R10_UINT");
   u[0] = 1; u[1] = 2; u[2] = 3; u[3] = 4;   /* A2B10G10R10_SINT: alpha is 2 bits, the value is masked */
   memcpy(f, u, sizeof f);
   check_clear_words(VK_FORMAT_A2B10G10R10_SINT_PACK32, f, 0x00300801, 0x00300801, 0x00300801, 0x00300801, "A2B10G10R10_SINT");
   u[0] = 7; u[1] = 0; u[2] = 0; u[3] = 0;
   memcpy(f, u, sizeof f);
   check_clear_words(VK_FORMAT_A8B8G8R8_UINT_PACK32, f, 0x00000007, 0x00000007, 0x00000007, 0x00000007, "A8B8G8R8_UINT");
}

/* fillModeNonSolid triangle assembly (mali_poly_assemble): per assembled triangle, no incomplete primitives, restart markers removed. */
static void
test_poly_assemble(void)
{
   uint32_t out[6 * 16];
   const uint32_t v4[4] = { 0, 1, 2, 3 };
   /* strip of 4 vertices = 2 triangles: 6 edge instances (shared edge 1-2 twice), 6 points */
   size_t n = mali_poly_assemble(1, 10, NULL, v4, 4, out);
   CHECK(n == 12, "poly strip4 lines: %zu entries want 12", n);
   unsigned shared = 0;
   for (size_t i = 0; i + 1 < n; i += 2)
      shared += (out[i] == 1 && out[i + 1] == 2) || (out[i] == 2 && out[i + 1] == 1);
   CHECK(shared == 2, "poly strip4 lines: shared edge x%u want 2", shared);
   CHECK(mali_poly_assemble(2, 10, NULL, v4, 4, out) == 6, "poly strip4 points");
   /* fan of 4 vertices */
   CHECK(mali_poly_assemble(1, 12, NULL, v4, 4, out) == 12, "poly fan4 lines");
   /* a single triangle keeps 3 edges / 3 points */
   CHECK(mali_poly_assemble(1, 8, NULL, v4, 3, out) == 6, "poly tri lines");
   CHECK(mali_poly_assemble(2, 8, NULL, v4, 3, out) == 3, "poly tri points");
   /* incomplete triangles produce nothing: list of 2, list of 4 (1 triangle), strip of 2 */
   CHECK(mali_poly_assemble(2, 8, NULL, v4, 2, out) == 0, "poly list2 points");
   CHECK(mali_poly_assemble(1, 8, NULL, v4, 2, out) == 0, "poly list2 lines");
   CHECK(mali_poly_assemble(2, 8, NULL, v4, 4, out) == 3, "poly list4 points");
   CHECK(mali_poly_assemble(2, 10, NULL, v4, 2, out) == 0, "poly strip2 points");
   /* restart: 0 1 2 R 3 4 5 -> two triangles, the marker is never a vertex */
   const uint32_t R = 0xffffu, vr[7] = { 0, 1, 2, R, 3, 4, 5 };
   n = mali_poly_assemble(2, 10, &R, vr, 7, out);
   bool bad = false;
   for (size_t i = 0; i < n; i++)
      bad |= out[i] == R;
   CHECK(n == 6 && !bad, "poly strip restart points: %zu entries, marker %d", n, bad);
   /* restart with short segments: 0 1 R 2 3 4 -> only the second segment (1 triangle) */
   const uint32_t vs[6] = { 0, 1, R, 2, 3, 4 };
   CHECK(mali_poly_assemble(2, 10, &R, vs, 6, out) == 3, "poly strip restart short segment");
   /* list topology ignores restart (restart pointer NULL for lists) */
   CHECK(mali_poly_assemble(2, 8, NULL, vr, 6, out) == 6, "poly list points");
}

/* storeOp DONT_CARE/NONE: the FBD render target's Write Enable (word 1 bit 0) is off, so the tile is not written back; STORE and an MSAA
 * resolve (which writes through the same RT) keep it on. */
static unsigned
fbd_rt_write_enable(bool store, bool resolve)
{
   struct mali_env env;
   struct mali_frame f;
   uint8_t fbd[KB_FB_DESC_SIZE_ZS];
   memset(&env, 0, sizeof env);
   memset(&f, 0, sizeof f);
   memset(fbd, 0, sizeof fbd);
   env.arch = 11;
   f.width = f.height = 64;
   f.has_colour = true;
   f.samples = resolve ? 4 : 1;
   f.colour.va = 0x100000;
   f.colour.row_stride = 256;
   f.colour.store = store;
   if (resolve) {
      f.colour.resolve_va = 0x200000;
      f.colour.resolve_row_stride = 256;
   }
   int rc = mali_render_pack_fbd(&env, &f, fbd, 0, 0x300000);
   CHECK(rc == 0, "pack_fbd rc %d", rc);
   uint32_t w1;
   memcpy(&w1, fbd + KB_FB_FBD_SIZE + 4, 4);
   return w1 & 1;
}

static void
test_store_op(void)
{
   CHECK(fbd_rt_write_enable(true, false) == 1, "storeOp STORE must write the tile back");
   CHECK(fbd_rt_write_enable(false, false) == 0, "storeOp DONT_CARE/NONE must not write the tile back (RT Write Enable)");
   CHECK(fbd_rt_write_enable(false, true) == 1, "MSAA resolve needs the RT write");
}

/* The stencil image can be taller than the colour framebuffer and its sample
 * plane can have padding.  The legacy descriptor uses framebuffer height. */
static void
test_stencil_store_stride_baseline(void)
{
   struct mali_env env = { .arch = ARCH, .tile_log2 = 10 };
   struct mali_frame f = {0};
   uint8_t fbd[KB_FB_DESC_SIZE_ZS], one[KB_FB_DESC_SIZE_ZS];
   uint32_t mode, stride;
   f.width = 64;
   f.height = 32;                 /* colour height; stencil height is 48 */
   f.has_colour = f.has_st = true;
   f.samples = 4;
   f.colour.va = 0x100000;
   f.colour.row_stride = 256;
   f.colour.store = true;
   f.st.va = 0x200000;
   f.st.row_stride = 64;
   f.st.surface_stride = 64 * 48 + 256; /* padded actual stencil plane */
   f.st.store = true;
   CHECK(mali_render_pack_fbd(&env, &f, fbd, 0, 0x300000) == 0, "stencil FBD pack");
   memcpy(&mode, fbd + KB_FB_FBD_SIZE, 4);
   memcpy(&stride, fbd + KB_FB_FBD_SIZE + 15 * 4, 4);
   CHECK(((mode >> 24) & 3) == 3 && stride == 64 * 48 + 256, "layered mode/stride %u/%u", (mode >> 24) & 3, stride);
   f.samples = 1;
   CHECK(mali_render_pack_fbd(&env, &f, fbd, 0, 0x300000) == 0, "1x pack");
   memcpy(&mode, fbd + KB_FB_FBD_SIZE, 4);
   memcpy(&stride, fbd + KB_FB_FBD_SIZE + 15 * 4, 4);
   CHECK(((mode >> 24) & 3) == 0 && stride == 64 * 32, "1x unchanged");
   memcpy(one, fbd, sizeof one);
   f.st.surface_stride = 0;
   CHECK(mali_render_pack_fbd(&env, &f, fbd, 0, 0x300000) == 0 && !memcmp(one, fbd, sizeof fbd), "1x byte equal with or without sample stride");
   f.st.surface_stride = 64 * 48 + 256;
   f.samples = 4;
   f.has_zs = true;
   f.zs.zs_format = KB_ZS_D32F;
   f.zs.va = 0x400000;
   f.zs.row_stride = 256;
   f.zs.surface_stride = 12544;
   CHECK(mali_render_pack_fbd(&env, &f, fbd, 0, 0x300000) == 0, "depth pack");
   memcpy(&mode, fbd + KB_FB_FBD_SIZE, 4);
   memcpy(&stride, fbd + KB_FB_FBD_SIZE + 11 * 4, 4);
   CHECK(((mode >> 8) & 3) == 3 && ((mode >> 24) & 3) == 3 && stride == 12544, "depth layered mode/stride");
}

/* Exercise the producer, not just a hand-constructed mali_frame. */
static void
test_stencil_store_recording(VkCommandPool pool)
{
   DFN(EndCommandBuffer);
   for (unsigned i = 0; i < 3; i++) {
      VkCommandBuffer cb;
      struct vk_command_buffer *vc = new_cmd(pool, &cb);
      VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = (VkImageView)(uintptr_t)5, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingAttachmentInfo sa = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = (VkImageView)(uintptr_t)6, .imageLayout = VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = i == 1 ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = (VkImageView)(uintptr_t)7, .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {64, 32}},
         .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
         .pStencilAttachment = &sa, .pDepthAttachment = i == 2 ? &da : NULL};
      mali_CmdBeginRendering(cb, &ri);
      struct mali_cmd_buffer *cmd = mali_cmd_buffer_from_vk(vc);
      const struct mali_frame *f = &cmd->cur;
      CHECK(cmd->in_render && f->has_colour && f->has_st && f->samples == 4 && f->height == 32 &&
            f->st.va == 0x200000 && f->st.row_stride == 64, "record stencil case %u shape", i);
      CHECK(f->has_zs == (i == 2), "record stencil case %u depth", i);
      CHECK(f->st.surface_stride == 3328u,
            "record stencil case %u plane stride %u", i, f->st.surface_stride);
      mali_CmdEndRendering(cb);
      CHECK(EndCommandBuffer(cb) == VK_SUCCESS, "record stencil case %u end", i);
   }
}

/* Ring wrap + chunking (host, fake kbase backend). A 4 KiB ring, a 3000-instruction stream and pieces from
 * kb_queue_piece_instrs: every piece must be readable at its masked ring address as it crosses the end of the ring,
 * a stream longer than the ring must still be accepted in pieces, and one oversized block must be refused. */
static int
test_ringwrap(void)
{
   enum { N = 3000 };
   uint64_t *ins = malloc(N * sizeof *ins);
   if (!ins)
      return 1;
   for (unsigned i = 0; i < N; i++)
      ins[i] = 0x1000000000ull + i;
   CHECK(F.q.ring_size == 4096, "ring size %u", F.q.ring_size);
   unsigned piece = kb_queue_piece_instrs(F.q.ring_size);
   CHECK(piece >= 1 && ((size_t)piece * 8 + 63) / 64 * 64 + 64 <= F.q.ring_size,
         "piece %u instrs (%zu B) leaves room in the %u-byte ring", piece, (size_t)piece * 8, F.q.ring_size);
   CHECK(kb_queue_piece_instrs(1u << 20) == (1u << 20) / 4 / 8, "piece scales with the ring (%u)", kb_queue_piece_instrs(1u << 20));
   CHECK(kb_queue_piece_instrs(1) == piece, "a too-small ring clamps to the 4 KiB piece (%u)", kb_queue_piece_instrs(1));

   const size_t mask = F.q.ring_size - 1;
   unsigned pieces = 0, wraps = 0, submitted = 0;
   for (unsigned i = 0; i < N && g_fail == 0;) {
      unsigned m = N - i < piece ? N - i : piece;
      /* vary only full pieces, so offsets are not ring/4 aligned and copies straddle the end; a partial tail is
       * submitted whole and must not shrink to zero */
      if (m == piece) m -= pieces % 13;
      uint64_t off = F.q.insert;
      if (kb_queue_submit(&F.q, ins + i, m, KB_KICK_IOCTL) != 0) {
         CHECK(false, "submit piece %u (%u instrs)", pieces, m);
         break;
      }
      submitted += m;
      size_t total = ((size_t)m * 8 + 63) & ~(size_t)63;
      for (unsigned k = 0; k < m; k++)
         if (*(const uint64_t *)((const char *)F.q.ring.cpu + ((off + k * 8) & mask)) != ins[i + k]) {
            CHECK(false, "piece %u word %u at ring offset %llu: got %llx want %llx (wrap)", pieces, k,
                  (unsigned long long)((off + k * 8) & mask),
                  (unsigned long long)*(const uint64_t *)((const char *)F.q.ring.cpu + ((off + k * 8) & mask)),
                  (unsigned long long)ins[i + k]);
            break;
         }
      if (((off + total - 1) & ~(uint64_t)mask) != (off & ~(uint64_t)mask))
         wraps++;
      pieces++;
      i += m;
   }
   CHECK(pieces >= 20, "stream longer than the ring was submitted in %u pieces", pieces);
   CHECK(submitted == N, "submitted %u of %u instructions (no gaps in the stream)", submitted, N);
   CHECK(wraps >= 3, "%u pieces straddled the end of the ring", wraps);
   /* total >= ring_size is refused by the queue, so callers must chunk (the old 2 KiB cap silently relied on this) */
   CHECK(kb_queue_submit(&F.q, ins, F.q.ring_size / 8, KB_KICK_IOCTL) == -EINVAL, "oversized block refused");
   printf("{\"test\":\"ringwrap\",\"piece\":%u,\"pieces\":%u,\"wraps\":%u,\"pass\":%s}\n", piece, pieces, wraps,
          g_fail ? "false" : "true");
   free(ins);
   return g_fail ? 1 : 0;
}

/* VK_EXT_provoking_vertex: the mode reaches both hardware copies of "First provoking vertex" (FBD word 11 bit 14, tiler ctx word 2 bit 18) */
static void
test_provoking(VkCommandPool pool, VkBuffer vbh)
{
   DFN(EndCommandBuffer);
   for (int last = 0; last < 2; last++) {
      VkCommandBuffer c;
      struct vk_command_buffer *vc = new_cmd(pool, &c);
      /* snapshot_draw reads the runtime state a bound pipeline (VkPipelineRasterizationProvokingVertexStateCreateInfoEXT) would have set */
      vc->dynamic_graphics_state.rs.provoking_vertex = last ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;
      record_scene(c, &k_scenes[0], vbh);
      CHECK(EndCommandBuffer(c) == VK_SUCCESS, "provoking end");
      g_tctx = NULL; g_fbd = NULL;
      CHECK(mali_cmd_submit(vc) == VK_SUCCESS, "provoking submit");
      CHECK(g_tctx && g_fbd, "provoking: tiler ctx / FBD allocations not seen");
      if (!g_tctx || !g_fbd) return;
      uint32_t f11;
      memcpy(&f11, g_fbd + 44, 4);
      CHECK(((f11 >> 14) & 1) == (last ? 0u : 1u), "provoking %s: FBD word 11 = %08x bit 14 wrong", last ? "LAST" : "FIRST", f11);
      CHECK(((g_tctx[2] >> 18) & 1) == (last ? 0u : 1u), "provoking %s: tiler ctx word 2 = %08x bit 18 wrong", last ? "LAST" : "FIRST", g_tctx[2]);
   }
}


/* ---- --loadstore: VK_KHR_load_store_op_none and per-attachment load ops (colour, depth, stencil) ---- */
struct ls_case {
   const char *name;
   bool col, dep, st;      /* attachments present */
   VkAttachmentLoadOp lcol, ldep, lst;
   unsigned pre;           /* expected preload draws before the application draw */
   int dv;                 /* 0: depth view 2 (D32F), 4: D24X8 */
};

static unsigned g_prel_used;

static int
ls_upload(void *u, const uint8_t *bin, uint32_t n, uint64_t *va)
{
   struct fx *f = u;
   if (g_prel_used + n > (64u << 10))
      return -1;
   memcpy((uint8_t *)f->prel.cpu + g_prel_used, bin, n);
   *va = f->prel.gpu_va + g_prel_used;
   g_prel_used += (n + 15) & ~15u;
   return 0;
}

static void ls_meta_free(void *u, void *cpu, uint64_t va, size_t size) { (void)u; (void)cpu; (void)va; (void)size; }   /* arena memory */

/* Preload draws are the driver's meta draws: every rec before the application draw, whose fragment shader is not the bound test pipeline
 * (mali_meta_preload returns its own compiled FS; the app pipeline resolver returns g_fs). */
static unsigned
ls_preloads(const struct mali_frame *f)
{
   unsigned n = 0;
   while (n < f->ndraws && f->draws[n].pipe && f->draws[n].pipe->gfx.fs != &g_fs)
      n++;
   return n;
}

static void
test_msaa_zs_only(VkCommandPool pool)
{
   DFN(EndCommandBuffer);
   for (unsigned i = 0; i < 4; i++) {
      VkCommandBuffer cb;
      struct vk_command_buffer *vc = new_cmd(pool, &cb);
      bool depth = i != 1, stencil = i != 0;
      uintptr_t view = i == 0 ? 7 : i == 1 ? 6 : i == 2 ? 8 : 9;
      VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = (VkImageView)view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
         .renderArea = {{0, 0}, {32, 32}}, .layerCount = 1,
         .pDepthAttachment = depth ? &a : NULL, .pStencilAttachment = stencil ? &a : NULL};
      mali_CmdBeginRendering(cb, &ri);
      struct mali_cmd_buffer *cmd = mali_cmd_buffer_from_vk(vc);
      struct mali_frame *f = &cmd->cur;
      CHECK(cmd->in_render && f->samples == 4 && f->has_zs == depth && f->has_st == stencil,
            "4x depth/stencil-only case %u records", i);
      CHECK(f->ndraws == 1 && f->draws[0].push, "4x case %u preload", i);
      if (f->ndraws && f->draws[0].push) {
         uint32_t pc[5];
         memcpy(pc, f->draws[0].push->push[1], sizeof pc);
         CHECK(pc[3] == (depth ? (i == 0 ? 12288u : 12032u) : 0u), "4x case %u depth stride %u", i, pc[3]);
         CHECK(pc[4] == (stencil ? (i == 1 ? 3328u : 3072u) : 0u), "4x case %u stencil stride %u", i, pc[4]);
      }
      uint8_t fbd[KB_FB_DESC_SIZE_ZS];
      struct mali_env env = {.arch = ARCH, .tile_log2 = 10};
      CHECK(mali_render_pack_fbd(&env, f, fbd, 0, 0x300000) == 0, "4x case %u pack", i);
      uint32_t w[16];
      memcpy(w, fbd + KB_FB_FBD_SIZE, sizeof w);
      CHECK(!depth || (((w[0] >> 8) & 3) == 3 && w[11] == f->zs.surface_stride), "4x case %u depth writeback", i);
      CHECK(!stencil || (((w[0] >> 24) & 3) == 3 && w[15] == f->st.surface_stride), "4x case %u stencil writeback", i);
      mali_CmdEndRendering(cb);
      CHECK(EndCommandBuffer(cb) == VK_SUCCESS, "4x case %u end", i);
   }
}

/* zink's in-pass glClear(STENCIL) (zink_clear.c clear_in_rp -> vkCmdClearAttachments) inside a 4x pass that already holds a draw
 * (here the stencil LOAD preload). The clear used to be dropped ("degraded"), leaving the previous stencil for the
 * stencil-then-cover draws that follow. It must append a fixed-function quad that runs multisampled, so the REPLACE reaches
 * every covered sample; it needs no per-sample shading (no shader output is involved). */
static void
test_msaa_zs_clear_in_pass(VkCommandPool pool)
{
   DFN(EndCommandBuffer);
   for (unsigned i = 0; i < 2; i++) {
      VkCommandBuffer cb;
      struct vk_command_buffer *vc = new_cmd(pool, &cb);
      const bool depth = i == 1;
      VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = (VkImageView)(uintptr_t)(depth ? 9 : 6), .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {32, 32}}, .layerCount = 1,
         .pDepthAttachment = depth ? &a : NULL, .pStencilAttachment = &a};
      mali_CmdBeginRendering(cb, &ri);
      struct mali_cmd_buffer *cmd = mali_cmd_buffer_from_vk(vc);
      struct mali_frame *f = &cmd->cur;
      const unsigned before = f->ndraws;
      VkClearAttachment ca = {.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT | (depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0)};
      ca.clearValue.depthStencil.depth = 0.25f;
      ca.clearValue.depthStencil.stencil = 0x5a;
      VkClearRect cr = {.rect = {{0, 0}, {32, 32}}, .layerCount = 1};
      mali_CmdClearAttachments(cb, 1, &ca, 1, &cr);
      CHECK(f->samples == 4 && f->ndraws == before + 1, "4x in-pass ZS clear %u appends a quad (draws %u -> %u)", i, before, f->ndraws);
      if (f->ndraws == before + 1 && f->draws[before].pipe) {
         const struct mali_bpipe *d = f->draws[before].pipe;
         CHECK(d->gfx.samples == 4 && !d->gfx.per_sample, "4x ZS clear %u runs multisampled (samples %u per_sample %d)", i,
               d->gfx.samples, d->gfx.per_sample);
         CHECK(d->fx.st_test && d->fx.st_f.cmp == 7 && d->fx.st_f.pass == 2 && d->fx.st_f.ref == 0x5a && d->fx.st_f.wmask == 0xff,
               "4x ZS clear %u stencil REPLACE 0x5a", i);
         CHECK(d->gfx.depth_write == depth && (!depth || d->vp[4] == 0.25f), "4x ZS clear %u depth", i);
      }
      mali_CmdEndRendering(cb);
      CHECK(EndCommandBuffer(cb) == VK_SUCCESS, "4x ZS clear %u end", i);
   }
}

/* Records one pass with one triangle and checks the load-op outcome at record time (the frame draw list is the command stream's draws). */
static struct mali_frame *
ls_pass(VkCommandPool pool, const struct ls_case *c)
{
   DFN(CmdBindPipeline);
   DFN(CmdSetViewport);
   DFN(CmdSetScissor);
   DFN(CmdDraw);
   DFN(EndCommandBuffer);
   VkCommandBuffer cb;
   struct vk_command_buffer *vc = new_cmd(pool, &cb);
   VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = (VkImageView)(uintptr_t)1,
                                   .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = c->lcol,
                                   .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                   .imageView = (VkImageView)(uintptr_t)(c->dv ? c->dv : c->st ? 3 : 2),
                                   .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, .loadOp = c->ldep,
                                   .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   VkRenderingAttachmentInfo sa = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = (VkImageView)(uintptr_t)3,
                                   .imageLayout = VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL, .loadOp = c->lst,
                                   .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                         .renderArea = {{0, 0}, {W, H}},
                         .layerCount = 1,
                         .colorAttachmentCount = c->col ? 1 : 0,
                         .pColorAttachments = c->col ? &ca : NULL,
                         .pDepthAttachment = c->dep ? &da : NULL,
                         .pStencilAttachment = c->st ? &sa : NULL};
   mali_CmdBeginRendering(cb, &ri);
   CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)(uintptr_t)1);
   VkViewport vp = {0, 0, W, H, 0.0f, 1.0f};
   VkRect2D scr = {{0, 0}, {W, H}};
   CmdSetViewport(cb, 0, 1, &vp);
   CmdSetScissor(cb, 0, 1, &scr);
   CmdDraw(cb, 3, 1, 0, 0);
   mali_CmdEndRendering(cb);
   VkResult r = EndCommandBuffer(cb);
   CHECK(r == VK_SUCCESS, "%s: EndCommandBuffer %d", c->name, r);
   struct mali_cmd_buffer *m = mali_cmd_buffer_from_vk(vc);
   CHECK(m->nframes == 1 && m->frames[0].ndraws == c->pre + 1, "%s: %u frames, %u draws (want %u)", c->name, m->nframes,
         m->nframes ? m->frames[0].ndraws : 0u, c->pre + 1);
   if (m->nframes != 1)
      return NULL;
   struct mali_frame *f = &m->frames[0];
   CHECK(ls_preloads(f) == c->pre, "%s: %u preload draws in the stream (want %u)", c->name, ls_preloads(f), c->pre);
   CHECK(f->has_colour == c->col && f->has_zs == c->dep && f->has_st == c->st, "%s: attached colour %u zs %u st %u", c->name,
         f->has_colour, f->has_zs, f->has_st);
   /* LOAD preserves: each preload draw reads the old plane (its push carries the attachment's row bytes: colour/depth W*4, S8 W) */
   for (unsigned i = 0; i < c->pre; i++) {
      const uint32_t *pc = (const uint32_t *)f->draws[i].push->push[1];
      CHECK(pc[0] == W * 4 || pc[0] == W, "%s: preload %u reads row bytes %u (want %u colour/depth or %u stencil)", c->name, i, pc[0], W * 4, W);
   }
   /* the frame still completes: build and submit through the fake backend */
   unsigned before = F.nsubmit;
   struct mali_cmd_profile profile = {0};
   mali_cmd_profile = &profile;
   r = mali_cmd_submit(vc);
   mali_cmd_profile = NULL;
   CHECK(r == VK_SUCCESS && F.nsubmit == before + 1, "%s: submit %d frames +%u", c->name, r, F.nsubmit - before);
   if (c->col) {
      bool load = c->lcol == VK_ATTACHMENT_LOAD_OP_LOAD;
      bool clear = c->lcol == VK_ATTACHMENT_LOAD_OP_CLEAR;
      CHECK(profile.pixel_load == load && profile.pixel_clear == clear &&
            profile.pixel_dontcare == (!load && !clear) &&
            (profile.preload_px_intersect + profile.preload_px_always) == (load ? W * H : 0),
            "%s: colour load category and preload pixels", c->name);
   }
   return f;
}

/* One UI-composite frame: four full-screen layers, each its own pass, one draw each (the 4-layer shape of the perf model). Builds every
 * frame's command stream and reports its size, so the preload draws' cost is visible in the fake-backend stream. */
static void
ls_ui_frame(VkCommandPool pool, VkAttachmentLoadOp op, const char *tag)
{
   DFN(CmdBindPipeline);
   DFN(CmdSetViewport);
   DFN(CmdSetScissor);
   DFN(CmdDraw);
   DFN(EndCommandBuffer);
   VkCommandBuffer cb;
   struct vk_command_buffer *vc = new_cmd(pool, &cb);
   for (int p = 0; p < 4; p++) {
      VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = (VkImageView)(uintptr_t)1,
                                      .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = op,
                                      .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {W, H}}, .layerCount = 1,
                            .colorAttachmentCount = 1, .pColorAttachments = &ca};
      mali_CmdBeginRendering(cb, &ri);
      CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)(uintptr_t)1);
      VkViewport vp = {0, 0, W, H, 0.0f, 1.0f};
      VkRect2D scr = {{0, 0}, {W, H}};
      CmdSetViewport(cb, 0, 1, &vp);
      CmdSetScissor(cb, 0, 1, &scr);
      CmdDraw(cb, 3, 1, 0, 0);
      mali_CmdEndRendering(cb);
   }
   VkResult r = EndCommandBuffer(cb);
   CHECK(r == VK_SUCCESS, "ui_like_%s: EndCommandBuffer %d", tag, r);
   struct mali_cmd_buffer *m = mali_cmd_buffer_from_vk(vc);
   CHECK(m->nframes == 4, "ui_like_%s: %u frames", tag, m->nframes);
   struct mali_hw hw = make_hw();
   if (hw.job_begin)
      hw.job_begin(hw.user);
   unsigned draws = 0, words = 0;
   for (unsigned i = 0; i < m->nframes; i++) {
      uint64_t *cs = NULL;
      unsigned n = 0;
      int rc = mali_frame_build(&hw, &m->frames[i], &cs, &n);
      CHECK(rc == 0, "ui_like_%s frame %u: build %d", tag, i, rc);
      draws += m->frames[i].ndraws;
      words += n;
      free(cs);
   }
   printf("{\"test\":\"t_cmd%d\",\"case\":\"ui_like_%s\",\"passes\":%u,\"draws\":%u,\"cs_words\":%u,\"cs_bytes\":%u}\n", ARCH, tag,
          m->nframes, draws, words, words * 8u);
   r = mali_cmd_submit(vc);
   CHECK(r == VK_SUCCESS, "ui_like_%s: submit %d", tag, r);
}

int main(int argc, char **argv)
{
   struct mali_cmd_profile pp = {0};
   struct mali_frame pf = {.has_colour = true, .pf_cand = true, .ndraws = 2, .samples = 1};
   pf.colour.va = pf.pf_src_va = 42;
   const char *original_env = getenv("MALI_PRELOAD_INTERSECT");
   char *saved_env = original_env ? strdup(original_env) : NULL;
   CHECK(!original_env || saved_env, "save preload switch");
   unsetenv("MALI_PRELOAD_INTERSECT");
   mali_profile_preload(&pp, &pf, 4096);
   pf.has_st = true;
   mali_profile_preload(&pp, &pf, 262144);
   setenv("MALI_PRELOAD_INTERSECT", "1", 1);
   mali_profile_preload(&pp, &pf, 262144);
   if (saved_env) {
      setenv("MALI_PRELOAD_INTERSECT", saved_env, 1);
      CHECK(getenv("MALI_PRELOAD_INTERSECT") && !strcmp(getenv("MALI_PRELOAD_INTERSECT"), saved_env),
            "restore caller preload switch");
      free(saved_env);
   } else {
      unsetenv("MALI_PRELOAD_INTERSECT");
      CHECK(!getenv("MALI_PRELOAD_INTERSECT"), "restore absent preload switch");
   }
   CHECK(pp.preload_modes[MALI_PF_INTERSECT] == 1 && pp.preload_modes[MALI_PF_ALWAYS_ZS_ATTACHMENT] == 2 &&
         pp.preload_px_intersect == 4096 && pp.preload_px_always == 524288,
         "preload profile eligibility independent of switch");
   struct mali_pixel_hist hist = {0};
   for (unsigned i = 1; i <= 65; i++) {
      struct mali_pixel_bucket b = {.fw = i, .fh = 1, .rw = i, .rh = 1,
                                    .samples = 1, .load = MALI_PIXEL_CLEAR, .count = 1, .px = i};
      mali_pixel_hist_add(&hist, &b);
   }
   CHECK(hist.other_count == 1 && hist.other_px == 65, "pixel histogram overflow");
   struct mali_frame cpu_read_frames[2] = {0};
   struct mali_cmd_buffer cpu_read_cmd = {.frames = cpu_read_frames, .nframes = 2};
   CHECK(!mali_cmd_has_cpu_reads(&cpu_read_cmd), "GPU-only indexed records need no CPU drain");
   cpu_read_frames[1].any_ind_cpu = true;
   CHECK(mali_cmd_has_cpu_reads(&cpu_read_cmd), "CPU indirect record needs drain");
   cpu_read_frames[1].any_ind_cpu = false;
   cpu_read_frames[0].poly_cpu = true;
   CHECK(mali_cmd_has_cpu_reads(&cpu_read_cmd), "polygon index assembly needs drain");
   cpu_read_frames[0].poly_cpu = false;
   struct mali_rec nodrain = {.ind = (const uint8_t *)&cpu_read_cmd, .ind_nodrain = true};
   cpu_read_frames[0].any_ind = true;
   cpu_read_frames[0].draws = &nodrain;
   cpu_read_frames[0].ndraws = 1;
   CHECK(mali_cmd_has_cpu_reads(&cpu_read_cmd), "diagnostic CPU indirect still needs foreign gate drain");
   int scene = 1;
   bool extra = false, m13 = false, loadstore = false, ringwrap = false, gate_read = false;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--scene") && i + 1 < argc) scene = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--extra")) extra = true;
      else if (!strcmp(argv[i], "--m13")) m13 = true;
      else if (!strcmp(argv[i], "--loadstore")) loadstore = true;
      else if (!strcmp(argv[i], "--ringwrap")) ringwrap = true;
      else if (!strcmp(argv[i], "--gate-read")) gate_read = true;
   }
   setenv("MALI_BACKEND", "fake", 1);
   setenv("MALI_FAKE_GPU", ARCH == 13 ? "v13" : ARCH == 10 ? "v10" : "v11", 1);
   test_numwg_stream();
   test_large_wls();
   test_clear_words();
   test_poly_assemble();
   test_store_op();
   test_stencil_store_stride_baseline();
   test_resolve_region();
   test_resolve_view_formats();
   fill_compiled();
   if (setup_kb())
      return 1;
   if (ringwrap) {
      test_ringwrap();
      return g_fail ? 1 : 0;
   }

   /* ---- ICD bring-up (instance -> device), as t_icd ---- */
   extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char *);
   gipa = vk_icdGetInstanceProcAddr;
   PFN_vkCreateInstance ci_fn = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance inst;
   CHECK(ci_fn(&ici, NULL, &inst) == VK_SUCCESS, "CreateInstance");
   PFN_vkEnumeratePhysicalDevices enumpd = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
   PFN_vkCreateDevice cdev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
   gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
   VkPhysicalDevice pd[2];
   uint32_t npd = 2;
   enumpd(inst, &npd, pd);
   CHECK(npd >= 1, "no physical device");
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   const char *exts[] = {"VK_KHR_external_semaphore", "VK_KHR_external_semaphore_fd"};
   if (gate_read) {
      dci.enabledExtensionCount = 2;
      dci.ppEnabledExtensionNames = exts;
   }
   CHECK(cdev(pd[0], &dci, NULL, &dev) == VK_SUCCESS, "CreateDevice");
   struct mali_device *md = mali_device_from_handle(dev);
   md->vk.command_buffer_ops = &mali_cmd_ops;   /* M8 wiring item #1 */

   struct mali_hw hw = make_hw();
   mali_cmd_set_hw(&hw);
   mali_cmd_set_res(&k_res);

   DFN(CreateCommandPool);
   DFN(EndCommandBuffer);
   DFN(DestroyCommandPool);
   VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   VkCommandPool pool;
   CHECK(CreateCommandPool(dev, &pci, NULL, &pool) == VK_SUCCESS, "CreateCommandPool");
   if (getenv("MALI_CRC_FAULT_TEST")) {
      test_crc_geometry_fault(false);
      return g_fail != 0;
   }
   if (getenv("MALI_CRC_RACE_TEST")) {
      test_crc_geometry_fault(true);
      return g_fail != 0;
   }
   const char *wiring = getenv("MALI_CRC_WIRING_ROUTE");
   if (wiring) {
      test_crc_wiring(pool, wiring);
      return g_fail != 0;
   }
   const char *crc_route = getenv("MALI_CRC_BUILD_ROUTE");
   if (crc_route) {
      test_crc_build_kill(crc_route);
      return g_fail != 0;
   }
   if (extra) {
      test_crc_default_stream(pool);
      test_resolve_mismatched_view(pool);
      test_stencil_store_recording(pool);
   }
   if (extra) {
      /* Exercise real refusal sites with debugging disabled, including a
       * different reason and an identical refusal in a second buffer. */
      DFN(CmdDraw);
      DFN(CmdDrawIndexed);
      VkCommandBuffer a, b;
      new_cmd(pool, &a);
      new_cmd(pool, &b);
      const char *dbg = getenv("MALI_PIPE_DBG");
      char *saved_dbg = dbg ? strdup(dbg) : NULL;
      unsetenv("MALI_PIPE_DBG");
      FILE *log = tmpfile();
      int saved_stderr = dup(STDERR_FILENO);
      if (!log || saved_stderr < 0 || dup2(fileno(log), STDERR_FILENO) < 0) {
         fprintf(stdout, "{\"error\":\"cannot capture stderr\"}\n");
         exit(1);
      }
      CmdDraw(a, 3, 1, 0, 0);
      CmdDraw(b, 3, 1, 0, 0);
      CmdDrawIndexed(b, 3, 1, 0, 0, 0);
      fflush(stderr);
      dup2(saved_stderr, STDERR_FILENO);
      close(saved_stderr);
      rewind(log);
      char got[1024] = {0};
      size_t n = fread(got, 1, sizeof(got) - 1, log);
      fclose(log);
      if (saved_dbg) {
         setenv("MALI_PIPE_DBG", saved_dbg, 1);
         free(saved_dbg);
      }
      const char *want =
         "mali_cmd: unsupported draw outside a rendering with a pipeline\n"
         "mali_cmd: unsupported indexed draw outside a rendering, without a pipeline or index buffer\n";
      CHECK(n == strlen(want) && !strcmp(got, want), "refusal stderr mismatch");
      CHECK(EndCommandBuffer(a) == VK_ERROR_FEATURE_NOT_PRESENT, "first refusal not sticky");
      CHECK(EndCommandBuffer(b) == VK_ERROR_FEATURE_NOT_PRESENT, "second refusal not sticky");
   }
   struct vk_buffer *vb = make_buffer(F.vb.gpu_va, sizeof k_pos);
   VkBuffer vbh = vk_buffer_to_handle(vb);
   if (gate_read) {
      test_gate_cpu_read(pool, vbh);
      DestroyCommandPool(dev, pool, NULL);
      kb_queue_destroy(&F.q);
      return g_fail ? 1 : 0;
   }

   VkCommandBuffer cb;
   VkResult r = VK_SUCCESS;
   CHECK(scene >= 1 && scene <= 2, "bad scene");
   if (!m13 && !loadstore) {   /* --m13/--loadstore dump only their own frames: the decoder's REQ_RESOURCE rule is per dump, not per frame */
      struct vk_command_buffer *vcmd = new_cmd(pool, &cb);
      record_scene(cb, &k_scenes[scene - 1], vbh);
      r = EndCommandBuffer(cb);
      CHECK(r == VK_SUCCESS, "EndCommandBuffer %d", r);
      struct mali_cmd_profile pixel_prof = {0};
      mali_cmd_profile = &pixel_prof;
      r = mali_cmd_submit(vcmd);
      mali_cmd_profile = NULL;
      CHECK(r == VK_SUCCESS, "mali_cmd_submit %d", r);
      CHECK(pixel_prof.pixel_passes == 1 && pixel_prof.pixel_area == W * H && pixel_prof.pixel_fb == W * H &&
            pixel_prof.pixel_clear == 1 && pixel_prof.pixel_load == 0 && pixel_prof.pixel_msaa == 0,
            "pixel profile: passes %llu area %llu fb %llu clear %llu load %llu",
            (unsigned long long)pixel_prof.pixel_passes, (unsigned long long)pixel_prof.pixel_area,
            (unsigned long long)pixel_prof.pixel_fb, (unsigned long long)pixel_prof.pixel_clear,
            (unsigned long long)pixel_prof.pixel_load);
      unsigned buckets = 0;
      for (unsigned i = 0; i < MALI_PIXEL_BUCKETS; i++)
         if (pixel_prof.pixel_hist.b[i].count) {
            const struct mali_pixel_bucket *b = &pixel_prof.pixel_hist.b[i];
            CHECK(b->fw == W && b->fh == H && b->rw == W && b->rh == H &&
                  b->load == MALI_PIXEL_CLEAR && b->samples == 1 && b->count == 1 && b->px == W * H,
                  "pixel histogram recorded frame");
            buckets++;
         }
      CHECK(buckets == 1, "one pixel histogram bucket");
      CHECK(F.nsubmit == 1, "frames submitted %u", F.nsubmit);
      printf("{\"test\":\"t_cmd%d\",\"scene\":%d,\"frames\":%u,\"pass\":%s}\n", ARCH, scene, F.nsubmit, g_fail ? "false" : "true");
   }
   if (extra) {
#if ARCH == 13
      const struct { const char *name; VkViewport vp; uint32_t lo, hi; } cases[] = {
         {"flipped", {0, H, W, -H, 0, 1}, 0, (W - 1) | ((H - 1) << 16)},
         {"flipped_clamped", {0, 100, W, -150, 0, 1}, 0, (W - 1) | (99u << 16)},
         {"positive", {0, 10, W, 100, 0, 1}, 10u << 16, (W - 1) | (109u << 16)},
         /* fully above the target: both y endpoints clamp to row 0 (panvk: CLAMP(max - 1, 0, ..) = 0) */
         {"flipped_offtarget", {0, -10, W, -20, 0, 1}, 0, (W - 1)},
         /* fractional endpoints truncate: x 0.5..255.5 -> 0..254 */
         {"fractional", {0.5f, 0.5f, W - 1.0f, H - 1.0f, 0, 1}, 0, (W - 2) | ((H - 2) << 16)},
         {"flipped_fractional", {0, H - 0.5f, W, -(H - 1.0f), 0, 1}, 0, (W - 1) | ((H - 2) << 16)},
         /* left edge off target with a fractional x: -100.5..155.5 -> 0..154 */
         {"flipped_left_off", {-100.5f, H, W, -H, 0, 1}, 0, 154u | ((H - 1) << 16)},
         /* larger than the framebuffer on every side: the box is not clipped to the target (the scissor does that) */
         {"oversized", {-W, 2 * H, 3 * W, -3 * H, 0, 1}, 0, (2 * W - 1) | ((2 * H - 1) << 16)},
      };
      for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
         VkCommandBuffer cbv;
         struct vk_command_buffer *vc = new_cmd(pool, &cbv);
         g_test_viewport = &cases[i].vp;
         record_scene(cbv, &k_scenes[0], vbh);
         CHECK(EndCommandBuffer(cbv) == VK_SUCCESS, "viewport %s end", cases[i].name);
         g_viewport_case = cases[i].name;
         g_viewport_expected[0] = cases[i].lo;
         g_viewport_expected[1] = cases[i].hi;
         CHECK(mali_cmd_submit(vc) == VK_SUCCESS, "viewport %s submit", cases[i].name);
         g_viewport_case = NULL;
         g_test_viewport = NULL;
      }
#endif
      uint32_t n0 = F.nsubmit;
      test_provoking(pool, vbh);
      (void)n0;
   }

   {   /* frame pool recycling: finished 64 KiB chunks are parked and reused, and a recycled (dirty) chunk still hands out zeroed blocks */
      struct mali_frame pf;
      memset(&pf, 0, sizeof pf);
      unsigned c0 = mali_frame_pool_cached();
      uint8_t *a = mali_frame_blk(&pf, 4096);
      CHECK(a != NULL, "pool blk");
      memset(a, 0xAB, 4096);
      mali_frame_finish(&pf);
      CHECK(mali_frame_pool_cached() == c0 + 1, "pool chunk not recycled: %u -> %u", c0, mali_frame_pool_cached());
      uint8_t *b = mali_frame_blk(&pf, 4096);
      CHECK(b == a && mali_frame_pool_cached() == c0, "pool chunk not reused (%p vs %p)", (void *)b, (void *)a);
      int nz = 0;
      for (int i = 0; b && i < 4096; i++)
         nz |= b[i];
      CHECK(!nz, "recycled block not zeroed");
      mali_frame_finish(&pf);
   }

   if (m13) {
      /* M13: an occlusion draw (OQ register + DCD occlusion mode), ops deferred out of the render pass, and an ops frame
       * (timestamp + availability, event wait, flush): 3 frames, the stream must pass the decoder's static rules (STORE_STATE waited). */
      VkCommandBuffer c3;
      struct vk_command_buffer *v5 = new_cmd(pool, &c3);
      g_occ_va = F.vb.gpu_va + 512;
      record_scene_ops(c3, &k_scenes[scene - 1], vbh);
      g_occ_va = 0;
      struct mali_op ops[4] = {{.kind = MALI_OP_TIMESTAMP, .va = F.vb.gpu_va + 256, .va2 = F.vb.gpu_va + 320},
                               {.kind = MALI_OP_AVAIL, .va = F.vb.gpu_va + 384, .val = 1},
                               {.kind = MALI_OP_EVENT_WAIT, .va = F.vb.gpu_va + 384},
                               {.kind = MALI_OP_FLUSH}};
      mali_cmd_push_ops(mali_cmd_buffer_from_vk(v5), ops, 4);
      r = EndCommandBuffer(c3);
      CHECK(r == VK_SUCCESS, "m13 end=%d", r);
      unsigned before = F.nsubmit;
      r = mali_cmd_submit(v5);
      CHECK(r == VK_SUCCESS && F.nsubmit == before + 3, "m13 submit %d frames=%u (want 3)", r, F.nsubmit - before);
      printf("{\"test\":\"t_cmd%d\",\"m13\":true,\"pass\":%s}\n", ARCH, g_fail ? "false" : "true");
   }
   if (extra) {
      test_bind_snapshots(pool, vbh);
      /* M15: vkCmdFillBuffer / vkCmdUpdateBuffer write their destination on the GPU, so the submission must mark
       * the BO written: the device->CPU fence wait CSYNCs only marked BOs and the app maps stale bytes otherwise. */
      {
         VkCommandBuffer cf;
         struct vk_command_buffer *vcf = new_cmd(pool, &cf);
         struct vk_buffer *fb = make_buffer(F.vb.gpu_va, 4096);
         VkBuffer fbh = vk_buffer_to_handle(fb);
         uint32_t word = 0x11223344u;
         g_fake_buf_mem = (struct mali_memory *)(uintptr_t)0x2b2b;
         mali_CmdFillBuffer(cf, fbh, 0, 4096, 0);
         mali_CmdUpdateBuffer(cf, fbh, 0, sizeof word, &word);
         struct mali_cmd_buffer *cfm = mali_cmd_buffer_from_vk(vcf);
         CHECK(cfm->nwrote == 1 && cfm->wrote[0] == g_fake_buf_mem,
               "fill/update not marked GPU-written (nwrote %u, want 1 at the buffer's memory)", cfm->nwrote);
         g_fake_buf_mem = NULL;
      }
      test_push_prefix(vbh);
      /* 1. unsupported features surface as VK_ERROR_FEATURE_NOT_PRESENT at vkEndCommandBuffer, they never crash */
      VkCommandBuffer c2;
      new_cmd(pool, &c2);
      {
         VkRenderingAttachmentInfo ca;
         VkRenderingInfo ri = rendering_info(&ca, false);
         ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
         mali_CmdBeginRendering(c2, &ri);
      }
      r = EndCommandBuffer(c2);
      CHECK(r == VK_ERROR_FEATURE_NOT_PRESENT, "loadOp LOAD end=%d", r);

      /* VK_KHR_load_store_op_none: LOAD_OP_NONE discards the old contents, so it must not take the LOAD path (no preload draw) and is
       * accepted where DONT_CARE is; the full per-attachment matrix is --loadstore */
      new_cmd(pool, &c2);
      {
         VkRenderingAttachmentInfo ca;
         VkRenderingInfo ri = rendering_info(&ca, false);
         ca.loadOp = VK_ATTACHMENT_LOAD_OP_NONE_KHR;
         mali_CmdBeginRendering(c2, &ri);
         mali_CmdEndRendering(c2);
      }
      r = EndCommandBuffer(c2);
      CHECK(r == VK_SUCCESS, "loadOp NONE must not preload, end=%d", r);
      {
         struct mali_cmd_buffer *vnn = mali_cmd_buffer_from_vk(vk_command_buffer_from_handle(c2));
         CHECK(vnn->nframes == 1 && vnn->frames[0].ndraws == 0, "loadOp NONE recorded %u frames / %u preload draws", vnn->nframes,
               vnn->nframes ? vnn->frames[0].ndraws : 0u);
      }
      struct vk_command_buffer *vn = new_cmd(pool, &c2);
      {
         VkRenderingAttachmentInfo ca;
         VkRenderingInfo ri = rendering_info(&ca, true);
         ca.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
         mali_CmdBeginRendering(c2, &ri);
         mali_CmdEndRendering(c2);
      }
      r = EndCommandBuffer(c2);
      CHECK(r == VK_SUCCESS, "storeOp NONE end=%d", r);
      (void)vn;

      /* VK_KHR_maintenance6: PushConstants2 forwards to the 1.0 path (small push ok, oversize rejected the same way);
       * BindDescriptorSets2 with a null layout is rejected */
      {
         uint32_t pv[4] = {1, 2, 3, 4};
         VkPushConstantsInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO_KHR, .layout = (VkPipelineLayout)(uintptr_t)0,
                                      .stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .offset = 0, .size = sizeof pv, .pValues = pv};
         new_cmd(pool, &c2);
         mali_CmdPushConstants2KHR(c2, &pi);
         r = EndCommandBuffer(c2);
         CHECK(r == VK_SUCCESS, "PushConstants2 end=%d", r);
         pi.offset = 1u << 20;
         new_cmd(pool, &c2);
         mali_CmdPushConstants2KHR(c2, &pi);
         r = EndCommandBuffer(c2);
         CHECK(r == VK_ERROR_FEATURE_NOT_PRESENT, "PushConstants2 oversize end=%d", r);
         VkBindDescriptorSetsInfoKHR bi = {.sType = VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO_KHR, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
         new_cmd(pool, &c2);
         mali_CmdBindDescriptorSets2KHR(c2, &bi);
         r = EndCommandBuffer(c2);
         CHECK(r == VK_ERROR_FEATURE_NOT_PRESENT, "BindDescriptorSets2 null layout end=%d", r);
      }

      new_cmd(pool, &c2);
      mali_CmdDrawIndexed(c2, 3, 1, 0, 0, 0);
      r = EndCommandBuffer(c2);
      CHECK(r == VK_ERROR_FEATURE_NOT_PRESENT, "indexed end=%d", r);

      /* Multi-draw preserves the API index even when an empty draw emits no record. */
      {
         struct vk_command_buffer *vc = new_cmd(pool, &c2);
         struct mali_cmd_buffer *mc = mali_cmd_buffer_from_vk(vc);
         VkRenderingAttachmentInfo ca;
         VkRenderingInfo ri = rendering_info(&ca, true);
         mali_CmdBeginRendering(c2, &ri);
         mali_CmdBindPipeline(c2, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)(uintptr_t)1);
         struct { VkMultiDrawInfoEXT d; uint32_t pad; } v[] = {
            {{4, 3}, 0}, {{9, 0}, 0}, {{17, 6}, 0}
         };
         mali_CmdDrawMultiEXT(c2, 3, &v[0].d, 2, 7, sizeof v[0]);
         CHECK(mc->cur.ndraws == 2, "multi draws %u", mc->cur.ndraws);
         if (mc->cur.ndraws == 2) {
            struct mali_rec *a = &mc->cur.draws[0], *b = &mc->cur.draws[1];
            CHECK(a->first_vertex == 4 && a->count == 3 && a->draw_id == 0 &&
                  b->first_vertex == 17 && b->count == 6 && b->draw_id == 2 &&
                  b->instance_count == 2 && b->first_instance == 7, "multi draw fields");
         }
         mc->ib_va = F.vb.gpu_va;
         mc->ib_size = 2;
         struct { VkMultiDrawIndexedInfoEXT d; uint32_t pad; } ix[] = {
            {{3, 5, -4}, 0}, {{12, 8, 9}, 0}
         };
         mali_CmdDrawMultiIndexedEXT(c2, 2, &ix[0].d, 3, 11, sizeof ix[0], NULL);
         int32_t override = -13;
         mali_CmdDrawMultiIndexedEXT(c2, 2, &ix[0].d, 4, 15, sizeof ix[0], &override);
         CHECK(mc->cur.ndraws == 6, "indexed multi draws %u", mc->cur.ndraws);
         if (mc->cur.ndraws == 6) {
            struct mali_rec *a = &mc->cur.draws[2], *b = &mc->cur.draws[3], *c = &mc->cur.draws[5];
            CHECK(a->indexed && a->first_index == 3 && a->count == 5 && (int32_t)a->first_vertex == -4 &&
                  b->first_index == 12 && b->count == 8 && b->first_vertex == 9 && b->draw_id == 1 &&
                  b->instance_count == 3 && b->first_instance == 11 &&
                  (int32_t)c->first_vertex == -13 && c->draw_id == 1 &&
                  c->instance_count == 4 && c->first_instance == 15, "indexed multi draw fields");
         }
         mali_CmdBindIndexBuffer(c2, VK_NULL_HANDLE, 0, VK_INDEX_TYPE_UINT32);
         mali_CmdDrawIndexed(c2, 3, 1, 0, 2, 0);
         CHECK(mc->cur.ndraws == 7 && mc->cur.draws[6].indexed && mc->cur.draws[6].index_null &&
               mc->cur.draws[6].index_va != 0 && mc->cur.draws[6].index_bytes == 0 &&
               mc->cur.draws[6].index_size == 4, "null index direct record");
         uint32_t args[] = {3, 1, 0, 0, 0, 1};
         struct mali_memory mem = {0};
         mem.bo.cpu = args;
         struct mali_buffer ib = {0};
         VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizeof args,
                                  .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
         vk_buffer_init(&mali_device_from_handle(dev)->vk, &ib.vk, &bi);
         ib.vk.size = sizeof args;
         ib.mem = &mem;
         VkBuffer bh = mali_buffer_to_handle(&ib);
         mali_CmdDrawIndexedIndirectCount(c2, bh, 0, bh, 20, 1, 20);
         CHECK(mc->cur.ndraws == 8 && mc->cur.draws[7].indexed && mc->cur.draws[7].index_null &&
               mc->cur.draws[7].index_va != 0 && mc->cur.draws[7].index_bytes == 0 &&
               mc->cur.draws[7].index_size == 4 && mc->cur.draws[7].ind_count,
               "null index indirect count record");
         /* CTS maintenance5/6 indexed indirect count: null index binding via
          * BindIndexBuffer2 and an indirect command whose indexCount is zero. */
         mali_CmdBindIndexBuffer2KHR(c2, VK_NULL_HANDLE, 0, 0, VK_INDEX_TYPE_UINT32);
         args[0] = 0;
         mali_CmdDrawIndexedIndirectCount(c2, bh, 0, bh, 20, 1, 20);
         CHECK(mc->cur.ndraws == 9 && mc->cur.draws[8].indexed && mc->cur.draws[8].index_null &&
               mc->cur.draws[8].index_va != 0 && mc->cur.draws[8].index_bytes == 0 &&
               mc->cur.draws[8].index_size == 4 && mc->cur.draws[8].ind_count,
               "BindIndexBuffer2 null indexed indirect count record");
         mali_CmdEndRendering(c2);
         CHECK(EndCommandBuffer(c2) == VK_SUCCESS, "multi draw end");
      }

      /* 2. clear-only frame: vkCmdClearColorImage -> geometry-less FBD + RUN_FRAGMENT, no IDVS */
      DFN(CmdClearColorImage);
      struct vk_command_buffer *v3 = new_cmd(pool, &c2);
      VkClearColorValue cc = {.float32 = {0.0f, 0.5f, 1.0f, 1.0f}};
      VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      unsigned before = F.nsubmit;
      CmdClearColorImage(c2, (VkImage)(uintptr_t)1, VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &rng);
      r = EndCommandBuffer(c2);
      CHECK(r == VK_SUCCESS, "clear image end=%d", r);
      r = mali_cmd_submit(v3);
      CHECK(r == VK_SUCCESS && F.nsubmit == before + 1, "clear-only submit %d n=%u", r, F.nsubmit - before);

      /* 3. full-area vkCmdClearAttachments before the first draw folds into the loadOp CLEAR; after a draw it is rejected */
      DFN(CmdBindPipeline);
      DFN(CmdBindVertexBuffers);
      DFN(CmdDraw);
      struct vk_command_buffer *v4 = new_cmd(pool, &c2);
      VkRenderingAttachmentInfo ca;
      VkRenderingInfo ri = rendering_info(&ca, false);
      mali_CmdBeginRendering(c2, &ri);
      VkClearAttachment cat = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0};
      cat.clearValue.color.float32[0] = 1.0f;
      VkClearRect crect = {.rect = {{0, 0}, {W, H}}, .layerCount = 1};
      mali_CmdClearAttachments(c2, 1, &cat, 1, &crect);
      mali_CmdEndRendering(c2);
      r = EndCommandBuffer(c2);
      CHECK(r == VK_SUCCESS, "ClearAttachments fold end=%d", r);
      before = F.nsubmit;
      r = mali_cmd_submit(v4);
      CHECK(r == VK_SUCCESS && F.nsubmit == before + 1, "fold submit %d", r);

      /* logicOpEnable is command-buffer state, not a draw property: a depth-only pass can retain it from an
       * earlier colour pipeline. It cannot change any output there, so the draw must stay valid. */
      {
         struct vk_command_buffer *vz = new_cmd(pool, &c2);
         vz->dynamic_graphics_state.cb.logic_op_enable = true;
         VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                         .imageView = (VkImageView)(uintptr_t)2,
                                         .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
         da.clearValue.depthStencil.depth = 1.0f;
         VkRenderingInfo zr = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {W, H}}, .layerCount = 1,
                               .colorAttachmentCount = 0, .pDepthAttachment = &da};
         mali_CmdBeginRendering(c2, &zr);
         CmdBindPipeline(c2, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)(uintptr_t)1);
         VkDeviceSize zoff = 0;
         CmdBindVertexBuffers(c2, 0, 1, &vbh, &zoff);
         CmdDraw(c2, 3, 1, 0, 0);
         mali_CmdEndRendering(c2);
         r = EndCommandBuffer(c2);
         CHECK(r == VK_SUCCESS, "depth-only retained logicOp end=%d", r);
      }
      test_triangle_coverage_flags();
      printf("{\"test\":\"t_cmd%d\",\"extra\":true,\"pass\":%s}\n", ARCH, g_fail ? "false" : "true");
   }
   if (loadstore) {
      struct mali_meta_dev seam = {.user = &F, .arch = ARCH, .alloc = hw_alloc, .free = ls_meta_free, .upload_shader = ls_upload};
      mali_meta_set_dev(&seam);
      test_msaa_zs_only(pool);
      test_msaa_zs_clear_in_pass(pool);
      static const struct ls_case cases[] = {
         {.name = "colour_none", .col = true, .lcol = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .pre = 0},
         {.name = "colour_dont_care", .col = true, .lcol = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .pre = 0},
         {.name = "colour_load", .col = true, .lcol = VK_ATTACHMENT_LOAD_OP_LOAD, .pre = 1},
         {.name = "colour_clear", .col = true, .lcol = VK_ATTACHMENT_LOAD_OP_CLEAR, .pre = 0},
         {.name = "mixed_colour_load_depth_none", .col = true, .dep = true, .lcol = VK_ATTACHMENT_LOAD_OP_LOAD,
          .ldep = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .pre = 1},
         {.name = "mixed_colour_none_depth_load", .col = true, .dep = true, .lcol = VK_ATTACHMENT_LOAD_OP_NONE_KHR,
          .ldep = VK_ATTACHMENT_LOAD_OP_LOAD, .pre = 1},
         {.name = "mixed_colour_none_depth_load_stencil_none", .col = true, .dep = true, .st = true,
          .lcol = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .ldep = VK_ATTACHMENT_LOAD_OP_LOAD, .lst = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .pre = 1},
         {.name = "mixed_colour_none_depth_none_stencil_load", .col = true, .dep = true, .st = true,
          .lcol = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .ldep = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .lst = VK_ATTACHMENT_LOAD_OP_LOAD, .pre = 1},
         {.name = "mixed_colour_none_depth_stencil_load", .col = true, .dep = true, .st = true,
          .lcol = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .ldep = VK_ATTACHMENT_LOAD_OP_LOAD, .lst = VK_ATTACHMENT_LOAD_OP_LOAD, .pre = 1},
         {.name = "depth_none", .dep = true, .ldep = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .pre = 0},
         {.name = "depth_d24_none", .col = true, .dep = true, .lcol = VK_ATTACHMENT_LOAD_OP_NONE_KHR,
          .ldep = VK_ATTACHMENT_LOAD_OP_NONE_KHR, .pre = 0, .dv = 4},
      };
      for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++)
         ls_pass(pool, &cases[i]);
      ls_ui_frame(pool, VK_ATTACHMENT_LOAD_OP_NONE_KHR, "none");
      ls_ui_frame(pool, VK_ATTACHMENT_LOAD_OP_LOAD, "load");
      mali_meta_set_dev(NULL);
      printf("{\"test\":\"t_cmd%d\",\"loadstore\":true,\"pass\":%s}\n", ARCH, g_fail ? "false" : "true");
   }
   if (extra) {
      test_null_index_poly();
      test_frame_append();
   }
   DestroyCommandPool(dev, pool, NULL);
   kb_queue_destroy(&F.q);
   return g_fail ? 1 : 0;
}
