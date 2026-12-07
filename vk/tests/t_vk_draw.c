/* SPDX-License-Identifier: MIT */
/* M9 test: Vulkan client draws a rotating triangle through the ICD (shader modules, graphics pipeline,
 * render pass, framebuffer, command buffer, queue submit, fence, host readback). Loader-free: dlopens the
 * ICD like t_queue --direct. One JSON line per case; exit 0 = all pass.
 *
 *   t_vk_draw --direct <icd.so> [--loop N] [--loop-reset] [--only triangle|two|depth|rot|idx16|idx32|scissor|viewport|multivp|clearatt|ring|pushfs|ubo|descupd|sets8|texture|depth16|depth32s8|stencil]
 *             [--spv-dir dir]
 * Pixel checks are skipped on the fake backend (MALI_BACKEND=fake): it renders nothing.
 * --loop N repeats the triangle case N times; --loop-reset reuses one command buffer via
 * vkResetCommandPool instead of allocating a fresh one each time.
 */
#define _DEFAULT_SOURCE
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define W 256
#define H 256

static VkFormat g_depfmt = VK_FORMAT_D32_SFLOAT;
static VkFormat g_colfmt = VK_FORMAT_R8G8B8A8_UNORM;   /* colour attachment format (4 or 8 bytes per texel) */
static VkFormat g_vfmt;   /* view (and render pass attachment) format when it differs from g_colfmt: MUTABLE_FORMAT image; 0 = same */
static unsigned g_colbpp = 4;
static float g_pcfs[4] = {0.75f, 0.25f, 0.5f, 1.0f};   /* MODE_PUSHFS fragment colour (linear); tests override it */
static VkFormat g_texfmt, g_texvfmt;   /* MODE_TEX source image / view format (0 = R8G8B8A8_UNORM; differs = MUTABLE_FORMAT) */
static const float *g_clear_f;   /* clear the colour attachment to these four floats (SNORM / UNORM16 / float RAW targets) */
static int g_nofs;      /* pipeline without a fragment stage (depth/stencil-only draw, no rasterizer discard) */
static int g_no_color_blend; /* 1: no FS colour output; 2: colour attachment 0 unused */
static int g_hostread;  /* record the colour-write -> HOST_READ dependency: the test reads the image through its mapping */
static int g_sparse;    /* vertex attributes at locations 0 and 2 (layout_skip): the skipped slot 1 is filled by the driver */
static int g_clearzs;   /* clearquad: the CmdClearAttachments after the draw also clears depth+stencil of the sub-rect */
static int g_nocol;     /* render pass with a depth attachment only (no colour attachment) */
static int g_dynstr;   /* dynamic VERTEX_INPUT_BINDING_STRIDE with a wrong static stride; the draw binds strides through CmdBindVertexBuffers2 */
static PFN_vkCmdBindVertexBuffers2 CmdBindVertexBuffers2_;
static int g_discard;   /* 1: rasterizerDiscardEnable with both stages, 2: vertex-only pipeline + discard */
static int g_clear_u;   /* clear the colour attachment to the integer value (200,100,50,7) instead of float zeros */
static int g_load;   /* two-pass LOAD test: store depth/stencil, and build s->rp2 = the same pass with loadOp LOAD */
static int g_fail, g_fake, g_loop = 1, g_reset;
/* R4 fixed-function state of the next scene_create()/scene_draw() (all zero = the old tests' state) */
static struct {
   int on;                      /* use fxz.vert (z = rot.w) and the fields below */
   VkCullModeFlags cull;
   int cw;                      /* VK_FRONT_FACE_CLOCKWISE instead of COUNTER_CLOCKWISE */
   int clamp, bias;
   int dclip;                   /* VK_EXT_depth_clip_enable: 0 = not chained, 1 = depthClipEnable FALSE, 2 = TRUE */
   float bias_c, bias_s, bias_clamp;
   int blend;
   VkBlendFactor sf, df;
   VkBlendOp op;
   uint32_t wmask;
   float bc[4];
   int poly;                    /* VkPolygonMode (0 fill, 1 line, 2 point), applied with or without .on */
   int dynpoly;                 /* poly is set with vkCmdSetPolygonModeEXT (pipeline polygonMode FILL + VK_DYNAMIC_STATE_POLYGON_MODE_EXT) */
   int dual;                    /* dual.frag (two outputs: o0 = varying colour, o1 = 0.5) instead of var.frag */
   int logic;                   /* 1 + VkLogicOp: static logicOpEnable */
   int dyn;                     /* cull/front face/bias/blend constants are set dynamically (the static pipeline values are wrong on purpose) */
} g_fx;
/* stencil test of the next scene (depth test is off then); values are Vulkan's */
struct st_state {
   int on;
   VkCompareOp cmp_f, cmp_b;
   VkStencilOp fail, dfail, pass;
   uint32_t cmask, wmask, ref, clear;
   int cw;                      /* front face = clockwise */
   int dyn;                     /* compare mask / write mask / reference are dynamic (the static values are wrong on purpose) */
};
static struct st_state g_st;
static VkPhysicalDeviceFeatures g_feat;
static double g_t_rec, g_t_sub;   /* scene_draw: record / QueueSubmit microseconds, summed */
static int g_share;   /* share test: 2 = alternate the scissor halves per draw, 3 = dynamic-UBO offset from g_share_off[] and firstInstance from g_share_fi[] */
static uint32_t g_share_off[8], g_share_fi[8];
static int g_dirty;   /* share_dirty: 1 viewport / 2 cull mode changes between draws, 3 = the same pipeline rebound before every draw
                        (push constants: the caller passes different rot[] values) */
static int g_inst;   /* share_inst: per-instance attribute pipeline; 1 = firstInstance / vertex-buffer-offset changes between draws, 2 = four identical draws */
static int g_dxvk;   /* dxvk_frame: second pipeline (cull back + alpha blend) and six dynamic states so the draw loop can churn state like DXVK */
static int g_material; /* opt-in fragment UBO array + nonzero offset regression */
static int g_material_template; /* strided descriptor-template update */
static int g_material_sparse; /* consecutive update across absent binding numbers */
static int g_dyn;   /* many_draws: dynamic-UBO descriptor offset per draw (the mdbench triangle shape) */
static PFN_vkCmdSetPolygonModeEXT CmdSetPolygonModeEXT_;
static PFN_vkCmdSetDepthClipEnableEXT CmdSetDepthClipEnableEXT_;   /* blitreplay: depthClipEnable via the dynamic state, if the extension is there */
static int g_have_eds3;      /* VK_EXT_extended_dynamic_state3 advertised, enabled, extendedDynamicState3PolygonMode set */
static int g_have_dclip;   /* VK_EXT_depth_clip_enable advertised and enabled */
static int g_have_dyn_dclip;   /* extendedDynamicState3DepthClipEnable advertised and enabled: the bit the dynamic
                                * VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT declaration and setter both need */
static VkPipelineRasterizationDepthClipStateCreateInfoEXT g_dce = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT};
static VkSampleCountFlags g_fbcounts;   /* limits.framebufferColorSampleCounts */
static const char *g_only, *g_spv = "shader";
/* Lane 1 of notes/gs-design.md §4 (geometry shaders): the geometry module of the next scene, and two knobs the gs_reject
 * case needs (an input-assembly topology other than the triangle list, and "this pipeline creation must fail"). */
static const char *g_gs;
static VkPrimitiveTopology g_topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
static int g_gs_expect_fail;
static int g_msaa;   /* 1: 4x MSAA colour + resolve attachment, 2: additionally sampleShadingEnable (the cases gate on the driver's advertised counts, not on MALI_EXPERIMENTAL_MSAA) */
static int g_msaa_store;   /* g_msaa: storeOp STORE on the 4x attachment (samples stored, resolve in a separate pass) instead of DONT_CARE (hardware Average) */
static int g_msds;   /* g_msaa: the depth/stencil attachment is 4x as well (msaa_load_stencil: the CMF/CEF shape, zink LOADs a multisampled stencil) */
static int g_nocolour_load;   /* g_load: the LOAD pass clears colour instead of loading it (the msaa stencil mask is read through a CLEAR colour pass) */
static struct st_state g_st2;  /* second pipeline (s->pipe2) for the LOAD pass: reads the stencil mask the first pass stored */

/* MODE_SHAREIDX stays BELOW MODE_PUSHFS: the >= MODE_PUSHFS test means "the full-screen indexed quad", and that branch must not bind
 * an index buffer of its own before the share_idx draws (the point of that case is the exact index-buffer register sequence). */
enum { MODE_TRI, MODE_IDX16, MODE_IDX32, MODE_CLEARATT, MODE_CLEARQUAD, MODE_SCISSOR, MODE_VPORT, MODE_MVP, MODE_SHAREIDX, MODE_PUSHFS, MODE_TEX, MODE_UBO, MODE_DESCUPD, MODE_MDI, MODE_SETS8, MODE_INDGPU };

#define CASE_ON(n) ((!g_only || !strcmp(g_only, n)) && !case_skipped(n))
/* MALI_SKIP_CASES="a,b": cases to leave out (farm --env route: lets one failing case be isolated without a phone shell) */
static int
case_skipped(const char *n)
{
   const char *e = getenv("MALI_SKIP_CASES");
   size_t l = strlen(n);
   for (; e && *e; e++)
      if (!strncmp(e, n, l) && (e[l] == ',' || !e[l]) && (e == getenv("MALI_SKIP_CASES") || e[-1] == ','))
         return 1;
   return 0;
}
#define CHECK(c, ...)                                                                              \
   do {                                                                                            \
      if (!(c)) {                                                                                  \
         printf("{\"fail\":\"%s:%d\",\"expr\":\"%s\",\"detail\":\"", __FILE__, __LINE__, #c);     \
         printf(__VA_ARGS__);                                                                      \
         printf("\"}\n");                                                                          \
         g_fail = 1;                                                                               \
         return 0;                                                                                 \
      }                                                                                            \
   } while (0)

#define DEV_FNS(X)                                                                                 \
   X(DestroyDevice) X(GetDeviceQueue) X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) X(InvalidateMappedMemoryRanges) X(FlushMappedMemoryRanges)  \
   X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) X(QueueSubmit) X(DeviceWaitIdle)  \
   X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory)                  \
   X(CreateImageView) X(DestroyImageView) X(GetImageSubresourceLayout) X(CreateBuffer)             \
   X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) X(CreateShaderModule)       \
   X(DestroyShaderModule) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateRenderPass)      \
   X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateGraphicsPipelines)       \
   X(DestroyPipeline) X(CreateCommandPool) X(DestroyCommandPool) X(ResetCommandPool)                \
   X(AllocateCommandBuffers) X(FreeCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer)        \
   X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdSetViewport) X(CmdSetScissor)  \
   X(CmdBindVertexBuffers) X(CmdBindVertexBuffers2) X(CmdPushConstants) X(CmdDraw) X(CmdDrawIndexed) X(CmdBindIndexBuffer) X(CmdDrawIndexedIndirect)  \
   X(CmdDrawIndirect) X(CreateComputePipelines) X(CmdDispatch) \
   X(CmdClearAttachments) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout)  \
   X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateSampler) \
   X(DestroySampler) X(CmdBindDescriptorSets) X(CreateQueryPool) X(DestroyQueryPool)       \
   X(CmdSetStencilReference) X(CmdSetStencilCompareMask) X(CmdSetStencilWriteMask) X(CmdSetCullMode) X(CmdSetFrontFace) X(CmdSetDepthBias) X(CmdSetBlendConstants) X(CmdResetQueryPool) X(CmdBeginQuery) X(CmdEndQuery) X(GetQueryPoolResults) \
   X(CmdBeginRendering) X(CmdEndRendering) X(CmdPipelineBarrier2) X(CmdPipelineBarrier) X(CmdSetViewportWithCount)      \
   X(CmdSetScissorWithCount) X(CmdSetLineWidth) X(CmdSetDepthBoundsTestEnable) X(CmdSetPrimitiveTopology)    \
   X(CmdSetDepthTestEnable) X(CmdSetDepthWriteEnable) X(CmdSetDepthCompareOp)                      \
   X(CmdSetStencilTestEnable) X(CmdSetStencilOp)                                                   \
   X(CmdSetRasterizerDiscardEnable) X(CmdSetDepthBiasEnable) X(CmdSetPrimitiveRestartEnable)

#define DECL(n) static PFN_vk##n n;
DEV_FNS(DECL)
static PFN_vkCreateDescriptorUpdateTemplate CreateDescriptorUpdateTemplate;
static PFN_vkUpdateDescriptorSetWithTemplate UpdateDescriptorSetWithTemplate;
static PFN_vkDestroyDescriptorUpdateTemplate DestroyDescriptorUpdateTemplate;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties memprops;

static double
now_us(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static int
memtype(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want)
         return (int)i;
   return -1;
}

static VkShaderModule
load_spv(const char *name)
{
   char path[512];
   snprintf(path, sizeof path, "%s/%s", g_spv, name);
   FILE *f = fopen(path, "rb");
   if (!f) { printf("{\"fail\":\"open %s\"}\n", path); return VK_NULL_HANDLE; }
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   uint32_t *buf = malloc(n);
   if (fread(buf, 1, n, f) != (size_t)n) { fclose(f); free(buf); return VK_NULL_HANDLE; }
   fclose(f);
   VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n, .pCode = buf};
   VkShaderModule m = VK_NULL_HANDLE;
   if (CreateShaderModule(dev, &ci, NULL, &m) != VK_SUCCESS)
      m = VK_NULL_HANDLE;
   free(buf);
   return m;
}

/* ------------------------------------------------------------------ scene */
struct scene {
   int depth;
   VkShaderModule vs, fs, gs;
   VkPipelineLayout layout;
   VkRenderPass rp, rp2;
   int second;   /* scene_draw uses rp2 (LOAD) */
   VkPipeline pipe, pipe2;
   VkImage col, dep;
   VkDeviceMemory colmem, depmem, vbmem;
   VkImageView colv, depv;
   VkFramebuffer fb;
   VkBuffer vb[2];
   VkCommandPool pool;
   VkCommandBuffer cb; /* reused with --loop-reset */
   uint8_t *px;
   uint32_t pitch;
   VkBuffer ib;
   VkBuffer ib2;  /* MODE_SHAREIDX: a second index buffer in the same allocation (only the VA differs from ib) */
   VkDeviceMemory ibmem;
   int mode;     /* MODE_* */
   VkDescriptorSetLayout dsl;
   VkDescriptorPool dpool;
   VkDescriptorSet dset[2];
   VkDescriptorSet dset8[8]; /* MODE_SETS8: eight sets bound in one draw */
   VkDescriptorSetLayout dsl8[8]; /* persistent set-layout array (a stack array dangled behind the pipeline layout) */
   VkBuffer args;            /* MODE_INDGPU: the VkDrawIndirectCommand array a compute job writes (zeroed by the host) */
   VkDeviceMemory argsmem;
   uint8_t *argsp;           /* mapped, 64 bytes: read back after the fence to see what the GPU wrote */
   VkShaderModule csm;       /* MODE_INDGPU: indargs.comp */
   VkDescriptorSetLayout cdsl;
   VkDescriptorPool cpool;
   VkDescriptorSet cset;
   VkPipelineLayout clayout;
   VkPipeline cpipe;         /* MODE_INDGPU: the compute pipeline that writes the draw command */
   VkBuffer ubo[8];          /* uniform buffers (colours) */
   VkDeviceMemory ubomem;
   uint8_t *ubop;            /* mapped, 256 bytes per buffer */
   VkImage tim;
   VkDeviceMemory timem;
   VkImageView tiv;
   VkSampler smp;
   VkImage msi;              /* g_msaa: the 4-sample colour image (col is its single-sample resolve target) */
   VkDeviceMemory msmem;
   VkImageView msv;
};

static int
scene_create(struct scene *s, int depth)
{
   /* s->mode is an INPUT: callers must initialise the struct. An uninitialised stack `struct scene` made mode random per process (low half of
    * an ASLR pointer): >= MODE_PUSHFS drew the full-screen indexed quad instead of the triangle (coverage 65536, ~50 % of runs on the CMF). */
   int mode = s->mode;
   memset(s, 0, sizeof *s);
   s->mode = mode;
   s->depth = depth;
   const char *vsn = g_inst ? "inst_attr.vert.spv" : g_sparse ? "rot_sparse.vert.spv" : g_fx.on ? "fxz.vert.spv" : "rot.vert.spv", *fsn = "var.frag.spv";
   if (g_no_color_blend == 1) fsn = "no_color.frag.spv";
   if (g_fx.dual) fsn = "dual.frag.spv";
   if (mode == MODE_TEX) { vsn = "tex.vert.spv"; fsn = "tex.frag.spv"; }
   if (mode == MODE_UBO || mode == MODE_DESCUPD || mode == MODE_SETS8) fsn = "ubo.frag.spv";
   if (mode == MODE_SETS8) fsn = "sets8.frag.spv";
   if (g_material) fsn = g_material_sparse ? "material_sparse.frag.spv" : "material_ubo.frag.spv";
   if (mode == MODE_PUSHFS) fsn = "pc.frag.spv";
   s->vs = load_spv(vsn);
   s->fs = load_spv(fsn);
   if (g_gs) s->gs = load_spv(g_gs);
   CHECK(s->vs && s->fs && (!g_gs || s->gs), "shader modules %s %s%s%s", vsn, fsn, g_gs ? " " : "", g_gs ? g_gs : "");

   VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .offset = 0, .size = 16};
   if (mode == MODE_PUSHFS) { pcr.stageFlags |= VK_SHADER_STAGE_FRAGMENT_BIT; pcr.size = 32; }
   VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
   if (mode == MODE_TEX || mode == MODE_UBO || mode == MODE_DESCUPD || mode == MODE_SETS8) {
      VkDescriptorSetLayoutBinding lb = {.binding = g_material ? 9 : 0, .descriptorCount = g_material ? 4 : 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
         .descriptorType = mode == MODE_TEX ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : g_dyn ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
      VkDescriptorSetLayoutBinding sparse[2] = {lb, lb};
      sparse[0].descriptorCount = 3;
      sparse[1].binding = 12;
      sparse[1].descriptorCount = 1;
      VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .bindingCount = g_material_sparse ? 2 : 1, .pBindings = g_material_sparse ? sparse : &lb};
      CHECK(CreateDescriptorSetLayout(dev, &dli, NULL, &s->dsl) == VK_SUCCESS, "dsl");
      for (unsigned i = 0; i < 8; i++) s->dsl8[i] = s->dsl;
      VkDescriptorSetLayout *l8 = s->dsl8;
      unsigned nset = mode == MODE_SETS8 ? 8 : 2;   /* MODE_SETS8: eight identical layouts, all bound in one draw */
      pli.setLayoutCount = mode == MODE_SETS8 ? 8 : g_material ? 2 : 1;
      pli.pSetLayouts = l8;
      VkDescriptorPoolSize ps = {lb.descriptorType, nset * lb.descriptorCount};
      VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = nset,
                                        .poolSizeCount = 1, .pPoolSizes = &ps};
      CHECK(CreateDescriptorPool(dev, &dpi, NULL, &s->dpool) == VK_SUCCESS, "dpool");
      VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->dpool,
                                         .descriptorSetCount = nset, .pSetLayouts = l8};
      CHECK(AllocateDescriptorSets(dev, &dai, mode == MODE_SETS8 ? s->dset8 : s->dset) == VK_SUCCESS, "alloc sets");
   }
   CHECK(CreatePipelineLayout(dev, &pli, NULL, &s->layout) == VK_SUCCESS, "pipeline layout");

   /* colour image: linear RGBA8, host visible so the test can read it back. g_vfmt: the view format differs from the
    * image format (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT), as zink presents an SRGB view of a UNORM swapchain image. */
   const VkFormat colvfmt = g_vfmt ? g_vfmt : g_colfmt;
   VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                           .format = g_colfmt, .extent = {W, H, 1}, .mipLevels = 1,
                           .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
                           .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           .flags = colvfmt != g_colfmt ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                           .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
   CHECK(CreateImage(dev, &ii, NULL, &s->col) == VK_SUCCESS, "colour image");
   VkMemoryRequirements mr;
   GetImageMemoryRequirements(dev, s->col, &mr);
   int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
   CHECK(mt >= 0, "no host visible type");
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                              .memoryTypeIndex = mt};
   CHECK(AllocateMemory(dev, &ai, NULL, &s->colmem) == VK_SUCCESS, "colour mem");
   CHECK(BindImageMemory(dev, s->col, s->colmem, 0) == VK_SUCCESS, "bind colour");
   CHECK(MapMemory(dev, s->colmem, 0, VK_WHOLE_SIZE, 0, (void **)&s->px) == VK_SUCCESS, "map colour");
   VkImageSubresource sr = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
   VkSubresourceLayout sl;
   GetImageSubresourceLayout(dev, s->col, &sr, &sl);
   s->pitch = (uint32_t)sl.rowPitch;
   s->px += sl.offset;
   VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->col,
                               .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = g_vfmt ? g_vfmt : g_colfmt,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   CHECK(CreateImageView(dev, &vi, NULL, &s->colv) == VK_SUCCESS, "colour view");

   VkImageView atts[3] = {s->colv, VK_NULL_HANDLE, VK_NULL_HANDLE};   /* [2] only with g_msds: 4x depth/stencil next to the 4x colour and its resolve */
   if (g_msaa) {
      VkImageCreateInfo mi = ii;
      mi.samples = VK_SAMPLE_COUNT_4_BIT;
      mi.tiling = VK_IMAGE_TILING_OPTIMAL;
      mi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      CHECK(CreateImage(dev, &mi, NULL, &s->msi) == VK_SUCCESS, "4-sample colour image");
      GetImageMemoryRequirements(dev, s->msi, &mr);
      VkMemoryAllocateInfo ma = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                 .memoryTypeIndex = memtype(mr.memoryTypeBits, 0)};
      CHECK(AllocateMemory(dev, &ma, NULL, &s->msmem) == VK_SUCCESS, "msaa mem");
      CHECK(BindImageMemory(dev, s->msi, s->msmem, 0) == VK_SUCCESS, "bind msaa");
      VkImageViewCreateInfo mv = vi;
      mv.image = s->msi;
      CHECK(CreateImageView(dev, &mv, NULL, &s->msv) == VK_SUCCESS, "msaa view");
      atts[0] = s->msv;      /* attachment 0 = MSAA, attachment 1 = the resolve image (colv) */
      atts[1] = s->colv;
   }
   if (depth) {
      VkImageCreateInfo di = ii;
      di.format = g_depfmt;
      di.tiling = VK_IMAGE_TILING_OPTIMAL;
      di.samples = g_msds ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT;
      di.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
      CHECK(CreateImage(dev, &di, NULL, &s->dep) == VK_SUCCESS, "depth image");
      GetImageMemoryRequirements(dev, s->dep, &mr);
      mt = memtype(mr.memoryTypeBits, 0);
      VkMemoryAllocateInfo da = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                 .memoryTypeIndex = mt};
      CHECK(AllocateMemory(dev, &da, NULL, &s->depmem) == VK_SUCCESS, "depth mem");
      CHECK(BindImageMemory(dev, s->dep, s->depmem, 0) == VK_SUCCESS, "bind depth");
      VkImageViewCreateInfo dv = vi;
      dv.image = s->dep;
      dv.format = g_depfmt;
      dv.subresourceRange.aspectMask = g_depfmt == VK_FORMAT_D32_SFLOAT_S8_UINT || g_depfmt == VK_FORMAT_D24_UNORM_S8_UINT ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) :
                                        g_depfmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
      CHECK(CreateImageView(dev, &dv, NULL, &s->depv) == VK_SUCCESS, "depth view");
      atts[g_msds ? 2 : 1] = s->depv;   /* g_msds: attachment 1 is the colour resolve target */
   }

   const int datt_i = g_nocol ? 0 : g_msds ? 2 : 1;   /* the depth/stencil attachment's index */
   const int natt = g_nocol ? 1 : g_msds ? 3 : depth || g_msaa ? 2 : 1;
   VkAttachmentDescription ad[3] = {
      {.format = colvfmt, .samples = VK_SAMPLE_COUNT_1_BIT,
       .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
       .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
       .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_GENERAL},
      {.format = g_depfmt, .samples = VK_SAMPLE_COUNT_1_BIT,
       .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
       .stencilLoadOp = g_st.on ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
       .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
   const VkAttachmentDescription datt = ad[1];   /* the plain depth/stencil description, before [1] is reused as the resolve target */
   if (g_msaa) {
      ad[0].samples = VK_SAMPLE_COUNT_4_BIT;
      ad[0].storeOp = g_msaa_store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
      ad[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      ad[1] = ad[0];
      ad[1].samples = VK_SAMPLE_COUNT_1_BIT;
      ad[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      ad[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      ad[1].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
      if (g_msds) {   /* the 4x depth/stencil is a THIRD attachment: attachment 1 stays the single-sample resolve target */
         ad[2] = datt;
         ad[2].samples = VK_SAMPLE_COUNT_4_BIT;
      }
   }
   if (g_nocol)
      ad[0] = ad[1];   /* the depth attachment becomes attachment 0; the colour image is created but not attached */
   VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   if (g_no_color_blend == 2) cref.attachment = VK_ATTACHMENT_UNUSED;
   VkAttachmentReference rref = {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkAttachmentReference dref = {datt_i, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   VkSubpassDescription sp = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = g_nocol ? 0 : 1,
                              .pColorAttachments = g_nocol ? NULL : &cref, .pResolveAttachments = g_msaa ? &rref : NULL,
                              .pDepthStencilAttachment = depth ? &dref : NULL};
   VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = natt,
                                 .pAttachments = ad, .subpassCount = 1, .pSubpasses = &sp};
   if (g_load) {
      ad[datt_i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      if (g_st.on) ad[datt_i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
   }
   CHECK(CreateRenderPass(dev, &rpi, NULL, &s->rp) == VK_SUCCESS, "render pass");
   if (g_load) {
      /* the second pass over the same attachments: LOAD everything the first one stored */
      if (!g_nocolour_load) {
         ad[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
         ad[0].initialLayout = VK_IMAGE_LAYOUT_GENERAL;
      }
      if (g_msds) {   /* the resolve target is written by the deferred MSAA resolve of pass 1 */
         ad[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
         ad[1].initialLayout = VK_IMAGE_LAYOUT_GENERAL;
      }
      ad[datt_i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      ad[datt_i].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      if (g_st.on) ad[datt_i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      CHECK(CreateRenderPass(dev, &rpi, NULL, &s->rp2) == VK_SUCCESS, "render pass (LOAD)");
   }
   if (g_nocol)
      atts[0] = atts[1];
   VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s->rp,
                                  .attachmentCount = natt, .pAttachments = atts, .width = W, .height = H,
                                  .layers = 1};
   CHECK(CreateFramebuffer(dev, &fbi, NULL, &s->fb) == VK_SUCCESS, "framebuffer");

   /* vertex buffers: binding 0 position, binding 1 colour */
   /* vertices 0..2 triangle; 3..6 a quad (-.5..+.5) drawn indexed with vertexOffset 3 */
   static const float pos[44] = {-.5f, -.5f, 0, 1, .5f, -.5f, 0, 1, 0, .5f, 0, 1,
                                 -.5f, -.5f, 0, 1, .5f, -.5f, 0, 1, -.5f, .5f, 0, 1, .5f, .5f, 0, 1,
                                 -1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1};
   static const float colr[44] = {1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1,
                                  1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1, 1, 1, 1, 1,
                                  0, 0, 0, 1, 1, 0, 0, 1, 0, 1, 0, 1, 1, 1, 0, 1};
   VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256,
                            .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT};
   for (int i = 0; i < 2; i++)
      CHECK(CreateBuffer(dev, &bi, NULL, &s->vb[i]) == VK_SUCCESS, "vertex buffer");
   GetBufferMemoryRequirements(dev, s->vb[0], &mr);
   VkDeviceSize stride = (mr.size + mr.alignment - 1) & ~(mr.alignment - 1);
   VkMemoryAllocateInfo va = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = stride * 2,
                              .memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
   CHECK(AllocateMemory(dev, &va, NULL, &s->vbmem) == VK_SUCCESS, "vb mem");
   uint8_t *vp;
   CHECK(MapMemory(dev, s->vbmem, 0, VK_WHOLE_SIZE, 0, (void **)&vp) == VK_SUCCESS, "map vb");
   memcpy(vp, pos, sizeof pos);
   memcpy(vp + stride, colr, sizeof colr);
   UnmapMemory(dev, s->vbmem);
   CHECK(BindBufferMemory(dev, s->vb[0], s->vbmem, 0) == VK_SUCCESS, "bind vb0");
   CHECK(BindBufferMemory(dev, s->vb[1], s->vbmem, stride) == VK_SUCCESS, "bind vb1");

   /* index buffer: u16 {0,1,2,2,1,3} at byte 0, u32 same at byte 16 */
   VkBufferCreateInfo ibi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 128,
                             .usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
   CHECK(CreateBuffer(dev, &ibi, NULL, &s->ib) == VK_SUCCESS, "index buffer");
   GetBufferMemoryRequirements(dev, s->ib, &mr);
   VkMemoryAllocateInfo ia = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size * 2,
                              .memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
   CHECK(AllocateMemory(dev, &ia, NULL, &s->ibmem) == VK_SUCCESS, "ib mem");
   uint8_t *ip;
   CHECK(MapMemory(dev, s->ibmem, 0, VK_WHOLE_SIZE, 0, (void **)&ip) == VK_SUCCESS, "map ib");
   static const uint16_t i16[6] = {0, 1, 2, 2, 1, 3};
   uint32_t i32[6];
   for (int i = 0; i < 6; i++) i32[i] = i16[i];
   memcpy(ip, i16, sizeof i16);
   memcpy(ip + 16, i32, sizeof i32);
   /* R4: two DrawIndexedIndirect commands at byte 64 (stride 20): triangle 1 {0,1,2}, triangle 2 {2,1,3} */
   static const uint32_t ind[10] = {3, 1, 0, 3, 0, 3, 1, 3, 3, 0};
   memcpy(ip + 64, ind, sizeof ind);
   /* MODE_SHAREIDX: the second index buffer, its own BO at ibmem + mr.size (same size, same type, only the VA differs) */
   CHECK(CreateBuffer(dev, &ibi, NULL, &s->ib2) == VK_SUCCESS, "index buffer 2");
   static const uint16_t i16b[6] = {3, 4, 5, 5, 4, 6};
   memcpy(ip + mr.size, i16b, sizeof i16b);
   UnmapMemory(dev, s->ibmem);
   CHECK(BindBufferMemory(dev, s->ib, s->ibmem, 0) == VK_SUCCESS, "bind ib");
   CHECK(BindBufferMemory(dev, s->ib2, s->ibmem, mr.size) == VK_SUCCESS, "bind ib2");

   if (mode == MODE_UBO || mode == MODE_DESCUPD || mode == MODE_SETS8) {
      /* 256-byte uniform buffers in one allocation; colours written by the test. MODE_SETS8: one per set (0..7) */
      const unsigned nubo = mode == MODE_SETS8 ? 8 : 3;
      VkBufferCreateInfo ui = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = g_material ? 512 : 256,
                               .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
      VkDeviceSize step = 0;
      for (unsigned i = 0; i < nubo; i++) CHECK(CreateBuffer(dev, &ui, NULL, &s->ubo[i]) == VK_SUCCESS, "ubo");
      GetBufferMemoryRequirements(dev, s->ubo[0], &mr);
      step = ((g_material ? mr.size : 256) + mr.alignment - 1) & ~(mr.alignment - 1);
      VkMemoryAllocateInfo ua = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = step * nubo,
                                 .memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
      CHECK(AllocateMemory(dev, &ua, NULL, &s->ubomem) == VK_SUCCESS, "ubo mem");
      CHECK(MapMemory(dev, s->ubomem, 0, VK_WHOLE_SIZE, 0, (void **)&s->ubop) == VK_SUCCESS, "map ubo");
      static const float colA[4] = {0.25f, 0.5f, 0.75f, 1.0f}, colB[4] = {1.0f, 0.0f, 0.5f, 1.0f}, colC[4] = {0.0f, 1.0f, 0.0f, 1.0f};
      static const float colD[4] = {0.5f, 0.0f, 1.0f, 1.0f};   /* sets 2..6: never read, must never alias to set 7 */
      for (unsigned i = 0; i < nubo; i++) {
         /* MODE_SETS8: only set 7 is green. UBO/DESCUPD: ubo[2] is the green one the descriptor update binds */
         const float *c = i == 0 ? colA : i == 1 ? colB : (mode == MODE_SETS8 ? i == 7 : i == 2) ? colC : colD;
         memcpy(s->ubop + step * i, c, 16);
         if (g_material) {
            /* Wrong descriptor, base and member offsets must not accidentally produce the expected colour. */
            static const float poison[4] = {0, 0, 1, 1};
            for (unsigned j = 0; j < 512; j += 16)
               memcpy(s->ubop + step * i + j, poison, 16);
            memcpy(s->ubop + step * i + 256 + 64, c, 16);
         }
      }
      for (unsigned i = 0; i < nubo; i++) CHECK(BindBufferMemory(dev, s->ubo[i], s->ubomem, step * i) == VK_SUCCESS, "bind ubo");
      /* set 0 = colour A, set 1 = colour B, MODE_SETS8: set i = ubo[i], the shader reads set 7 = colour C */
      if (g_material) {
         VkDescriptorBufferInfo infos[4] = {{s->ubo[0], 0, 96}, {s->ubo[1], 0, 96},
                                            {s->ubo[2], 0, 96}, {s->ubo[0], 256, 96}};
         VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dset[0], .dstBinding = 9,
            .descriptorCount = 4, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = infos};
         if (g_material_sparse) {
            /* Initialize both bindings separately. A broken spill now reads
             * defined blue poison, not an uninitialized descriptor. */
            w.descriptorCount = 3;
            UpdateDescriptorSets(dev, 1, &w, 0, NULL);
            w.dstBinding = 12;
            w.descriptorCount = 1;
            w.pBufferInfo = &infos[1];
         }
         UpdateDescriptorSets(dev, 1, &w, 0, NULL);
         VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s->ubomem, .size = VK_WHOLE_SIZE};
         CHECK(FlushMappedMemoryRanges(dev, 1, &range) == VK_SUCCESS, "flush material UBO");
      } else for (unsigned i = 0; i < (mode == MODE_SETS8 ? 8u : 2u); i++) {
         VkDescriptorBufferInfo bi2 = {s->ubo[i], 0, 16};
         VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = mode == MODE_SETS8 ? s->dset8[i] : s->dset[i], .dstBinding = 0,
                                   .descriptorCount = 1, .descriptorType = g_dyn ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi2};
         UpdateDescriptorSets(dev, 1, &w, 0, NULL);
      }
   }
   if (mode == MODE_TEX) {
      /* 8x8 RGBA8 linear texture, texel (i,j) = (i*32, j*32, 128, 255) */
      const VkFormat tfmt = g_texfmt ? g_texfmt : VK_FORMAT_R8G8B8A8_UNORM;
      const VkFormat tvfmt = g_texvfmt ? g_texvfmt : tfmt;
      VkImageCreateInfo ti = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                              .format = tfmt, .extent = {8, 8, 1}, .mipLevels = 1, .arrayLayers = 1,
                              .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
                              .flags = tvfmt != tfmt ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                              .usage = VK_IMAGE_USAGE_SAMPLED_BIT, .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED};
      CHECK(CreateImage(dev, &ti, NULL, &s->tim) == VK_SUCCESS, "texture image");
      GetImageMemoryRequirements(dev, s->tim, &mr);
      VkMemoryAllocateInfo ta = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                 .memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
      CHECK(AllocateMemory(dev, &ta, NULL, &s->timem) == VK_SUCCESS, "tex mem");
      CHECK(BindImageMemory(dev, s->tim, s->timem, 0) == VK_SUCCESS, "bind tex");
      uint8_t *tp;
      CHECK(MapMemory(dev, s->timem, 0, VK_WHOLE_SIZE, 0, (void **)&tp) == VK_SUCCESS, "map tex");
      VkSubresourceLayout tl;
      GetImageSubresourceLayout(dev, s->tim, &sr, &tl);
      for (int j = 0; j < 8; j++)
         for (int i = 0; i < 8; i++) {
            uint8_t *t = tp + tl.offset + j * tl.rowPitch + i * 4;
            t[0] = i * 32; t[1] = j * 32; t[2] = 128; t[3] = 255;
         }
      UnmapMemory(dev, s->timem);
      VkImageViewCreateInfo tv = vi;
      tv.image = s->tim;
      tv.format = tvfmt;
      CHECK(CreateImageView(dev, &tv, NULL, &s->tiv) == VK_SUCCESS, "tex view");
      VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                                .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.25f};
      CHECK(CreateSampler(dev, &si, NULL, &s->smp) == VK_SUCCESS, "sampler");
      VkDescriptorImageInfo ii2 = {s->smp, s->tiv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dset[0], .dstBinding = 0,
                                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                .pImageInfo = &ii2};
      UpdateDescriptorSets(dev, 1, &w, 0, NULL);
   }

   VkPipelineShaderStageCreateInfo st[3] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
       .module = s->vs, .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
       .module = s->fs, .pName = "main"}};
   VkVertexInputBindingDescription bd[2] = {{0, 16, VK_VERTEX_INPUT_RATE_VERTEX}, {1, 16, VK_VERTEX_INPUT_RATE_VERTEX}};
   VkVertexInputAttributeDescription ad2[2] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0}, {1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0}};
   if (g_sparse) ad2[1].location = 2;
   if (g_dynstr) bd[0].stride = bd[1].stride = 4;
   if (g_inst) bd[0].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
   VkPipelineVertexInputStateCreateInfo vis = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                               .vertexBindingDescriptionCount = g_inst ? 1 : 2, .pVertexBindingDescriptions = bd,
                                               .vertexAttributeDescriptionCount = g_inst ? 1 : 2, .pVertexAttributeDescriptions = ad2};
   unsigned nst = 2;
   if (g_gs) st[nst++] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                           .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = s->gs, .pName = "main"};
   VkPipelineInputAssemblyStateCreateInfo ias = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = g_topo};
   VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                            .viewportCount = s->mode == MODE_MVP ? 4 : 1, .scissorCount = s->mode == MODE_MVP ? 4 : 1};
   VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                .polygonMode = g_fx.dynpoly ? VK_POLYGON_MODE_FILL : (VkPolygonMode)g_fx.poly, .cullMode = VK_CULL_MODE_NONE,
                                                .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f, .rasterizerDiscardEnable = g_discard != 0};
   VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                              .rasterizationSamples = g_msaa ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT,
                                              .sampleShadingEnable = g_msaa == 2, .minSampleShading = g_msaa == 2 ? 1.0f : 0.0f};
   VkPipelineDepthStencilStateCreateInfo dss = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                                .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE,
                                                .depthCompareOp = VK_COMPARE_OP_LESS, .maxDepthBounds = 1.0f};
   if (g_st.on) {
      dss.depthTestEnable = dss.depthWriteEnable = VK_FALSE;
      dss.stencilTestEnable = VK_TRUE;
      VkStencilOpState f = {.failOp = g_st.fail, .passOp = g_st.pass, .depthFailOp = g_st.dfail, .compareOp = g_st.cmp_f,
                            .compareMask = g_st.dyn ? 0x0f : g_st.cmask, .writeMask = g_st.dyn ? 0 : g_st.wmask,
                            .reference = g_st.dyn ? 9 : g_st.ref};
      dss.front = f;
      dss.back = f;
      dss.back.compareOp = g_st.cmp_b;
      rs.frontFace = g_st.cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
   }
   VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
   if (g_no_color_blend) {
      cba.blendEnable = VK_TRUE;
      cba.srcColorBlendFactor = cba.dstColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
      cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
      cba.colorBlendOp = cba.alphaBlendOp = VK_BLEND_OP_ADD;
   }
   if (g_fx.on) {
      rs.cullMode = g_fx.dyn ? VK_CULL_MODE_NONE : g_fx.cull;
      rs.frontFace = (g_fx.cw != 0) != (g_fx.dyn != 0) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
      rs.depthClampEnable = g_fx.clamp;
      if (g_fx.dclip) { g_dce.depthClipEnable = g_fx.dclip == 2; rs.pNext = &g_dce; }
      rs.depthBiasEnable = g_fx.bias;
      if (!g_fx.dyn) { rs.depthBiasConstantFactor = g_fx.bias_c; rs.depthBiasSlopeFactor = g_fx.bias_s; rs.depthBiasClamp = g_fx.bias_clamp; }
      cba.blendEnable = g_fx.blend;
      cba.srcColorBlendFactor = cba.srcAlphaBlendFactor = g_fx.sf;
      cba.dstColorBlendFactor = cba.dstAlphaBlendFactor = g_fx.df;
      cba.colorBlendOp = cba.alphaBlendOp = g_fx.op;
      cba.colorWriteMask = g_fx.wmask;
   }
   VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = g_nocol ? 0 : 1, .pAttachments = &cba};
   if (g_no_color_blend) {
      cbs.blendConstants[0] = 0.1f; cbs.blendConstants[1] = 0.2f;
      cbs.blendConstants[2] = 0.3f; cbs.blendConstants[3] = 0.4f;
   }
   if (g_fx.on && g_fx.logic) { cbs.logicOpEnable = VK_TRUE; cbs.logicOp = (VkLogicOp)(g_fx.logic - 1); }
   VkDynamicState dyn[11] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
                            VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
   VkPipelineDynamicStateCreateInfo dys = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = (g_fx.on && g_fx.dyn) || g_dxvk ? 6 : 2, .pDynamicStates = dyn};
   if (g_dynstr) dyn[dys.dynamicStateCount++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
   if (g_fx.dynpoly) dyn[dys.dynamicStateCount++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
   if (g_st.on && g_st.dyn) {   /* the three stencil states follow the others */
      for (int k = 0; k < 3; k++) dyn[dys.dynamicStateCount + k] = dyn[6 + k];
      dys.dynamicStateCount += 3;
   }
   if (g_fx.on) cbs.blendConstants[0] = g_fx.dyn ? 0.9f : g_fx.bc[0], cbs.blendConstants[1] = g_fx.dyn ? 0.9f : g_fx.bc[1],
                cbs.blendConstants[2] = g_fx.dyn ? 0.9f : g_fx.bc[2], cbs.blendConstants[3] = g_fx.dyn ? 0.9f : g_fx.bc[3];
   if (g_discard == 2 || g_nofs) nst = 1;   /* unchanged: one stage (no FS) */
   VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = nst,
                                      .pStages = st, .pVertexInputState = &vis, .pInputAssemblyState = &ias,
                                      .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                      .pDepthStencilState = depth ? &dss : NULL, .pColorBlendState = &cbs,
                                      .pDynamicState = &dys, .layout = s->layout, .renderPass = s->rp};
   VkResult r = CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &s->pipe);
   if (g_gs_expect_fail) {   /* gs_reject: the driver must refuse this pipeline, so a VK_SUCCESS here is the failure */
      const int refused = r == VK_ERROR_FEATURE_NOT_PRESENT;
      printf("{\"test\":\"%s\",\"pipeline\":%d,\"refused\":%s,\"ok\":%s}\n", g_gs, (int)r, refused ? "true" : "false",
             refused ? "true" : "false");
      return refused;
   }
   CHECK(r == VK_SUCCESS, "graphics pipeline = %d", r);
   if (g_dxvk) {
      rs.cullMode = VK_CULL_MODE_BACK_BIT;
      cba.blendEnable = VK_TRUE;
      cba.srcColorBlendFactor = cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
      cba.dstColorBlendFactor = cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      r = CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &s->pipe2);
      CHECK(r == VK_SUCCESS, "graphics pipeline 2 = %d", r);
   }
   if (g_st2.on) {
      /* the LOAD pass reads the stencil mask pass 1 wrote: EQUAL <ref> with KEEP and write mask 0, so it only tests */
      VkPipelineDepthStencilStateCreateInfo ds2 = dss;
      VkStencilOpState f2 = {.failOp = g_st2.fail, .passOp = g_st2.pass, .depthFailOp = g_st2.dfail, .compareOp = g_st2.cmp_f,
                             .compareMask = g_st2.cmask, .writeMask = g_st2.wmask, .reference = g_st2.ref};
      ds2.front = f2;
      ds2.back = f2;
      ds2.depthTestEnable = ds2.depthWriteEnable = VK_FALSE;
      ds2.stencilTestEnable = VK_TRUE;
      gp.pDepthStencilState = &ds2;
      r = CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &s->pipe2);
      CHECK(r == VK_SUCCESS, "graphics pipeline 2 (stencil read) = %d", r);
   }

   VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   CHECK(CreateCommandPool(dev, &pci, NULL, &s->pool) == VK_SUCCESS, "pool");

   if (mode == MODE_INDGPU) {
      /* One VkDrawIndirectCommand the GPU writes: {vertexCount, instanceCount, firstVertex, firstInstance}. The host
       * zeroes it and does not touch it again, so the draw is empty unless the command stream itself reads it after the
       * compute job has run. */
      VkBufferCreateInfo abi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 64,
                                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
      CHECK(CreateBuffer(dev, &abi, NULL, &s->args) == VK_SUCCESS, "args buffer");
      GetBufferMemoryRequirements(dev, s->args, &mr);
      VkMemoryAllocateInfo aai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                  .memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
      CHECK(AllocateMemory(dev, &aai, NULL, &s->argsmem) == VK_SUCCESS, "args mem");
      CHECK(MapMemory(dev, s->argsmem, 0, VK_WHOLE_SIZE, 0, (void **)&s->argsp) == VK_SUCCESS, "map args");
      memset(s->argsp, 0, 64);
      {   /* only HOST_VISIBLE was required: without a flush a non-coherent allocation may not have the zeros the GPU is
           * meant to start from (the record-time zero check and the compute's read both depend on them) */
         VkMappedMemoryRange mr0 = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s->argsmem, .offset = 0,
                                    .size = VK_WHOLE_SIZE};
         FlushMappedMemoryRanges(dev, 1, &mr0);
      }
      CHECK(BindBufferMemory(dev, s->args, s->argsmem, 0) == VK_SUCCESS, "bind args");

      s->csm = load_spv("indargs.comp.spv");
      CHECK(s->csm, "load indargs.comp.spv");
      VkDescriptorSetLayoutBinding csb = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                          .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
      VkDescriptorSetLayoutCreateInfo cdli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                              .bindingCount = 1, .pBindings = &csb};
      CHECK(CreateDescriptorSetLayout(dev, &cdli, NULL, &s->cdsl) == VK_SUCCESS, "compute dsl");
      VkPipelineLayoutCreateInfo cpli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                         .setLayoutCount = 1, .pSetLayouts = &s->cdsl};
      CHECK(CreatePipelineLayout(dev, &cpli, NULL, &s->clayout) == VK_SUCCESS, "compute layout");
      VkComputePipelineCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = s->clayout,
                                          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = s->csm, .pName = "main"}};
      CHECK(CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &s->cpipe) == VK_SUCCESS, "compute pipeline");
      VkDescriptorPoolSize cps = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1};
      VkDescriptorPoolCreateInfo cpci2 = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                          .poolSizeCount = 1, .pPoolSizes = &cps};
      CHECK(CreateDescriptorPool(dev, &cpci2, NULL, &s->cpool) == VK_SUCCESS, "compute pool");
      VkDescriptorSetAllocateInfo cdai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->cpool,
                                          .descriptorSetCount = 1, .pSetLayouts = &s->cdsl};
      CHECK(AllocateDescriptorSets(dev, &cdai, &s->cset) == VK_SUCCESS, "compute set");
      VkDescriptorBufferInfo cbi = {.buffer = s->args, .offset = 0, .range = 64};
      VkWriteDescriptorSet cw = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->cset, .dstBinding = 0,
                                 .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &cbi};
      UpdateDescriptorSets(dev, 1, &cw, 0, NULL);
   }
   return 1;
}

static void
scene_destroy(struct scene *s)
{
   DeviceWaitIdle(dev);
   if (s->pool) DestroyCommandPool(dev, s->pool, NULL);
   if (s->cpipe) DestroyPipeline(dev, s->cpipe, NULL);
   if (s->clayout) DestroyPipelineLayout(dev, s->clayout, NULL);
   if (s->cpool) DestroyDescriptorPool(dev, s->cpool, NULL);
   if (s->cdsl) DestroyDescriptorSetLayout(dev, s->cdsl, NULL);
   if (s->csm) DestroyShaderModule(dev, s->csm, NULL);
   if (s->args) DestroyBuffer(dev, s->args, NULL);
   if (s->argsmem) FreeMemory(dev, s->argsmem, NULL);
   if (s->pipe) DestroyPipeline(dev, s->pipe, NULL);
   if (s->pipe2) DestroyPipeline(dev, s->pipe2, NULL);
   if (s->fb) DestroyFramebuffer(dev, s->fb, NULL);
   if (s->rp) DestroyRenderPass(dev, s->rp, NULL);
   if (s->rp2) DestroyRenderPass(dev, s->rp2, NULL);
   for (int i = 0; i < 2; i++) if (s->vb[i]) DestroyBuffer(dev, s->vb[i], NULL);
   if (s->smp) DestroySampler(dev, s->smp, NULL);
   if (s->tiv) DestroyImageView(dev, s->tiv, NULL);
   if (s->tim) DestroyImage(dev, s->tim, NULL);
   if (s->timem) FreeMemory(dev, s->timem, NULL);
   for (int i = 0; i < 3; i++) if (s->ubo[i]) DestroyBuffer(dev, s->ubo[i], NULL);
   if (s->ubomem) FreeMemory(dev, s->ubomem, NULL);
   if (s->dpool) DestroyDescriptorPool(dev, s->dpool, NULL);
   if (s->dsl) DestroyDescriptorSetLayout(dev, s->dsl, NULL);
   if (s->ib) DestroyBuffer(dev, s->ib, NULL);
   if (s->ib2) DestroyBuffer(dev, s->ib2, NULL);
   if (s->ibmem) FreeMemory(dev, s->ibmem, NULL);
   if (s->vbmem) FreeMemory(dev, s->vbmem, NULL);
   if (s->msv) DestroyImageView(dev, s->msv, NULL);
   if (s->msi) DestroyImage(dev, s->msi, NULL);
   if (s->msmem) FreeMemory(dev, s->msmem, NULL);
   if (s->colv) DestroyImageView(dev, s->colv, NULL);
   if (s->depv) DestroyImageView(dev, s->depv, NULL);
   if (s->col) DestroyImage(dev, s->col, NULL);
   if (s->dep) DestroyImage(dev, s->dep, NULL);
   if (s->colmem) FreeMemory(dev, s->colmem, NULL);
   if (s->depmem) FreeMemory(dev, s->depmem, NULL);
   if (s->layout) DestroyPipelineLayout(dev, s->layout, NULL);
   if (s->vs) DestroyShaderModule(dev, s->vs, NULL);
   if (s->fs) DestroyShaderModule(dev, s->fs, NULL);
   if (s->gs) DestroyShaderModule(dev, s->gs, NULL);
}

/* draw n triangles (rot[i] = cos, sin, ox, oy), submit, wait */
static int
scene_draw(struct scene *s, int n, const float (*rot)[4], VkFence fence)
{
   VkCommandBuffer cb = s->cb;
   double t_rec0 = now_us();
   if (!cb || !g_reset) {
      VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
      CHECK(AllocateCommandBuffers(dev, &ai, &cb) == VK_SUCCESS, "alloc cb");
      s->cb = cb;
   } else {
      CHECK(ResetCommandPool(dev, s->pool, 0) == VK_SUCCESS, "reset pool");
   }
   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                  .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   CHECK(BeginCommandBuffer(cb, &bi) == VK_SUCCESS, "begin");
   const int lop = g_fx.on && g_fx.logic;   /* logic-op cases need a nonzero destination: (51,102,153,204) */
   VkClearValue cv[3] = {{.color = {{lop ? 0.2f : 0, lop ? 0.4f : 0, lop ? 0.6f : 0, lop ? 0.8f : 0}}},
                         {.depthStencil = {1.0f, g_st.clear}},
                         {.depthStencil = {1.0f, g_st.clear}}};   /* [2]: the 4x depth/stencil attachment (g_msds) */
   if (g_clear_f)
      memcpy(cv[0].color.float32, g_clear_f, 16);
   if (g_nocol)
      cv[0] = cv[1];
   if (g_clear_u)
      cv[0].color.uint32[0] = 200, cv[0].color.uint32[1] = 100, cv[0].color.uint32[2] = 50, cv[0].color.uint32[3] = 7;
   VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s->second ? s->rp2 : s->rp,
                               .framebuffer = s->fb, .renderArea = {{0, 0}, {W, H}},
                               .clearValueCount = g_nocol ? 1 : g_msds ? 3 : s->depth ? 2 : 1,
                               .pClearValues = cv};
   if (s->mode == MODE_INDGPU) {
      /* The producer runs BEFORE the render pass: a compute job writes the VkDrawIndirectCommand into s->args, and the
       * draw inside the pass must read it. The barrier is the app's own (Vulkan requires the app to synchronise the
       * write against DRAW_INDIRECT; the driver must then not re-read the CPU mapping), and it is also what the
       * driver's own ordering must survive: no drain, no host wait. */
      CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->cpipe);
      CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->clayout, 0, 1, &s->cset, 0, NULL);
      CmdDispatch(cb, 1, 1, 1);
      VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                             .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                             .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                             .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
                             .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_HOST_READ_BIT};
      VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
      CmdPipelineBarrier2(cb, &di);
   }
   CmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
   CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->second && g_st2.on && s->pipe2 ? s->pipe2 : s->pipe);
   VkViewport vp = {0, 0, W, H, 0.0f, 1.0f};
   VkRect2D sc = {{0, 0}, {W, H}};
   if (s->mode == MODE_SCISSOR) sc.extent.width = W / 2;   /* left half only */
   if (s->mode == MODE_VPORT || s->mode == MODE_MVP) vp = (VkViewport){0, 0, W / 2, H, 0.0f, 1.0f};   /* NDC quad maps into the left half */
   if (s->mode == MODE_CLEARATT) {
      VkClearAttachment ca = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0,
                              .clearValue = {.color = {{0, 0, 1, 1}}}};
      VkClearRect cr = {.rect = {{0, 0}, {W, H}}, .baseArrayLayer = 0, .layerCount = 1};
      CmdClearAttachments(cb, 1, &ca, 1, &cr);
   }
   if (s->mode == MODE_MVP) {
      /* multiViewport: 4 viewports/scissors; only index 0 is reachable without a geometry shader, so 1..3 are junk that must be ignored.
       * Set in two calls (first 2..3, then 0..1) to cover firstViewport != 0. */
      VkViewport vj[2] = {{0, 0, 3, 3, 0.0f, 1.0f}, {W / 2, 0, W / 2, H, 0.0f, 1.0f}};
      VkRect2D sj[2] = {{{0, 0}, {1, 1}}, {{0, 0}, {W, H}}};
      VkViewport v01[2] = {vp, {0, 0, 5, 5, 0.0f, 1.0f}};
      VkRect2D s01[2] = {sc, {{0, 0}, {2, 2}}};
      CmdSetViewport(cb, 2, 2, vj);
      CmdSetScissor(cb, 2, 2, sj);
      CmdSetViewport(cb, 0, 2, v01);
      CmdSetScissor(cb, 0, 2, s01);
   } else {
      CmdSetViewport(cb, 0, 1, &vp);
      CmdSetScissor(cb, 0, 1, &sc);
   }
   if (g_fx.on && g_fx.dyn) {
      CmdSetCullMode(cb, g_fx.cull);
      CmdSetFrontFace(cb, g_fx.cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
      CmdSetDepthBias(cb, g_fx.bias_c, g_fx.bias_clamp, g_fx.bias_s);
      CmdSetBlendConstants(cb, g_fx.bc);
   }
   if (g_fx.dynpoly) CmdSetPolygonModeEXT_(cb, (VkPolygonMode)g_fx.poly);
   VkBuffer vbs[2] = {s->vb[0], s->vb[1]};
   VkDeviceSize offs[2] = {0, 0};
   if (g_st.on && g_st.dyn) {
      CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, g_st.cmask);
      CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, g_st.wmask);
      CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, g_st.ref);
   }
   if (g_inst) {
      /* instance k of binding 0 = quad corner k (vertex 3 + k of the position buffer): firstInstance k draws the triangle at corner k */
      VkDeviceSize base = 3 * 16;
      CmdBindVertexBuffers(cb, 0, 1, vbs, &base);
      CmdDraw(cb, 3, 1, 0, 0);                              /* corner 0 */
      if (g_inst == 1) {
         CmdDraw(cb, 3, 1, 0, 1);                           /* differs only in firstInstance: corner 1 */
         VkDeviceSize b2 = base + 2 * 16;
         CmdBindVertexBuffers(cb, 0, 1, vbs, &b2);
         CmdDraw(cb, 3, 1, 0, 1);                           /* differs only in the vertex buffer offset: corner 3 */
         CmdDraw(cb, 3, 1, 0, 0);                           /* differs only in firstInstance: corner 2 */
      } else {
         CmdDraw(cb, 3, 1, 0, 0);
         CmdDraw(cb, 3, 1, 0, 0);
         CmdDraw(cb, 3, 1, 0, 0);
      }
      n = 0;
   } else if (g_dynstr) {
      /* two draws that differ only in the dynamic stride: stride 0 (every vertex = vertex 0: degenerate, no pixels), then 16 (the triangle) */
      VkDeviceSize sz[2] = {VK_WHOLE_SIZE, VK_WHOLE_SIZE}, z[2] = {0, 0}, st16[2] = {16, 16};
      CmdBindVertexBuffers2_(cb, 0, 2, vbs, offs, sz, z);
      CmdPushConstants(cb, s->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, rot[0]);
      CmdDraw(cb, 3, 1, 0, 0);
      CmdBindVertexBuffers2_(cb, 0, 2, vbs, offs, sz, st16);
      if (g_dynstr == 2) {
         /* a plain vkCmdBindVertexBuffers after the 2-form (new offsets/sizes only) must keep the stride 16 set above: if it reset the
          * stride to 0 the draw below would be degenerate and the triangle missing */
         CmdBindVertexBuffers(cb, 0, 2, vbs, offs);
      }
      CmdPushConstants(cb, s->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, rot[0]);
      CmdDraw(cb, 3, 1, 0, 0);
      n = 0;
   } else
   CmdBindVertexBuffers(cb, 0, 2, vbs, offs);
   /* the core 1.3 two-form (what zink always calls) must land on the same binding; strides NULL = the pipeline's. A draw that follows is the test. */
   { VkDeviceSize sizes[2] = {VK_WHOLE_SIZE, VK_WHOLE_SIZE}; CmdBindVertexBuffers2(cb, 0, 2, vbs, offs, sizes, NULL); }
   if (s->mode == MODE_IDX16) CmdBindIndexBuffer(cb, s->ib, 0, VK_INDEX_TYPE_UINT16);
   if (s->mode >= MODE_PUSHFS || s->mode == MODE_IDX32 || s->mode == MODE_MDI || s->mode == MODE_SCISSOR || s->mode == MODE_VPORT || s->mode == MODE_MVP) CmdBindIndexBuffer(cb, s->ib, 16, VK_INDEX_TYPE_UINT32);
   if ((s->mode == MODE_TEX || s->mode == MODE_UBO) && !g_dyn)
      CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->layout, g_material ? 1 : 0, 1, &s->dset[0], 0, NULL);
   if (s->mode == MODE_SETS8)
      CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->layout, 0, 8, s->dset8, 0, NULL);
   if (s->mode == MODE_SHAREIDX) {
      /* four indexed draws with identical per-draw parameters (count, offsets, instance, index type/size): only the index buffer
       * moves, A B A B, and the pipeline is rebound (identically) before the third. vkCmdBindIndexBuffer sets no dirty bit, so this
       * is the case that hangs on whether the index-buffer VA is part of the frame-build fast path's key (mali_cs_emit.c
       * same_draw_words) — it must keep emitting the index-buffer register. Decoded by tests/check_share_idx.py. */
      for (int i = 0; i < n; i++) {
         if (i == 2) CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipe);
         CmdBindIndexBuffer(cb, (i & 1) ? s->ib2 : s->ib, 0, VK_INDEX_TYPE_UINT16);
         CmdPushConstants(cb, s->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, rot[0]);
         CmdDrawIndexed(cb, 6, 1, 0, 3, 0);
      }
      n = 0;
   }
   for (int i = 0; i < n; i++) {
      if (g_dirty == 1) {
         VkViewport vi = {(i & 1) ? W / 2 : 0, 0, W / 2, H, 0.0f, 1.0f};
         CmdSetViewport(cb, 0, 1, &vi);
      } else if (g_dirty == 2)
         CmdSetCullMode(cb, (i & 1) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE);
      else if (g_dirty == 3)
         CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipe);
      else if (g_dirty == 4) {
         VkRect2D si = {{(i & 1) ? W / 2 : 0, 0}, {W / 2, H}};
         CmdSetScissor(cb, 0, 1, &si);
      }
      if (g_share == 2) {
         VkRect2D sci = {{(i & 1) ? W / 2 : 0, 0}, {W / 2, H}};
         CmdSetScissor(cb, 0, 1, &sci);
      }
      if (s->mode == MODE_PUSHFS) {
         float pc[8] = {rot[i][0], rot[i][1], rot[i][2], rot[i][3], g_pcfs[0], g_pcfs[1], g_pcfs[2], g_pcfs[3]};
         CmdPushConstants(cb, s->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
      } else {
         CmdPushConstants(cb, s->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, rot[i]);
      }
      if (g_dyn) {
         uint32_t off = (g_share == 3 ? g_share_off[i] : (uint32_t)(i % 3)) * 256;   /* three colour blocks, 256 B apart */
         CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->layout, 0, 1, &s->dset[0], 1, &off);
      }
      if (s->mode == MODE_DESCUPD)
         CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->layout, 0, 1, &s->dset[i & 1], 0, NULL);
      if (s->mode == MODE_MDI)
         CmdDrawIndexedIndirect(cb, s->ib, 64, 2, 20);   /* multiDrawIndirect: drawCount 2 */
      else if (s->mode == MODE_INDGPU)
         CmdDrawIndirect(cb, s->args, 0, 1, 16);   /* the command the compute job above wrote */
      else if (s->mode >= MODE_PUSHFS)
         CmdDrawIndexed(cb, 6, 1, 0, 7, g_share == 3 ? g_share_fi[i] : 0);
      else if (s->mode == MODE_IDX16 || s->mode == MODE_IDX32 || s->mode == MODE_SCISSOR || s->mode == MODE_VPORT || s->mode == MODE_MVP)
         CmdDrawIndexed(cb, 6, 1, 0, 3, 0);
      else {
         CmdDraw(cb, 3, 1, 0, 0);
         /* polygonMode POINT: a 2-vertex triangle-list draw assembles no triangle and is rewritten to a different primitive than the draw above;
          * with MALI_DIRTY_CHECK (check.sh) a reuse of the previous descriptors across that change aborts in build_draw_descs */
         if (g_fx.poly == 2) CmdDraw(cb, 2, 1, 0, 0);
      }
   }
   if (s->mode == MODE_CLEARQUAD) {   /* CmdClearAttachments AFTER a draw, sub-rectangle: a constant-colour quad (the triangle must survive outside the rect) */
      VkClearAttachment ca = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0, .clearValue = {.color = {{0, 0, 1, 1}}}};
      VkClearRect cr = {.rect = {{100, 100}, {60, 60}}, .baseArrayLayer = 0, .layerCount = 1};
      VkClearAttachment cas[2] = {ca, {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .clearValue = {.depthStencil = {1.0f, 0}}}};
      CmdClearAttachments(cb, g_clearzs && s->depth ? 2 : 1, cas, 1, &cr);
   }
   CmdEndRenderPass(cb);
   /* the mapped colour image is read on the host after the fence wait: colour-attachment writes are not visible to the
    * host by themselves and a fence wait is not a memory dependency (g_hostread: the view-format test reads pixels) */
   if (g_hostread) {
      VkMemoryBarrier2 hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
      VkDependencyInfo hd = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &hb};
      CmdPipelineBarrier2(cb, &hd);
   }
   CHECK(EndCommandBuffer(cb) == VK_SUCCESS, "end");
   g_t_rec += now_us() - t_rec0;
   VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   double t_sub0 = now_us();
   VkResult r = QueueSubmit(queue, 1, &si, fence);
   g_t_sub += now_us() - t_sub0;
   CHECK(r == VK_SUCCESS, "submit = %d", r);
   r = WaitForFences(dev, 1, &fence, VK_TRUE, 20000000000ull);
   CHECK(r == VK_SUCCESS, "wait = %d", r);
   ResetFences(dev, 1, &fence);
   if (!g_reset)
      FreeCommandBuffers(dev, s->pool, 1, &cb), s->cb = NULL;
   return 1;
}

static uint32_t
count_cov(struct scene *s)
{
   uint32_t n = 0;
   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++)
         n += g_colbpp == 8 ? (s->px[y * s->pitch + x * 8 + 6] | s->px[y * s->pitch + x * 8 + 7]) != 0 : s->px[y * s->pitch + x * 4 + 3] != 0;
   return n;
}

static int
report(const char *name, struct scene *s, double expect, double tolpct, int exact_colour)
{
   if (g_fake) {
      printf("{\"test\":\"%s\",\"skipped\":\"fake backend\",\"ok\":true}\n", name);
      return 1;
   }
   uint32_t cov = count_cov(s);
   double err = fabs((double)cov - expect) / expect * 100.0;
   CHECK(err <= tolpct, "%s coverage %u expected %.0f (%.2f%%)", name, cov, expect, err);
   if (exact_colour) {
      /* centroid of (64,64) red, (192,64) green, (128,192) blue = (128,106): ~equal thirds */
      const uint8_t *p = s->px + 106 * s->pitch + 128 * 4;
      CHECK(abs(p[0] - 85) < 12 && abs(p[1] - 85) < 12 && abs(p[2] - 85) < 12 && p[3] == 255,
            "centroid colour %u,%u,%u,%u", p[0], p[1], p[2], p[3]);
      const uint8_t *q = s->px + 70 * s->pitch + 74 * 4; /* near the red vertex */
      CHECK(q[0] > 200 && q[1] < 60 && q[2] < 60, "red corner %u,%u,%u", q[0], q[1], q[2]);
      const uint8_t *g = s->px + 70 * s->pitch + 182 * 4;
      CHECK(g[1] > 200 && g[0] < 60 && g[2] < 60, "green corner %u,%u,%u", g[0], g[1], g[2]);
      const uint8_t *b = s->px + 182 * s->pitch + 128 * 4;
      CHECK(b[2] > 200 && b[0] < 60 && b[1] < 60, "blue corner %u,%u,%u", b[0], b[1], b[2]);
   }
   printf("{\"test\":\"%s\",\"coverage\":%u,\"expect\":%.0f,\"err_pct\":%.3f,\"ok\":true}\n", name, cov, expect, err);
   return 1;
}

/* ------------------------------------------------------------- blitreplay */
/* notes/blitreplay.md: the black glBlitFramebuffer frame of notes/apilog.md (its "two call sequences", seq 11-19) issued
 * as literally as that log allows by our own Vulkan test, so the black has a reproduction without zink. One pass, one
 * submission, dynamic rendering with flags 0, one colour attachment (view fmt 44 on image fmt 44, usage 0x97,
 * MUTABLE_FORMAT), loadOp DONT_CARE / storeOp STORE, dynamic state through the *WithCount setters, one draw:
 * TRIANGLE_FAN, 4 vertices, one vertex buffer stride 32 with 2 attributes (position vec4, texcoord vec4 in pixels), FS =
 * the dumped zink fragment shader read back with OpImageFetch (set 2, binding 128), source = an 800x600 colour image
 * rendered by an earlier pass in an earlier submission. The vertex data is the frame's, copied from notes/jobdump.md:
 * v0 pos(-1,-1,0,1) tex(0,600,0,0); v1 pos(1,-1,0,1) tex(800,600,0,0); v2/v3 = the top edge with tex y 0.
 * BLITREPLAY=x[,y] selects the rows (default "0,6"): 0 = the replay, 1 = our FS with zink's VS, 2 = zink's FS with our
 * VS, 3 = binding 128 -> 0, 4 = set 2 -> set 0, 5 = fan -> list, 6 = the twin (both shaders ours). Every row is read
 * back (RGB mean, centre texel, covered pixels), so "black" and "paints" are numbers and not a verdict. */
static const char *g_brname[7] = {"replay", "our_fs", "our_vs", "bind0", "set0", "list", "twin"};
#define BR_W 800
#define BR_H 600

struct br_res {
   VkImage src, dst;
   VkDeviceMemory srcm, dstm;
   VkImageView srcv, dstv;
   VkSampler smp;
   VkDescriptorSetLayout dsl[3];
   VkPipelineLayout pl;
   VkDescriptorPool dp;
   VkDescriptorSet dset;
   VkBuffer vb;
   VkDeviceMemory vbm;
   VkCommandPool pool;
   uint8_t *dpx;
   uint32_t dpitch;
};

/* one 800x600 colour image of the frame's shape, LINEAR + host visible so the test can read it back */
static int
br_img(VkImage *img, VkDeviceMemory *mem, VkImageView *view, VkFormat fmt, uint8_t **px, uint32_t *pitch)
{
   VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = fmt, .extent = {BR_W, BR_H, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
      .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,   /* 0x97, the frame's */
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT};
   CHECK(CreateImage(dev, &ii, NULL, img) == VK_SUCCESS, "br image");
   VkMemoryRequirements mr;
   GetImageMemoryRequirements(dev, *img, &mr);
   int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
   CHECK(mt >= 0, "br image memory type");
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
   CHECK(AllocateMemory(dev, &ai, NULL, mem) == VK_SUCCESS, "br image memory");
   CHECK(BindImageMemory(dev, *img, *mem, 0) == VK_SUCCESS, "br bind image");
   uint8_t *map;
   CHECK(MapMemory(dev, *mem, 0, VK_WHOLE_SIZE, 0, (void **)&map) == VK_SUCCESS, "br map image");
   VkImageSubresource sr = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
   VkSubresourceLayout sl;
   GetImageSubresourceLayout(dev, *img, &sr, &sl);
   *pitch = (uint32_t)sl.rowPitch;
   *px = map + sl.offset;
   VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img,
      .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   CHECK(CreateImageView(dev, &vi, NULL, view) == VK_SUCCESS, "br image view");
   return 1;
}

static int
br_setup(struct br_res *r)
{
   memset(r, 0, sizeof *r);
   /* the sampled source is fmt 37 (R8G8B8A8_UNORM) and the frame's colour target fmt 44 (A8B8G8R8_UNORM_PACK32), as in
    * notes/blit-instr.md's view line and notes/apilog.md's attachment line */
   if (!br_img(&r->src, &r->srcm, &r->srcv, VK_FORMAT_R8G8B8A8_UNORM, &r->dpx, &r->dpitch)) return 0;
   r->dpx = NULL;
   if (!br_img(&r->dst, &r->dstm, &r->dstv, VK_FORMAT_B8G8R8A8_UNORM, &r->dpx, &r->dpitch)) return 0;
   VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
      .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.0f};   /* notes/blit-instr.md SAMPLER line */
   CHECK(CreateSampler(dev, &si, NULL, &r->smp) == VK_SUCCESS, "br sampler");
   /* no descriptor pool here: test_blitreplay's row loop creates and frees one per row, so a failed recreation cannot
    * leave a NULL pool behind for the next AllocateDescriptorSets */
   /* the frame's vertex data, 4 x 32 bytes, and the 6-vertex list form of the same quad after it */
   VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 512, .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT};
   CHECK(CreateBuffer(dev, &bi, NULL, &r->vb) == VK_SUCCESS, "br vertex buffer");
   VkMemoryRequirements mr;
   GetBufferMemoryRequirements(dev, r->vb, &mr);
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
      .memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
   CHECK(AllocateMemory(dev, &ai, NULL, &r->vbm) == VK_SUCCESS, "br vb memory");
   CHECK(BindBufferMemory(dev, r->vb, r->vbm, 0) == VK_SUCCESS, "br bind vb");
   float *vp;
   CHECK(MapMemory(dev, r->vbm, 0, VK_WHOLE_SIZE, 0, (void **)&vp) == VK_SUCCESS, "br map vb");
   static const float quad[4][8] = {
      {-1, -1, 0, 1,    0, 600, 0, 0}, {1, -1, 0, 1,  800, 600, 0, 0},
      {-1,  1, 0, 1,    0,   0, 0, 0}, {1,  1, 0, 1,  800,   0, 0, 0}};
   /* the 6-vertex list form of the fan's own triangles, in list order: (1,2,0) = the fan's (0,1,2) and (2,3,0) = its
    * (0,2,3), so rows 5 and the fan rows have the same footprint and a coverage difference can only be the topology.
    * Offsets are bytes: vp is a float*, one vertex is 8 floats = 32 B, and the list starts after the 4 quad vertices */
   static const int list[6] = {1, 2, 0, 2, 3, 0};
   memcpy(vp, quad, sizeof quad);
   for (int i = 0; i < 6; i++) memcpy((char *)vp + 32 * (4 + i), quad[list[i]], 32);
   UnmapMemory(dev, r->vbm);
   VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   CHECK(CreateCommandPool(dev, &pci, NULL, &r->pool) == VK_SUCCESS, "br pool");
   return 1;
}

static void
br_destroy(struct br_res *r)
{
   DeviceWaitIdle(dev);
   if (r->pool) DestroyCommandPool(dev, r->pool, NULL);
   if (r->pl) DestroyPipelineLayout(dev, r->pl, NULL);
   for (int i = 0; i < 3; i++) if (r->dsl[i]) DestroyDescriptorSetLayout(dev, r->dsl[i], NULL);
   if (r->dp) DestroyDescriptorPool(dev, r->dp, NULL);
   if (r->smp) DestroySampler(dev, r->smp, NULL);
   if (r->vb) DestroyBuffer(dev, r->vb, NULL);
   if (r->vbm) FreeMemory(dev, r->vbm, NULL);
   for (int i = 0; i < 2; i++) {
      VkImageView v = i ? r->dstv : r->srcv;
      VkImage im = i ? r->dst : r->src;
      VkDeviceMemory m = i ? r->dstm : r->srcm;
      if (v) DestroyImageView(dev, v, NULL);
      if (im) DestroyImage(dev, im, NULL);
      if (m) FreeMemory(dev, m, NULL);
   }
}

/* Degradation rows: three legal-Vulkan recordings that a compositor (zink / ANGLE / CEF) makes and that used to
 * poison the whole command buffer with VK_ERROR_FEATURE_NOT_PRESENT at vkEndCommandBuffer. Each sub-case records a
 * clear-only frame (no pipeline needed) and reports the vkEndCommandBuffer result, which is the failing-first signal:
 *  a nullslot  - colourAttachmentCount 2 with the second view null (zink always emits N slots)
 *  b msaa      - 4x MSAA colour pass with a vkCmdClearAttachments colour clear inside it (+ resolve target)
 *  c rt1       - vkCmdClearAttachments naming colorAttachment 1 while only RT0 is bound (degrades, must not fail)
 * Pixel contents need a device; the recording result is what the host fake can decide. */
static int
test_degrade(const char *name)
{
   static const struct { VkFormat f; VkSampleCountFlagBits s; int nullslot, msaa, rt1; const char *what; } cfg[] = {
      {VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, 1, 0, 0, "nullslot"},
      {VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_4_BIT, 0, 1, 0, "msaa-clear"},
      {VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, 0, 0, 1, "clear-rt1"},
   };
   const unsigned w = 32, h = 32;
   int bad = 0;
   for (unsigned k = 0; k < sizeof cfg / sizeof cfg[0]; k++) {
      VkImage im = VK_NULL_HANDLE, res = VK_NULL_HANDLE;
      VkDeviceMemory mem = VK_NULL_HANDLE, rmem = VK_NULL_HANDLE;
      VkImageView iv = VK_NULL_HANDLE, rv = VK_NULL_HANDLE;
      VkCommandPool pool = VK_NULL_HANDLE;
      VkCommandBuffer cb = VK_NULL_HANDLE;
      if (cfg[k].msaa && !(g_fbcounts & VK_SAMPLE_COUNT_4_BIT)) {   /* MALI_EXPERIMENTAL_MSAA=0: not advertised */
         printf("{\"test\":\"%s\",\"case\":\"%s\",\"skipped\":\"4x not supported\",\"ok\":true}\n", name, cfg[k].what);
         continue;
      }
      VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                              .format = cfg[k].f, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                              /* LINEAR tiling is illegal with samples > 1 (VUID-VkImageCreateInfo-tiling), and the readback
                               * path below copies through a TRANSFER_SRC image, so the multisampled one is OPTIMAL */
                              .samples = cfg[k].s, .tiling = cfg[k].msaa ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR,
                              .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
      VkMemoryRequirements mr;
      VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      if (CreateImage(dev, &ii, NULL, &im) != VK_SUCCESS) { g_fail = 1; break; }
      GetImageMemoryRequirements(dev, im, &mr);
      ai.allocationSize = mr.size; ai.memoryTypeIndex = (uint32_t)memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
      if (AllocateMemory(dev, &ai, NULL, &mem) != VK_SUCCESS || BindImageMemory(dev, im, mem, 0) != VK_SUCCESS) { g_fail = 1; break; }
      VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                  .format = cfg[k].f, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      if (CreateImageView(dev, &vi, NULL, &iv) != VK_SUCCESS) { g_fail = 1; break; }
      if (cfg[k].msaa) {   /* the resolve target a 4x pass must have */
         VkImageCreateInfo ri2 = ii;
         ri2.samples = VK_SAMPLE_COUNT_1_BIT;
         ri2.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
         if (CreateImage(dev, &ri2, NULL, &res) != VK_SUCCESS) { g_fail = 1; break; }
         GetImageMemoryRequirements(dev, res, &mr);
         ai.allocationSize = mr.size; ai.memoryTypeIndex = (uint32_t)memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
         if (AllocateMemory(dev, &ai, NULL, &rmem) != VK_SUCCESS || BindImageMemory(dev, res, rmem, 0) != VK_SUCCESS) { g_fail = 1; break; }
         VkImageViewCreateInfo rvi = vi;
         rvi.image = res;
         if (CreateImageView(dev, &rvi, NULL, &rv) != VK_SUCCESS) { g_fail = 1; break; }
      }
      VkRenderingAttachmentInfo att[2];
      memset(att, 0, sizeof att);
      att[0] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = iv,
                                          .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                          .resolveMode = cfg[k].msaa ? VK_RESOLVE_MODE_AVERAGE_BIT : VK_RESOLVE_MODE_NONE,
                                          .resolveImageView = rv, .resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                          .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      att[1] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = VK_NULL_HANDLE,
                                          .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                          .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE};
      VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                            /* the rt1 row clears index 1, so index 1 must exist (it is the null slot: legal, no effect) */
                            .colorAttachmentCount = (cfg[k].nullslot || cfg[k].rt1) ? 2u : 1u, .pColorAttachments = att};
      VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                         .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
      VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      VkFence fence = VK_NULL_HANDLE;
      if (CreateCommandPool(dev, &pci, NULL, &pool) != VK_SUCCESS) { g_fail = 1; break; }
      cai.commandPool = pool;
      if (AllocateCommandBuffers(dev, &cai, &cb) != VK_SUCCESS || BeginCommandBuffer(cb, &bi) != VK_SUCCESS) { g_fail = 1; break; }
      CmdBeginRendering(cb, &ri);
      if (cfg[k].msaa || cfg[k].rt1) {
         VkClearAttachment ca = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = cfg[k].rt1 ? 1u : 0u};
         ca.clearValue.color.float32[0] = 0.25f; ca.clearValue.color.float32[1] = 0.5f;
         ca.clearValue.color.float32[2] = 0.75f; ca.clearValue.color.float32[3] = 1.0f;
         VkClearRect cr = {.rect = {{0, 0}, {w / 2, h / 2}}, .baseArrayLayer = 0, .layerCount = 1};   /* a sub-rectangle too: the quad path */
         CmdClearAttachments(cb, 1, &ca, 1, &cr);
      }
      CmdEndRendering(cb);
      VkResult er = EndCommandBuffer(cb);
      printf("{\"test\":\"%s\",\"case\":\"%s\",\"vkenv_result\":%d,\"ok\":%s}\n", name, cfg[k].what, (int)er,
             er == VK_SUCCESS ? "true" : "false");
      if (er != VK_SUCCESS) {
         printf("FAIL  %s: vkEndCommandBuffer returned %d (a legal frame must not be refused)\n", cfg[k].what, (int)er);
         bad = 1;
      }
      (void)CreateFence(dev, &fi, NULL, &fence);
      if (fence) DestroyFence(dev, fence, NULL);
      if (pool) DestroyCommandPool(dev, pool, NULL);
      if (rv) DestroyImageView(dev, rv, NULL);
      if (iv) DestroyImageView(dev, iv, NULL);
      if (res) DestroyImage(dev, res, NULL);
      if (im) DestroyImage(dev, im, NULL);
      if (rmem) FreeMemory(dev, rmem, NULL);
      if (mem) FreeMemory(dev, mem, NULL);
   }
   g_fail |= bad;
   return !bad;
}

/* one pass into an image: CLEAR blue (the earlier submission's source) or the frame's own DONT_CARE pass */
static int
br_pass(struct br_res *r, VkCommandBuffer cb, int src, VkPipeline pipe, int variant)
{
   const VkFormat fmt = src ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
   VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = src ? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
      .srcAccessMask = src ? VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT : 0,
      .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,   /* both passes start from UNDEFINED (br_img's initialLayout): the
                                                 * source pass clears the whole image, so its contents are not needed */
      .newLayout = VK_IMAGE_LAYOUT_GENERAL,   /* the frame's own transition: UNDEFINED -> GENERAL, seq 11 */
      .image = src ? r->src : r->dst, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
      .pImageMemoryBarriers = &ib};
   CmdPipelineBarrier2(cb, &dep);
   VkRenderingAttachmentInfo att = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = src ? r->srcv : r->dstv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .resolveMode = VK_RESOLVE_MODE_NONE,
      .loadOp = src ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   att.clearValue.color.float32[0] = 0.0f;
   att.clearValue.color.float32[1] = 0.0f;
   att.clearValue.color.float32[2] = 1.0f;
   att.clearValue.color.float32[3] = 1.0f;
   VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = 0,   /* the frame's ri.flags = 0 */
      .renderArea = {{0, 0}, {BR_W, BR_H}}, .layerCount = 1, .viewMask = 0,
      .colorAttachmentCount = 1, .pColorAttachments = &att};
   (void)fmt;
   CmdBeginRendering(cb, &ri);
   if (!src) {
      CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      VkBuffer b = r->vb;
      VkDeviceSize off = (variant == 5) ? 128 : 0, str = 32;
      CmdBindVertexBuffers2_(cb, 0, 1, &b, &off, NULL, &str);
      VkViewport vp = {0, 0, BR_W, BR_H, 0.0f, 1.0f};
      VkRect2D sc = {{0, 0}, {BR_W, BR_H}};
      CmdSetViewportWithCount(cb, 1, &vp);
      CmdSetScissorWithCount(cb, 1, &sc);
      CmdSetLineWidth(cb, 1.0f);
      CmdSetDepthBias(cb, 0.0f, 0.0f, 0.0f);
      float bc[4] = {0, 0, 0, 0};
      CmdSetBlendConstants(cb, bc);
      CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
      CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
      CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
      CmdSetCullMode(cb, VK_CULL_MODE_NONE);
      CmdSetFrontFace(cb, VK_FRONT_FACE_CLOCKWISE);   /* apilog prints the enum: front=1 = VK_FRONT_FACE_CLOCKWISE */
      CmdSetPrimitiveTopology(cb, variant == 5 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN);
      CmdSetDepthTestEnable(cb, VK_FALSE);
      CmdSetDepthWriteEnable(cb, VK_FALSE);
      CmdSetDepthCompareOp(cb, VK_COMPARE_OP_NEVER);   /* apilog: df=0 */
      CmdSetDepthBoundsTestEnable(cb, VK_FALSE);
      CmdSetStencilTestEnable(cb, VK_FALSE);
      CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
      CmdSetRasterizerDiscardEnable(cb, VK_FALSE);
      CmdSetDepthBiasEnable(cb, VK_FALSE);
      CmdSetPrimitiveRestartEnable(cb, VK_FALSE);
      if (CmdSetPolygonModeEXT_) CmdSetPolygonModeEXT_(cb, VK_POLYGON_MODE_FILL);
      if (g_have_dyn_dclip && CmdSetDepthClipEnableEXT_) CmdSetDepthClipEnableEXT_(cb, VK_TRUE);   /* apilog: clip=1 */
      VkDescriptorSet ds = r->dset;
      CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, r->pl, variant == 4 ? 0 : 2, 1, &ds, 0, NULL);
      char pc[52] = {0};   /* zink's gfx_pushconst block (52 B); the frame's blocks are zero */
      CmdPushConstants(cb, r->pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
      CmdDraw(cb, variant == 5 ? 6 : 4, 1, 0, 0);
   }
   CmdEndRendering(cb);
   return 1;
}

static int
test_blitreplay(void)
{
   struct br_res r;
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "br fence");
   if (!br_setup(&r)) { br_destroy(&r); DestroyFence(dev, f, NULL); return 0; }
   const char *sel = getenv("BLITREPLAY");
   int rows[8], nrow = 0;
   if (!sel || !*sel) sel = "0,6";
   for (char *p = (char *)sel; *p && nrow < 8;) {
      char *end;
      const long v = strtol(p, &end, 10);
      /* every token must be a number inside 0..6 followed by a comma or the end: "0,typo,6" used to fill the rest of the
       * slots with row 0 and silently skip row 6 */
      if (end == p || v < 0 || v > 6 || (*end != ',' && *end != '\0')) {
         printf("{\"test\":\"blitreplay\",\"fail\":\"bad BLITREPLAY token\",\"ok\":false}\n");
         br_destroy(&r);
         DestroyFence(dev, f, NULL);
         return 0;
      }
      rows[nrow++] = (int)v;
      p = (*end == ',') ? end + 1 : end;
   }
   int ok = 1;
   for (int i = 0; i < nrow; i++) {
      const int v = rows[i];
      const int vs_ours = v == 2 || v == 6;
      /* declared before the first goto so every failure path can free what exists and nothing else */
      VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
      VkPipeline pipe = VK_NULL_HANDLE;
      vs = load_spv(vs_ours ? "blitv_o.vert.spv" : "blitv_z.vert.spv");
      fs = load_spv(v == 0 || v == 2 || v == 5 ? "blitfs_z.frag.spv" :
                    v == 1 ? "blitfs_o.frag.spv" : v == 3 ? "blitfs_o_b0.frag.spv" :
                    v == 4 ? "blitfs_o_s0.frag.spv" : "blitfs_o.frag.spv");
      if (!vs || !fs) { ok = 0; goto row_out; }
      /* descriptor layout: the frame has 3 sets and the sampler at set 2 binding 128; rows 3/4 move exactly one of the
       * two, which is the only way the FS's hard-coded decorations can be compared */
      const int dsidx = v == 4 ? 0 : 2, dbind = v == 3 ? 0 : 128;
      for (int k = 0; k < 3; k++) {
         VkDescriptorSetLayoutBinding lb = {.binding = (uint32_t)dbind, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
         VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = k == dsidx ? 1 : 0, .pBindings = &lb};
         if (CreateDescriptorSetLayout(dev, &dli, NULL, &r.dsl[k]) != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
      }
      /* one pool per row, created and checked here: a failed recreation used to reach AllocateDescriptorSets as NULL */
      VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
      VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
         .poolSizeCount = 1, .pPoolSizes = &ps};
      if (CreateDescriptorPool(dev, &dpi, NULL, &r.dp) != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
      VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = r.dp,
         .descriptorSetCount = 1, .pSetLayouts = &r.dsl[dsidx]};
      if (AllocateDescriptorSets(dev, &dai, &r.dset) != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
      VkDescriptorImageInfo dii = {r.smp, r.srcv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = r.dset,
         .dstBinding = (uint32_t)dbind, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .pImageInfo = &dii};
      UpdateDescriptorSets(dev, 1, &w, 0, NULL);
      VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, .size = 52};
      VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 3,
         .pSetLayouts = r.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
      if (CreatePipelineLayout(dev, &pli, NULL, &r.pl) != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
      VkPipelineShaderStageCreateInfo st[2] = {
         {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
         {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
      VkVertexInputBindingDescription bd = {0, 32, VK_VERTEX_INPUT_RATE_VERTEX};
      VkVertexInputAttributeDescription ad[2] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
                                                 {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16}};
      VkPipelineVertexInputStateCreateInfo vis = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
         .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &bd,
         .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = ad};
      VkPipelineInputAssemblyStateCreateInfo ias = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
         .topology = v == 5 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN};
      VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
         .viewportCount = 0, .scissorCount = 0};   /* 04135/04136: 0 with VK_DYNAMIC_STATE_*_WITH_COUNT */
      VkPipelineRasterizationDepthClipStateCreateInfoEXT dce = g_dce;
      dce.depthClipEnable = VK_TRUE;   /* apilog: clip=1 */
      VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
         .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_CLOCKWISE,
         .lineWidth = 1.0f, .rasterizerDiscardEnable = VK_FALSE, .depthClampEnable = VK_FALSE, .depthBiasEnable = VK_FALSE};
      if (g_have_dclip) { dce.pNext = NULL; rs.pNext = &dce; }   /* static value: ignored while the dynamic state below is declared */
      VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      VkPipelineColorBlendAttachmentState cba = {.blendEnable = VK_FALSE, .colorWriteMask = 0xf};
      VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
         .attachmentCount = 1, .pAttachments = &cba};
      VkDynamicState dyn[24] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT,
         VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
         VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
         VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
         VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
         VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
         VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
         VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
         VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
      unsigned ndyn = 21;
      if (CmdSetPolygonModeEXT_) dyn[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
      if (g_have_dyn_dclip) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT;   /* the EDS3 bit, not g_have_dclip */
      VkPipelineDynamicStateCreateInfo dys = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
         .dynamicStateCount = ndyn, .pDynamicStates = dyn};
      VkFormat cfmt = VK_FORMAT_B8G8R8A8_UNORM;
      VkPipelineRenderingCreateInfo prc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
         .colorAttachmentCount = 1, .pColorAttachmentFormats = &cfmt};
      VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &prc,
         .stageCount = 2, .pStages = st, .pVertexInputState = &vis, .pInputAssemblyState = &ias,
         .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = NULL,
         .pColorBlendState = &cbs, .pDynamicState = &dys, .layout = r.pl};
      VkResult pr = CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe);
      if (pr != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
      /* the earlier submission: the source pass (CLEAR blue), and its layout transition to sampled */
      for (int sub = 0; sub < 2; sub++) {
         VkCommandBuffer cb;
         VkCommandBufferAllocateInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = r.pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
         if (AllocateCommandBuffers(dev, &cbi, &cb) != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
         VkCommandBufferBeginInfo bi2 = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
         if (BeginCommandBuffer(cb, &bi2) != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
         if (!br_pass(&r, cb, sub == 0, pipe, v)) { ok = 0; goto row_out; }
         if (sub == 0) {
            VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
               .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
               .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
               .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
               .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
               .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               .image = r.src, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            VkDependencyInfo dp = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
               .pImageMemoryBarriers = &ib};
            CmdPipelineBarrier2(cb, &dp);
         }
         if (sub == 1) {
            /* the readback below reads the destination's colour writes through the mapping: colour-attachment writes
             * are not visible to the host by themselves and a fence wait is not a memory dependency */
            VkMemoryBarrier2 hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
               .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
               .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
               .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
            VkDependencyInfo hdp = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
               .pMemoryBarriers = &hb};
            CmdPipelineBarrier2(cb, &hdp);
         }
         if (EndCommandBuffer(cb) != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
         VkCommandBuffer cbs2[2] = {cb, VK_NULL_HANDLE};
         unsigned ncb = 1;
         if (sub == 1) {   /* the frame's submit is ncbs=2: its draw cb plus a sync cb (barriers only) */
            VkCommandBufferAllocateInfo cbi2 = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
               .commandPool = r.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            if (AllocateCommandBuffers(dev, &cbi2, &cbs2[1]) == VK_SUCCESS) {
               VkCommandBufferBeginInfo bi3 = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                  .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
               BeginCommandBuffer(cbs2[1], &bi3);
               EndCommandBuffer(cbs2[1]);
               ncb = 2;
            }
         }
         VkSubmitInfo si2 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = ncb, .pCommandBuffers = cbs2};
         if (QueueSubmit(queue, 1, &si2, f) != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
         /* bounded like scene_draw: a failed wait must not be reset and must not be followed by a pixel read */
         const VkResult wr = WaitForFences(dev, 1, &f, VK_TRUE, 2000000000ull);
         if (wr != VK_SUCCESS) {
            if (wr == VK_TIMEOUT) WaitForFences(dev, 1, &f, VK_TRUE, UINT64_MAX);
            g_fail = 1; ok = 0; goto row_out;
         }
         if (ResetFences(dev, 1, &f) != VK_SUCCESS) { g_fail = 1; ok = 0; goto row_out; }
         if (sub == 1) {
            /* the readback memory is only asked to be HOST_VISIBLE (br_img's memtype): invalidate the mapping before the
             * host reads it, which the spec requires unless the type is HOST_COHERENT (the call is a no-op there) */
            VkMappedMemoryRange mmr = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = r.dstm,
               .offset = 0, .size = VK_WHOLE_SIZE};
            InvalidateMappedMemoryRanges(dev, 1, &mmr);
         }
      }
      if (g_fake) {
         printf("{\"test\":\"blitreplay\",\"variant\":%d,\"name\":\"%s\",\"skipped\":\"fake backend\",\"ok\":true}\n",
                v, g_brname[v]);
      } else {
         /* the destination pass keeps the frame's LOAD_OP_DONT_CARE, so the pixels the draw does not write are
          * undefined: the statistics cover the footprint every row draws (the fan's (0,1,2)+(0,2,3), which leaves the
          * right-hand wedge -x < y < x, x > 0 untouched), never the whole 800x600 */
         double mr = 0, mg = 0, mb = 0;
         uint32_t cov = 0, area = 0;
         for (int y = 0; y < BR_H; y++)
            for (int x = 0; x < BR_W; x++) {
               const double nx = (x + 0.5) / BR_W * 2.0 - 1.0, ny = (y + 0.5) / BR_H * 2.0 - 1.0;   /* NDC */
               if (nx > 0.0 && ny > -nx && ny < nx) continue;   /* the fan's uncovered wedge: undefined contents */
               const uint8_t *p = r.dpx + y * r.dpitch + x * 4;
               mr += p[2], mg += p[1], mb += p[0];   /* fmt 44 = B8G8R8A8_UNORM */
               cov += p[3] != 0;
               area++;
            }
         mr /= (double)area, mg /= (double)area, mb /= (double)area;
         const uint8_t *c = r.dpx + (BR_H / 2) * r.dpitch + (BR_W / 2) * 4;
         printf("{\"test\":\"blitreplay\",\"variant\":%d,\"name\":\"%s\",\"mean\":\"%.1f/255\",\"rgb\":\"%.1f,%.1f,%.1f\","
                "\"centre\":\"%u,%u,%u,%u\",\"coverage\":%u,\"area\":%u,\"ok\":true}\n",
                v, g_brname[v], (mr + mg + mb) / 3.0, mr, mg, mb, c[2], c[1], c[0], c[3], cov, area);
      }
   row_out:   /* success and every failure: one place, so a failed row cannot leave a module, fence or pool live */
      DeviceWaitIdle(dev);
      if (pipe) DestroyPipeline(dev, pipe, NULL);
      if (r.pl) { DestroyPipelineLayout(dev, r.pl, NULL); r.pl = VK_NULL_HANDLE; }
      for (int k = 0; k < 3; k++) if (r.dsl[k]) { DestroyDescriptorSetLayout(dev, r.dsl[k], NULL); r.dsl[k] = VK_NULL_HANDLE; }
      if (r.dp) { DestroyDescriptorPool(dev, r.dp, NULL); r.dp = VK_NULL_HANDLE; }
      if (vs) DestroyShaderModule(dev, vs, NULL);
      if (fs) DestroyShaderModule(dev, fs, NULL);
      if (!ok) break;
   }
   br_destroy(&r);
   DestroyFence(dev, f, NULL);
   return ok;
}

static const float ID[4] = {1, 0, 0, 0};

/* GPU-read indirect draw (rung 2/3): the VkDrawIndirectCommand exists only on the GPU. The host zeroes the buffer at
 * record time, a compute job writes {vertexCount 3, instanceCount 1, firstVertex 0, firstInstance 0}, the app's barrier
 * orders the write against DRAW_INDIRECT, and the draw (non-indexed, the same triangle as "triangle") must paint 8192
 * pixels. A driver that expands the command on the CPU at submit sees vertexCount 0 and draws nothing, which is exactly
 * what main did and why DXVK/GPU-driven frames could not use indirect draws.
 *
 * Three runs make the point on hardware (MALI_PIPE_DBG=1 names each one):
 *   (default)           arguments read on the GPU (command stream), no drain  -> coverage 8192
 *   MALI_IND_CPU=1      arguments read on the CPU, NO drain (the failing control) -> coverage 0: the compute job's write
 *                       is invisible because the mapping is read at submit, before the producer frame is even submitted
 *   MALI_IND_CPU=drain  arguments read on the CPU after a drain (the pre-rung-2 shape, correct but serialized) -> 8192
 * So the default cannot be passing through the same path as the control: without the drain the CPU read has nothing. */
static int
test_indirect_gpu(void)
{
   struct scene s = {.mode = MODE_INDGPU};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, 0)) return 0;
   float rot[1][4] = {{ID[0], ID[1], ID[2], ID[3]}};
   CHECK(!memcmp(s.argsp, "\0\0\0\0\0\0\0\0", 8), "the command buffer must still be zero at record time");
   g_hostread = 1;   /* the coverage check below reads the colour image through its mapping: it needs the dependency */
   if (!scene_draw(&s, 1, rot, f)) return 0;
   /* the producer ran: the GPU wrote the command (texture and buffer writes reach a coherent mapping after the fence) */
   uint32_t cmd[4];
   {   /* both allocations are read here (the command buffer and, in report(), the colour image): invalidate both, since
        * HOST_VISIBLE memory need not be coherent */
      VkMappedMemoryRange mr[2] = {{.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s.argsmem, .offset = 0, .size = VK_WHOLE_SIZE},
                                    {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s.colmem, .offset = 0, .size = VK_WHOLE_SIZE}};
      InvalidateMappedMemoryRanges(dev, 2, mr);
   }
   memcpy(cmd, s.argsp, sizeof cmd);
   if (!g_fake)
      CHECK(cmd[0] == 3 && cmd[1] == 1 && cmd[2] == 0 && cmd[3] == 0,
            "compute job wrote {vertexCount %u, instanceCount %u, firstVertex %u, firstInstance %u}", cmd[0], cmd[1], cmd[2], cmd[3]);
   int ok = report("indirect_gpu", &s, 8192.0, 1.0, 0);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

static int
test_triangle(void)
{
   struct scene s = {.mode = MODE_TRI};   /* scene_create() takes s->mode as an input */
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, 0)) return 0;
   double t0 = now_us();
   for (int i = 0; i < g_loop; i++) {
      /* rotate by i degrees around the centre: area is invariant */
      float a = (float)(i % 360) * 3.14159265f / 180.0f;
      float rot[1][4] = {{cosf(a), sinf(a), 0, 0}};
      if (!scene_draw(&s, 1, rot, f)) return 0;
      if (!g_fake) {
         uint32_t cov = count_cov(&s);
         double err = fabs((double)cov - 8192.0) / 8192.0 * 100.0;
         CHECK(err <= 1.0, "iteration %d coverage %u (%.2f%%)", i, cov, err);
      }
   }
   double dt = (now_us() - t0) / g_loop;
   /* identity rotation for the colour check */
   float rot[1][4] = {{ID[0], ID[1], ID[2], ID[3]}};
   if (!scene_draw(&s, 1, rot, f)) return 0;
   int ok = report("triangle", &s, 8192.0, 1.0, 1);
   printf("{\"test\":\"triangle_loop\",\"n\":%d,\"mean_us\":%.1f,\"loop_reset\":%d,\"ok\":%s}\n", g_loop, dt, g_reset,
          ok ? "true" : "false");
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* The counter file is per process: a fixed /tmp name was shared by every test run on the machine (other worktrees, parallel check.sh) and
 * made share_inst / share_dirty fail at random with wrapped or foreign byte totals. */
static char g_alloc_stats[256];   /* an externally set MALI_ALLOC_STATS may be an absolute path */
static int g_alloc_stats_own;   /* we made the name: remove it at exit. An externally set MALI_ALLOC_STATS is the caller's */
static void
alloc_stats_rm(void)
{
   if (g_alloc_stats[0] && g_alloc_stats_own) unlink(g_alloc_stats);
}
static void
alloc_stats_start(void)   /* fresh counter file; the library writes the running total of hw_alloc bytes to $MALI_ALLOC_STATS at every submit */
{
   if (!g_alloc_stats[0]) {
      const char *e = getenv("MALI_ALLOC_STATS");   /* build-t_arena.sh compares two processes through the same file name */
      if (e && e[0]) {
         snprintf(g_alloc_stats, sizeof g_alloc_stats, "%s", e);
      } else {
         snprintf(g_alloc_stats, sizeof g_alloc_stats, "/tmp/mali_alloc_stats.%d.txt", (int)getpid());
         g_alloc_stats_own = 1;
         atexit(alloc_stats_rm);
      }
   }
   unlink(g_alloc_stats);
   setenv("MALI_ALLOC_STATS", g_alloc_stats, 1);
}

/* arena bytes asked of hw_alloc so far (see alloc_stats_start) */
static unsigned long long
alloc_bytes(void)
{
   FILE *fp = fopen(g_alloc_stats, "r");
   unsigned long long v = 0;
   if (fp) {
      if (fscanf(fp, "%llu", &v) != 1) v = 0;
      fclose(fp);
   }
   return v;
}

/* ---- many draws in ONE frame (10k-50k): arena / CS / heap growth must not run out (was DEVICE_LOST above ~7k draws) ---- */
static int
test_many(void)
{
   int counts[] = {3000, 10000, 50000};
   if (getenv("MALI_MANY_COUNTS")) {   /* e.g. "3000": only the 3k frame (host profiling) */
      memset(counts, 0, sizeof counts);
      counts[0] = atoi(getenv("MALI_MANY_COUNTS"));
   }
   alloc_stats_start();
   const int nrep = getenv("MALI_MANY_REPS") ? atoi(getenv("MALI_MANY_REPS")) : 3;
   /* MALI_MANY_DYN=0: plain push-constant triangles; default: dynamic-UBO offset + DrawIndexed per draw (the bench2 triangle shape) */
   g_dyn = !getenv("MALI_MANY_DYN") || atoi(getenv("MALI_MANY_DYN"));
   struct scene s = {.mode = g_dyn ? MODE_UBO : MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, 0)) return 0;
   float (*rot)[4] = malloc(50000 * sizeof *rot);
   for (int i = 0; i < 50000; i++) memcpy(rot[i], ID, sizeof rot[i]);
   int ok = 1;
   for (unsigned c = 0; ok && c < sizeof counts / sizeof *counts && counts[c]; c++) {
      g_t_rec = g_t_sub = 0;
      unsigned long long ab0 = alloc_bytes();   /* total at the previous submit: the first rep of a size counts from there */
      double t0 = now_us();
      for (int rep = 0; ok && rep < nrep; rep++)
         ok &= scene_draw(&s, counts[c], (const float (*)[4])rot, f);
      printf("{\"test\":\"many_draws\",\"draws\":%d,\"dyn_ubo\":%d,\"us_per_draw\":%.3f,\"record_us\":%.3f,\"submit_us\":%.3f,\"alloc_B_per_draw\":%.0f,\"ok\":%s}\n", counts[c], g_dyn,
             (now_us() - t0) / nrep / counts[c], g_t_rec / nrep / counts[c], g_t_sub / nrep / counts[c],
             (double)(alloc_bytes() - ab0) / nrep / counts[c], ok ? "true" : "false");
   }
   if (ok && !g_dyn) ok = report("many_draws", &s, 8192.0, 1.0, 1);
   g_dyn = 0;
   free(rot);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}


/* ---- dxvk_frame: a DXVK-shaped frame, the CPU cost of the driver per draw / per submit (host microbenchmark, fake backend) ----
 * 3 render passes (60/30/10 % of the draws), per draw: 16 B push constants, a descriptor write + bind of a set of its own (DXVK rewrites
 * its UBO/texture sets every few draws), per 4 draws a pipeline switch (two pipelines), per 8 draws cull/front-face/depth-bias/
 * blend-constant/viewport/scissor changes, per 16 draws a vertex-buffer + index-buffer rebind; indexed draws. One QueueSubmit per frame.
 * MALI_DXVK_DRAWS (3000), MALI_DXVK_REPS (200). Prints ns_per_draw (record+submit), record_ns_per_draw, submit_ns_per_draw, submit_ns. */
static int
test_dxvk_frame(void)
{
   long n_l = 3000, nrep_l = 200;
   const char *ev[2] = {getenv("MALI_DXVK_DRAWS"), getenv("MALI_DXVK_REPS")};
   long *dst[2] = {&n_l, &nrep_l};
   for (int i = 0; i < 2; i++) {   /* checked conversion: a zero/negative/non-numeric count would divide by zero in the report yet print ok:true */
      char *end = NULL;
      if (!ev[i]) continue;
      long v = strtol(ev[i], &end, 10);
      if (end == ev[i] || *end || v <= 0 || v > 10000000) { printf("MALI_DXVK_%s must be a positive integer (got '%s')\n", i ? "REPS" : "DRAWS", ev[i]); return 0; }
      *dst[i] = v;
   }
   const int n = (int)n_l, nrep = (int)nrep_l;
   g_dxvk = 1;
   struct scene s = {.mode = MODE_UBO};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, 0)) { g_dxvk = 0; return 0; }
   /* one set per draw: each is written once and bound once per command buffer (rewriting a set that the recording cb already bound is invalid);
    * the previous frame has completed (fence) before its sets are written again */
   VkDescriptorPool dxpool = VK_NULL_HANDLE;
   VkDescriptorSet *dxsets = calloc((size_t)n, sizeof *dxsets);
   if (!dxsets) { printf("out of memory for %d descriptor sets\n", n); scene_destroy(&s); DestroyFence(dev, f, NULL); return 0; }
   {
      VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, (uint32_t)n};
      VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = (uint32_t)n, .poolSizeCount = 1, .pPoolSizes = &ps};
      VkDescriptorSetLayout *ls = malloc((size_t)n * sizeof *ls);
      if (!ls) { printf("out of memory for %d set layouts\n", n); free(dxsets); scene_destroy(&s); DestroyFence(dev, f, NULL); return 0; }
      for (int i = 0; i < n; i++) ls[i] = s.dsl;
      VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = (uint32_t)n, .pSetLayouts = ls};
      CHECK(CreateDescriptorPool(dev, &dpi, NULL, &dxpool) == VK_SUCCESS, "dx pool");
      dai.descriptorPool = dxpool;
      CHECK(AllocateDescriptorSets(dev, &dai, dxsets) == VK_SUCCESS, "dx sets");
      free(ls);
   }
   alloc_stats_start();
   double t_rec = 0, t_sub = 0, t_all = 0;
   int ok = 1;
   for (int rep = -5; ok && rep < nrep; rep++) {   /* 5 warm-up frames */
      double t0 = now_us(), tr;
      VkCommandBuffer cb;
      VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
      CHECK(AllocateCommandBuffers(dev, &ai, &cb) == VK_SUCCESS, "alloc cb");
      VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      CHECK(BeginCommandBuffer(cb, &bi) == VK_SUCCESS, "begin");
      VkClearValue cv[2] = {{.color = {{0, 0, 0, 0}}}, {.depthStencil = {1.0f, 0}}};
      VkViewport vp = {0, 0, W, H, 0.0f, 1.0f};
      VkRect2D sc = {{0, 0}, {W, H}};
      VkBuffer vbs[2] = {s.vb[0], s.vb[1]};
      VkDeviceSize offs[2] = {0, 0};
      const float bc[4] = {0.1f, 0.2f, 0.3f, 0.4f};
      int d = 0;
      static const int split[3] = {60, 30, 10};
      for (int pass = 0; pass < 3; pass++) {
         int cnt = pass == 2 ? n - d : n * split[pass] / 100;
         VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s.rp, .framebuffer = s.fb,
                                     .renderArea = {{0, 0}, {W, H}}, .clearValueCount = s.depth ? 2 : 1, .pClearValues = cv};
         CmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
         CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipe);
         CmdSetViewport(cb, 0, 1, &vp);
         CmdSetScissor(cb, 0, 1, &sc);
         CmdBindVertexBuffers(cb, 0, 2, vbs, offs);
         CmdBindIndexBuffer(cb, s.ib, 16, VK_INDEX_TYPE_UINT32);
         for (int i = 0; i < cnt; i++, d++) {
            if ((d & 3) == 0) CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (d & 4) ? s.pipe2 : s.pipe);
            if ((d & 7) == 0) {
               CmdSetCullMode(cb, (d & 8) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE);
               CmdSetFrontFace(cb, (d & 16) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
               CmdSetDepthBias(cb, (float)((d >> 3) & 3), 0.0f, 1.0f);   /* d is a multiple of 8 here: the update index d >> 3 is what changes */
               CmdSetBlendConstants(cb, bc);
               vp.x = (float)((d >> 3) & 1);
               sc.offset.x = (d >> 3) & 1;
               CmdSetViewport(cb, 0, 1, &vp);
               CmdSetScissor(cb, 0, 1, &sc);
            }
            if ((d & 15) == 0) {
               offs[0] = (d & 16) ? 16 : 0;
               CmdBindVertexBuffers(cb, 0, 2, vbs, offs);
               CmdBindIndexBuffer(cb, s.ib, 16, VK_INDEX_TYPE_UINT32);
            }
            VkDescriptorBufferInfo bi2 = {s.ubo[d % 3], 0, 16};
            VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dxsets[d], .dstBinding = 0,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi2};
            UpdateDescriptorSets(dev, 1, &w, 0, NULL);
            CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0, 1, &dxsets[d], 0, NULL);
            float pc[4] = {1, 0, 0, (float)(d & 7)};
            CmdPushConstants(cb, s.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, pc);
            CmdDrawIndexed(cb, 6, 1, 0, 3, 0);
         }
         CmdEndRenderPass(cb);
      }
      CHECK(EndCommandBuffer(cb) == VK_SUCCESS, "end");
      tr = now_us();
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
      VkResult r = QueueSubmit(queue, 1, &si, f);
      double ts = now_us();
      CHECK(r == VK_SUCCESS, "submit = %d", r);
      CHECK(WaitForFences(dev, 1, &f, VK_TRUE, 20000000000ull) == VK_SUCCESS, "wait");
      ResetFences(dev, 1, &f);
      FreeCommandBuffers(dev, s.pool, 1, &cb);
      if (rep >= 0) { t_rec += tr - t0; t_sub += ts - tr; t_all += ts - t0; }
   }
   printf("{\"test\":\"dxvk_frame\",\"draws\":%d,\"passes\":3,\"frames\":%d,\"ns_per_draw\":%.1f,\"record_ns_per_draw\":%.1f,\"submit_ns_per_draw\":%.1f,\"submit_ns\":%.0f,\"alloc_B_per_draw\":%.0f,\"ok\":%s}\n",
          n, nrep, t_all * 1000.0 / nrep / n, t_rec * 1000.0 / nrep / n, t_sub * 1000.0 / nrep / n, t_sub * 1000.0 / nrep,
          (double)alloc_bytes() / (nrep + 5) / n, ok ? "true" : "false");
   g_dxvk = 0;
   if (dxpool) DestroyDescriptorPool(dev, dxpool, NULL);
   free(dxsets);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}


static uint32_t px_at(struct scene *s, int x, int y);

/* descriptor sharing between consecutive draws: draws that differ in exactly one thing (push constant / viewport-scissor) must each get
 * their own data. Pixels on hardware only. */
static int
test_share(void)
{
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, 0)) return 0;
   int ok = 1;
   /* four quarter-size triangles at (+-.5, +-.5); consecutive duplicates (identical state) are mixed with changes */
   const float q[4][4] = {{.5f, 0, -.5f, -.5f}, {.5f, 0, .5f, -.5f}, {.5f, 0, -.5f, .5f}, {.5f, 0, .5f, .5f}};
   float rot[8][4];
   const int order[8] = {0, 0, 1, 2, 2, 2, 3, 1};
   for (int i = 0; i < 8; i++) memcpy(rot[i], q[order[i]], sizeof rot[i]);
   ok &= scene_draw(&s, 8, (const float (*)[4])rot, f);
   if (ok && !g_fake) {
      for (int k = 0; k < 4; k++) {
         int cx = (int)((q[k][2] * .5f + .5f) * W), cy = (int)((q[k][3] * .5f + .5f) * H);
         CHECK(px_at(&s, cx, cy) != 0, "share: triangle %d (push constant) missing at %d,%d", k, cx, cy);
      }
      CHECK(px_at(&s, W / 2, H / 2) == 0 || g_colbpp == 8, "share: stray pixel at the centre");
      ok &= report("share_push", &s, 8192.0, 2.0, 0);
   } else if (ok) printf("{\"test\":\"share_push\",\"skipped\":\"fake backend\",\"ok\":true}\n");
   /* identical draw and push constants, scissor alternates left/right half: both halves must be drawn */
   g_share = 2;
   float id[4][4];
   for (int i = 0; i < 4; i++) memcpy(id[i], ID, sizeof id[i]);
   ok &= scene_draw(&s, 4, (const float (*)[4])id, f);
   g_share = 0;
   if (ok) ok &= report("share_scissor", &s, 8192.0, 1.0, 0);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* ---- stencil: coverage / pixel checks against the stencil test (pixels only on hardware) ---- */
static uint32_t
px_at(struct scene *s, int x, int y)
{
   uint32_t v;
   memcpy(&v, s->px + y * s->pitch + x * g_colbpp, 4);
   return v;
}

struct st_case {
   const char *name;
   VkCompareOp cmp_f, cmp_b;
   VkStencilOp fail, pass;
   uint32_t cmask, wmask, ref, clear;
   int cw, dyn;
   double expect;               /* coverage of one triangle (8192 px) or 0 */
};

static int
test_st_cov(const struct st_case *c, uint32_t *covout)
{
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   g_st = (struct st_state){.on = 1, .cmp_f = c->cmp_f, .cmp_b = c->cmp_b, .fail = c->fail, .dfail = VK_STENCIL_OP_KEEP,
                         .pass = c->pass, .cmask = c->cmask, .wmask = c->wmask, .ref = c->ref, .clear = c->clear,
                         .cw = c->cw, .dyn = c->dyn};
   int ok = scene_create(&s, 1);
   float rot[1][4] = {{1, 0, 0, 0}};
   if (ok) ok = scene_draw(&s, 1, rot, f);
   g_st = (struct st_state){0};
   if (ok) {
      if (g_fake) {
         printf("{\"test\":\"%s\",\"skipped\":\"fake backend\",\"ok\":true}\n", c->name);
      } else {
         uint32_t cov = count_cov(&s);
         if (covout) { *covout = cov; scene_destroy(&s); DestroyFence(dev, f, NULL); return 1; }
         ok = c->expect == 0 ? cov == 0 : fabs((double)cov - c->expect) / c->expect * 100.0 <= 2.5;
         CHECK(ok, "%s coverage %u expected %.0f", c->name, cov, c->expect);
         printf("{\"test\":\"%s\",\"coverage\":%u,\"ok\":%s}\n", c->name, cov, ok ? "true" : "false");
      }
   }
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* centre pixel of: draw A only, B only, A then B under the stencil state `st`.
 * wmask != 0 -> the INCR_CLAMP pass op marks A, B is rejected where A overlaps (centre == A);
 * wmask == 0 -> nothing is written, B overwrites (centre == B). */
static int
test_st_two(const char *name, int dyn, uint32_t wmask)
{
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   g_st = (struct st_state){.on = 1, .cmp_f = VK_COMPARE_OP_EQUAL, .cmp_b = VK_COMPARE_OP_EQUAL, .fail = VK_STENCIL_OP_KEEP,
                         .pass = VK_STENCIL_OP_INCREMENT_AND_CLAMP, .cmask = 0xff, .wmask = wmask, .ref = 0, .clear = 0, .dyn = dyn};
   int ok = scene_create(&s, 1);
   float one[2][4] = {{1, 0, 0, 0}, {-1, 0, 0, 0}};
   uint32_t a = 0, b = 0, ab = 0;
   if (ok) ok = scene_draw(&s, 1, &one[0], f);
   if (ok) a = px_at(&s, 128, 128);
   if (ok) ok = scene_draw(&s, 1, &one[1], f);
   if (ok) b = px_at(&s, 128, 128);
   if (ok) ok = scene_draw(&s, 2, one, f);
   if (ok) ab = px_at(&s, 128, 128);
   g_st = (struct st_state){0};
   if (ok) {
      if (g_fake) {
         printf("{\"test\":\"%s\",\"skipped\":\"fake backend\",\"ok\":true}\n", name);
      } else {
         CHECK(a != b, "%s: centre A %08x == B %08x (test is blind)", name, a, b);
         uint32_t want = wmask ? a : b;
         ok = ok && ab == want;
         CHECK(ab == want, "%s: centre %08x expected %08x (A %08x B %08x)", name, ab, want, a, b);
         printf("{\"test\":\"%s\",\"centre\":\"%08x\",\"want\":\"%08x\",\"ok\":%s}\n", name, ab, want, ok ? "true" : "false");
      }
   }
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

static int
test_stencil(VkFormat fmt)
{
   VkFormat save = g_depfmt;
   g_depfmt = fmt;
   const VkCompareOp EQ = VK_COMPARE_OP_EQUAL, NV = VK_COMPARE_OP_NEVER, AL = VK_COMPARE_OP_ALWAYS;
   const VkStencilOp KP = VK_STENCIL_OP_KEEP;
   const struct st_case cases[] = {
      {"stencil_never", NV, NV, KP, KP, 0xff, 0xff, 0, 0, 0, 0, 0},
      {"stencil_always", AL, AL, KP, KP, 0xff, 0xff, 0, 0, 0, 0, 8192},
      {"stencil_eq_pass", EQ, EQ, KP, KP, 0xff, 0xff, 5, 5, 0, 0, 8192},
      {"stencil_eq_fail", EQ, EQ, KP, KP, 0xff, 0xff, 4, 5, 0, 0, 0},
      {"stencil_cmask", EQ, EQ, KP, KP, 0x0f, 0xff, 0x05, 0x15, 0, 0, 8192},     /* (0x15 & 0xf) == (0x05 & 0xf) */
      {"stencil_cmask_fail", EQ, EQ, KP, KP, 0xff, 0xff, 0x05, 0x15, 0, 0, 0},
      {"stencil_dyn_ref", EQ, EQ, KP, KP, 0xff, 0xff, 5, 5, 0, 1, 8192},         /* static ref is 9, mask 0x0f */
      {"stencil_dyn_cmask", EQ, EQ, KP, KP, 0x0f, 0xff, 0x05, 0x15, 0, 1, 8192},
   };
   int ok = 1;
   for (unsigned i = 0; ok && i < sizeof cases / sizeof *cases; i++) {
      char nm[64];
      struct st_case c = cases[i];
      snprintf(nm, sizeof nm, "%s%s", c.name, fmt == VK_FORMAT_S8_UINT ? "_s8" : fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? "_d32s8" : "_d24s8");
      c.name = nm;
      ok = test_st_cov(&c, NULL);
   }
   /* back faces use the back state: front NEVER / back ALWAYS shows the triangle for exactly one winding */
   if (ok) {
      struct st_case fb = {"stencil_face", NV, AL, KP, KP, 0xff, 0xff, 0, 0, 0, 0, -1}, r0, r1;
      r0 = fb; r1 = fb;
      r1.cw = 1;
      r0.expect = 0; r1.expect = 8192;
      char nm0[64], nm1[64];
      const char *sfx = fmt == VK_FORMAT_S8_UINT ? "_s8" : fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? "_d32s8" : "_d24s8";
      snprintf(nm0, sizeof nm0, "stencil_face_ccw%s", sfx);
      snprintf(nm1, sizeof nm1, "stencil_face_cw%s", sfx);
      r0.name = nm0; r1.name = nm1;
      /* which winding is the back face depends on the vertex order: exactly one of the two must show the triangle */
      uint32_t c0 = 0, c1 = 0;
      ok = test_st_cov(&r0, &c0) && test_st_cov(&r1, &c1);
      if (ok && !g_fake) {
         ok = (c0 == 0 && c1 > 8192 * 0.975 && c1 < 8192 * 1.025) || (c1 == 0 && c0 > 8192 * 0.975 && c0 < 8192 * 1.025);
         CHECK(ok, "%s: front-NEVER/back-ALWAYS coverage ccw %u cw %u (want one 0, one ~8192)", nm0, c0, c1);
         printf("{\"test\":\"stencil_face%s\",\"cov_ccw\":%u,\"cov_cw\":%u,\"ok\":%s}\n", sfx, c0, c1, ok ? "true" : "false");
      }
   }
   if (ok) {
      char nm[64];
      const char *sfx = fmt == VK_FORMAT_S8_UINT ? "_s8" : fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? "_d32s8" : "_d24s8";
      snprintf(nm, sizeof nm, "stencil_incr%s", sfx);
      ok = test_st_two(nm, 0, 0xff);
      if (ok) { snprintf(nm, sizeof nm, "stencil_wmask0%s", sfx); ok = test_st_two(nm, 0, 0); }
      if (ok) { snprintf(nm, sizeof nm, "stencil_dyn_wmask%s", sfx); ok = test_st_two(nm, 1, 0xff); }
      if (ok) { snprintf(nm, sizeof nm, "stencil_dyn_wmask0%s", sfx); ok = test_st_two(nm, 1, 0); }
   }
   g_depfmt = save;
   return ok;
}

/* loadOp LOAD: pass 1 (CLEAR) draws A, pass 2 (LOAD) draws B; the result must equal one pass drawing A then B.
 * kind: 0 depth (g_depfmt), 1 stencil (D32S8, INCR_AND_CLAMP/EQUAL 0, so B is rejected where A overlaps), 2 colour (g_colfmt, no depth),
 * 5/6 the same two-pass shape with a 4x D24S8 / S8 attachment (multisampled stencil LOAD: pass 2 LOADs the samples pass 1 stored). */
static int
test_load(const char *name, int kind)
{
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   VkFormat save = g_depfmt;
   if (kind == 1 || kind == 3 || kind == 4 || kind == 5 || kind == 6) {
      g_depfmt = kind == 5 ? VK_FORMAT_D24_UNORM_S8_UINT : kind == 6 ? VK_FORMAT_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
      g_st = (struct st_state){.on = 1, .cmp_f = VK_COMPARE_OP_EQUAL, .cmp_b = VK_COMPARE_OP_EQUAL, .fail = VK_STENCIL_OP_KEEP,
                               .pass = kind == 3 ? VK_STENCIL_OP_INVERT : kind == 4 ? VK_STENCIL_OP_DECREMENT_AND_WRAP : VK_STENCIL_OP_INCREMENT_AND_CLAMP, .cmask = 0xff, .wmask = 0xff, .ref = 0, .clear = 0};
   }
   g_load = 1;
   int ok = scene_create(&s, kind != 2);
   g_load = 0;
   g_st = (struct st_state){0};
   g_depfmt = save;
   float AB[2][4] = {{1, 0, 0, 0}, {-1, 0, 0, 0}};
   if (kind == 2) { AB[0][2] = -.5f; AB[1][0] = 1; AB[1][2] = .5f; }
   uint32_t a = 0, b = 0, ref = 0, got = 0, cref = 0, cgot = 0;
   if (ok) ok = scene_draw(&s, 2, AB, f);               /* reference: both in one pass (the stencil state lives in s) */
   static const int PX[6][2] = {{128, 128}, {128, 90}, {128, 170}, {90, 150}, {166, 110}, {128, 40}};
   uint32_t pref[6] = {0}, pgot[6] = {0}, p1[6] = {0};
   uint32_t cov1 = 0;
   if (ok) { ref = px_at(&s, 128, 128); cref = count_cov(&s); for (int i = 0; i < 6; i++) pref[i] = px_at(&s, PX[i][0], PX[i][1]); }
   if (ok) ok = scene_draw(&s, 1, &AB[0], f);
   if (ok) a = px_at(&s, 128, 128);
   if (ok) ok = scene_draw(&s, 1, &AB[1], f);
   if (ok) b = px_at(&s, 128, 128);
   if (ok) ok = scene_draw(&s, 1, &AB[0], f);          /* pass 1: clear, A, store */
   if (ok) { cov1 = count_cov(&s); for (int i = 0; i < 6; i++) p1[i] = px_at(&s, PX[i][0], PX[i][1]); }
   s.second = 1;
   if (ok) ok = scene_draw(&s, 1, &AB[1], f);          /* pass 2: LOAD colour+depth(+stencil), B */
   s.second = 0;
   if (ok) { got = px_at(&s, 128, 128); cgot = count_cov(&s); for (int i = 0; i < 6; i++) pgot[i] = px_at(&s, PX[i][0], PX[i][1]); }
   if (ok) {
      if (g_fake) {
         printf("{\"test\":\"%s\",\"skipped\":\"fake backend\",\"ok\":true}\n", name);
      } else {
         if (kind != 2) CHECK(a != b, "%s: centre A %08x == B %08x (test is blind)", name, a, b);
         ok = got == ref && cgot == cref;
         int same = 1;
         for (int i = 0; i < 6; i++) same &= pgot[i] == pref[i];
         ok = ok && same;
         if (!ok) {
            /* Which failure. kind 2 is colour only (no depth attachment), so a coverage shortfall there is the
             * LOAD preload losing edge samples, never "depth came back wrong": name the number and the plane
             * question instead of sending the reader to the depth path. */
            const char *why;
            if (kind == 2)
               why = cgot == cov1 ? "pass 2 wrote nothing (LOAD restored nothing)"
                   : cgot > cref ? "LOAD over-restored: coverage above the one-pass reference"
                   : cgot < cref ? "LOAD lost edge coverage at 4x (antialiased pixels whose samples were not restored) - compare load_roundtrip"
                                  : "coverage equal, pixel values differ";
            else
               why = cgot == cov1 ? "pass2 wrote nothing (colour marker unchanged)" : cgot > cref ? "preload did not take effect: B drawn over A (depth/stencil came back as cleared)" : cgot < cref ? "B over-rejected: depth/stencil came back wrong (too near / non-zero)" : "coverage equal, pixel values differ";
            char pxs[400]; int n = 0;
            for (int i = 0; i < 6; i++)
               n += snprintf(pxs + n, sizeof pxs - n, " (%d,%d)%08x/%08x/%08x", PX[i][0], PX[i][1], p1[i], pref[i], pgot[i]);
            printf("{\"fail\":\"%s: %s; cov pass1 %u ref %u got %u; px pass1/want/got:%s\"}\n", name, why, cov1, cref, cgot, pxs);
         }
         CHECK(ok, "%s: two-pass centre %08x cov %u vs one-pass %08x cov %u (A %08x B %08x)", name, got, cgot, ref, cref, a, b);
         printf("{\"test\":\"%s\",\"centre\":\"%08x\",\"want\":\"%08x\",\"cov\":%u,\"ok\":%s}\n", name, got, ref, cgot, ok ? "true" : "false");
      }
   }
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* RAW (non-blendable) render target: integer (RGBA8UI, RG16UI, R8UI, A8B8G8R8/A2B10G10R10 integer: clear to the raw words) or SNORM / UNORM16 / float (cf: clear to the floats); the render pass clears, one triangle is drawn; the corner pixels must hold the words */
static int
test_int_clear_f(const char *name, VkFormat fmt, unsigned bpp, uint32_t want0, const float *cf)
{
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   g_colfmt = fmt;
   g_colbpp = bpp;
   g_clear_u = !cf;
   g_clear_f = cf;
   int ok = scene_create(&s, 0);
   float one[1][4] = {{1, 0, 0, 0}};
   if (ok) ok = scene_draw(&s, 1, one, f);   /* a triangle in the middle; the corners keep the clear value */
   g_clear_u = 0;
   g_clear_f = NULL;
   uint32_t got = 0, mask = bpp >= 4 ? ~0u : (1u << (8 * bpp)) - 1;
   if (ok && !g_fake) {
      got = px_at(&s, 5, 5) & mask;
      ok = got == want0 && (px_at(&s, 250, 250) & mask) == want0;
   }
   printf("{\"test\":\"%s\",\"px\":\"%08x\",\"want\":\"%08x\",\"ok\":%s%s}\n", name, got, want0, ok ? "true" : "false", g_fake ? ",\"skipped\":\"fake backend\"" : "");
   CHECK(ok, "%s: pixel %08x want %08x", name, got, want0);
   g_colfmt = VK_FORMAT_R8G8B8A8_UNORM;
   g_colbpp = 4;
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* rasterizer discard: draws produce nothing (both stages present, or a vertex-only pipeline); the next pipeline draws normally */
static int
test_discard(const char *name, int mode)
{
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   g_discard = mode;
   int ok = scene_create(&s, 0);
   g_discard = 0;
   float one[1][4] = {{1, 0, 0, 0}};
   if (ok) ok = scene_draw(&s, 1, one, f);
   unsigned cov = 0;
   if (ok && !g_fake) {
      cov = count_cov(&s);
      ok = cov == 0;
   }
   printf("{\"test\":\"%s\",\"coverage\":%u,\"ok\":%s%s}\n", name, cov, ok ? "true" : "false", g_fake ? ",\"skipped\":\"fake backend\"" : "");
   CHECK(ok, "%s: coverage %u, want 0", name, cov);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* dynamic vertex binding stride (rebind=1: a plain BindVertexBuffers follows the stride-16 2-form bind): static stride 4 is wrong; draw 1 binds stride 0 (nothing), draw 2 stride 16 (the triangle) */
static int
test_dynstride(const char *name, int rebind)
{
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   g_dynstr = rebind ? 2 : 1;
   int ok = scene_create(&s, 0);
   float one[1][4] = {{1, 0, 0, 0}};
   if (ok) ok = scene_draw(&s, 1, one, f);
   g_dynstr = 0;
   unsigned cov = 0;
   if (ok && !g_fake) {
      cov = count_cov(&s);
      ok = cov > 1000;
   }
   printf("{\"test\":\"%s\",\"coverage\":%u,\"ok\":%s%s}\n", name, cov, ok ? "true" : "false", g_fake ? ",\"skipped\":\"fake backend\"" : "");
   CHECK(ok, "%s: coverage %u, want the triangle", name, cov);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* depth-only render pass (no colour attachment): the draw must complete */
static int
test_nocol(const char *name, int stencil)
{
   g_nofs = !strncmp(name, "nofs_", 5);   /* nofs_*: FS-less pipeline; the draw must still be emitted (golden stream), CTS .nocolor reads it back */
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   VkFormat save = g_depfmt;
   if (stencil) {
      g_depfmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
      g_st = (struct st_state){.on = 1, .cmp_f = VK_COMPARE_OP_ALWAYS, .cmp_b = VK_COMPARE_OP_ALWAYS, .fail = VK_STENCIL_OP_KEEP,
                               .pass = VK_STENCIL_OP_INCREMENT_AND_CLAMP, .cmask = 0xff, .wmask = 0xff, .ref = 0, .clear = 0};
   }
   g_nocol = 1;
   int ok = scene_create(&s, 1);
   float one[1][4] = {{1, 0, 0, 0}};
   if (ok) ok = scene_draw(&s, 1, one, f);
   g_nocol = 0; g_nofs = 0;
   g_st = (struct st_state){0};
   g_depfmt = save;
   printf("{\"test\":\"%s\",\"ok\":%s}\n", name, ok ? "true" : "false");   /* completion (no hang, no error) is the check; dEQP depth/stencil .nocolor reads the result back */
   CHECK(ok, "%s: depth-only pass failed", name);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

static int
test_int_clear(const char *name, VkFormat fmt, unsigned bpp, uint32_t want0)
{
   return test_int_clear_f(name, fmt, bpp, want0, NULL);
}

/* Alpha histogram in quarter steps: a LOAD that loses samples shows up as a shift to the 0 bucket. Diagnostics. */
static void
alpha_hist(const char *tag, struct scene *s)
{
   unsigned b[6] = {0};
   for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
         unsigned a = s->px[y * s->pitch + x * 4 + 3];
         b[a == 0 ? 0 : a == 255 ? 5 : 1 + (a - 1) / 64] += 1;
      }
   printf("{\"hist\":\"%s\",\"a0\":%u,\"a1_63\":%u,\"a64_127\":%u,\"a128_191\":%u,\"a192_254\":%u,\"a255\":%u}\n",
          tag, b[0], b[1], b[2], b[3], b[4], b[5]);
}

/* the colour readback memory is only HOST_VISIBLE: make the GPU's writes visible to the host mapping before it is read */
static void
inval_col(struct scene *s)
{
   VkMappedMemoryRange mmr = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s->colmem, .offset = 0,
                              .size = VK_WHOLE_SIZE};
   InvalidateMappedMemoryRanges(dev, 1, &mmr);
}

/* Does loadOp LOAD restore every sample? pass 1 clears and draws A (store, resolve), pass 2 LOADs with no
 * draw at all and stores/resolves again: coverage must be identical to pass 1. This isolates the preload
 * from the second draw, so a shortfall is the per-sample restore and not geometry or depth. */
static int
load_roundtrip(const char *name)
{
   if (!(g_fbcounts & VK_SAMPLE_COUNT_4_BIT)) {
      printf("{\"test\":\"%s\",\"skipped\":\"4x MSAA not advertised by the driver\",\"ok\":true}\n", name);
      return 1;
   }
   g_msaa = 1;
   g_msaa_store = 1;
   g_load = 1;
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   g_hostread = 1;   /* colour-write -> HOST_READ dependency in scene_draw: the coverage is read through the mapping */
   int ok = scene_create(&s, 0);
   g_load = 0;
   if (ok) {   /* known destination: the resolve target must not hold stale nonzero alpha that could fake coverage */
      memset(s.px, 0, (size_t)s.pitch * H);
      VkMappedMemoryRange z = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s.colmem, .offset = 0,
                               .size = VK_WHOLE_SIZE};
      FlushMappedMemoryRanges(dev, 1, &z);
   }
   float AB[1][4] = {{1, 0, -.5f, 0}};
   uint32_t c1 = 0, c2 = 0;
   if (ok) ok = scene_draw(&s, 1, AB, f);          /* pass 1: clear + A, stored and resolved */
   if (ok) { inval_col(&s); c1 = count_cov(&s); }
   /* The deferred resolve (storeOp STORE + resolve attachment) used to read a 0x0 region and copy nothing, so c1 was
    * 0 and the c1==c2==c3 compares below were 0 == 0. A pass that rendered nothing is a failure, not a match. */
   CHECK(g_fake || c1 > 1000, "%s: coverage %u - the MSAA store/resolve path produced no pixels (vacuous compare)", name, c1);
   if (!g_fake) alpha_hist("after_pass1", &s);
   s.second = 1;
   if (ok) ok = scene_draw(&s, 0, AB, f);          /* pass 2: LOAD, no draws, store + resolve */
   s.second = 0;
   if (ok) { inval_col(&s); c2 = count_cov(&s); }
   if (!g_fake) alpha_hist("after_load_no_draw", &s);
   /* stage 3: LOAD then DRAW a triangle that covers nothing new (the same A again): if the draw drops the samples
    * the preload restored, coverage falls here; if it keeps them, coverage is unchanged and the loss in the real
    * test comes from B's own samples at the seam. */
   s.second = 1;
   if (ok) ok = scene_draw(&s, 1, AB, f);
   s.second = 0;
   uint32_t c3 = 0;
   if (ok) { inval_col(&s); c3 = count_cov(&s); }
   if (!g_fake) alpha_hist("after_load_and_same_draw", &s);
   if (ok) {
      if (g_fake) {
         printf("{\"test\":\"%s\",\"skipped\":\"fake backend\",\"ok\":true}\n", name);
      } else {
         CHECK(c1 == c2, "%s: coverage after LOAD %u != after pass 1 %u (%d pixels lost by the per-sample preload)", name, c2, c1, (int)(c1 - c2));
         CHECK(c1 == c3, "%s: coverage after LOAD + the same draw %u != pass 1 %u (%d pixels lost by drawing over loaded samples)", name, c3, c1, (int)(c1 - c3));
         printf("{\"test\":\"%s\",\"cov_pass1\":%u,\"cov_after_load\":%u,\"cov_after_load_draw\":%u,\"ok\":%s}\n",
                name, c1, c2, c3, c1 == c2 && c1 == c3 ? "true" : "false");
      }
   }
   g_hostread = 0;
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   g_msaa = 0;
   g_msaa_store = 0;
   return ok;
}

static int
test_msaa_load(const char *name)
{
   if (!(g_fbcounts & VK_SAMPLE_COUNT_4_BIT)) {   /* the driver's advertised count, not the env: see test_msaa */
      printf("{\"test\":\"%s\",\"skipped\":\"4x MSAA not advertised by the driver\",\"ok\":true}\n", name);
      return 1;
   }
   g_msaa = 1;
   g_msaa_store = 1;
   const int ok_main = test_load(name, 2);
   const int ok_rt = load_roundtrip("msaa_load_roundtrip");   /* diagnostics: runs even when the main assertion failed */
   int ok = ok_main && ok_rt;
   g_msaa = 0;
   g_msaa_store = 0;
   return ok;
}

/* Multisampled stencil loadOp LOAD (the CMF/CEF shape: zink starts a 4x pass with stencilLoadOp LOAD). The STENCIL
 * attachment carries a PER-SAMPLE pattern out of pass 1 - draw A with stencil EQUAL 0 / INCREMENT_AND_CLAMP, so every
 * sample A covers becomes 1 and the AA samples at its edge differ from each other - and pass 2 starts with
 * stencilLoadOp=LOAD and draws the SAME triangle with stencil EQUAL 1 / KEEP, i.e. colour lands exactly on the samples
 * pass 1 marked. The mask therefore arrives in the resolved colour, and the control is the same triangle drawn once
 * without a mask. A preload that restores one sample plane into all four (or restores nothing) changes the edge
 * sample count or leaves the pass empty: both fail. Colour uses the hardware Average resolve (storeOp DONT_CARE, the
 * path msaa_resolve4 proves on the device) and never the deferred store+resolve, which reads 0 on the X4.
 * kind 5 = D24S8 (depth and stencil LOAD together), 6 = S8 (stencil LOAD only, the exact call that was refused). */
static int
test_msaa_stencil_load(const char *name, int kind)
{
   if (!(g_fbcounts & VK_SAMPLE_COUNT_4_BIT)) {   /* the driver's advertised count, not the env: see test_msaa */
      printf("{\"test\":\"%s\",\"skipped\":\"4x MSAA not advertised by the driver\",\"ok\":true}\n", name);
      return 1;
   }
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   VkFormat save = g_depfmt;
   const char *sfx = kind == 6 ? "_s8" : "_d24s8";
   g_depfmt = kind == 6 ? VK_FORMAT_S8_UINT : VK_FORMAT_D24_UNORM_S8_UINT;
   g_msaa = 1;
   g_msds = 1;
   float A[1][4] = {{1, 0, 0, 0}};
   /* control: one pass, colour CLEAR, stencil CLEAR, A drawn under the same marking state */
   g_st = (struct st_state){.on = 1, .cmp_f = VK_COMPARE_OP_EQUAL, .cmp_b = VK_COMPARE_OP_EQUAL, .fail = VK_STENCIL_OP_KEEP,
                            .pass = VK_STENCIL_OP_INCREMENT_AND_CLAMP, .cmask = 0xff, .wmask = 0xff, .ref = 0};
   int ok = scene_create(&s, 1);
   uint32_t cov_ref = 0, cov_got = 0, px_ref = 0, px_got = 0;
   if (ok) ok = scene_draw(&s, 1, A, f);
   if (ok) { cov_ref = count_cov(&s); px_ref = px_at(&s, 128, 128); }
   scene_destroy(&s);
   /* the first scene's handles are dead: clear them, or a failed control skips scene_create() below and the second
    * scene_destroy() would free them again (and pass 2 would read a dangling s.mode) */
   memset(&s, 0, sizeof s);
   s.mode = MODE_TRI;
   /* pass 1 marks (EQUAL 0 -> INCREMENT), pass 2 LOADs and reads (EQUAL 1 -> KEEP, no write) */
   g_load = 1;
   g_nocolour_load = 1;
   g_st2 = (struct st_state){.on = 1, .cmp_f = VK_COMPARE_OP_EQUAL, .cmp_b = VK_COMPARE_OP_EQUAL, .fail = VK_STENCIL_OP_KEEP,
                             .pass = VK_STENCIL_OP_KEEP, .cmask = 0xff, .wmask = 0, .ref = 1};
   int have2 = 0;
   if (ok) ok = have2 = scene_create(&s, 1);
   g_load = 0;
   g_nocolour_load = 0;
   if (ok) ok = scene_draw(&s, 1, A, f);          /* pass 1: stencil CLEAR, A marks the samples it covers */
   s.second = 1;
   if (ok) ok = scene_draw(&s, 1, A, f);          /* pass 2: stencil LOAD, the mask must let exactly those samples through */
   s.second = 0;
   if (ok) { cov_got = count_cov(&s); px_got = px_at(&s, 128, 128); }
   g_st2 = (struct st_state){0};
   g_st = (struct st_state){0};
   g_msds = 0;
   g_msaa = 0;
   g_depfmt = save;
   if (ok) {
      if (g_fake) {
         printf("{\"test\":\"%s%s\",\"skipped\":\"fake backend\",\"ok\":true}\n", name, sfx);
      } else {
         CHECK(px_ref != 0, "%s%s: control centre 00000000 (test is blind)", name, sfx);
         ok = px_got == px_ref && cov_got == cov_ref;
         if (!ok)
            printf("{\"fail\":\"%s%s: multisampled stencil LOAD %s; px control %08x loaded %08x, cov control %u loaded %u\"}\n",
                   name, sfx, cov_got == 0 ? "restored no sample at all (every sample tested away)" :
                   cov_got < cov_ref ? "lost samples at the AA edges (one sample plane spread over all four?)" :
                   cov_got > cov_ref ? "over-restored (more samples passed than the control)" : "samples right, colour differs",
                   px_ref, px_got, cov_ref, cov_got);
         CHECK(ok, "%s%s: stencil-mask coverage %u vs control %u (px %08x vs %08x)", name, sfx, cov_got, cov_ref, px_got, px_ref);
         printf("{\"test\":\"%s%s\",\"cov\":%u,\"cov_control\":%u,\"px\":\"%08x\",\"ok\":%s}\n",
                name, sfx, cov_got, cov_ref, px_got, ok ? "true" : "false");
      }
   }
   if (have2)
      scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* Explicit, offscreen physical-pixel test for #360. Unlike the stencil-only
 * coverage check, this makes depth and stencil independently non-uniform at
 * the same pixel and probes all four samples (including individual identity).
 * Use the existing direct ICD loader, shader loader, and memory selection. */
#define DS_PIXEL_CASE "msaa_load_d24s8_pixels"
enum { DP_SIDE = 64, DP_STRIPE = 8, DP_SAMPLES = 4 };
enum dp_pass { DP_MARK, DP_LOAD, DP_CLEAR_DEPTH, DP_CLEAR_STENCIL, DP_PASS_COUNT };
enum dp_mode { DP_DEPTH, DP_STENCIL, DP_PROBE, DP_MODE_COUNT };
static const VkSampleMask dp_masks[] = {1, 2, 4, 8, 15};
static const uint8_t dp_depth[] = {0, 15, 1, 2, 4, 8, 7, 9};
static const uint8_t dp_stencil[] = {15, 0, 1, 2, 4, 8, 11, 6};

struct dp_image {
   VkImage image;
   VkImageView view;
   VkDeviceMemory memory;
   VkDeviceSize size;
   VkMemoryPropertyFlags flags;
};

struct dp_fixture {
   struct dp_image msaa, resolve, ds;
   VkShaderModule vs, fs;
   VkRenderPass pass[DP_PASS_COUNT];
   VkPipelineLayout layout;
   VkPipeline pipe[DP_MODE_COUNT][DP_SAMPLES + 1];
   VkFramebuffer fb;
   VkCommandPool pool;
   VkCommandBuffer cb;
   VkFence fence;
   void *mapping;
   VkSubresourceLayout linear;
};

static int
dp_image_create(struct dp_image *a, VkPhysicalDevice pd, PFN_vkGetPhysicalDeviceImageFormatProperties formats,
                VkFormat format, VkSampleCountFlagBits samples, VkImageTiling tiling,
                VkImageAspectFlags aspect)
{
   const VkImageUsageFlags usage = aspect == VK_IMAGE_ASPECT_COLOR_BIT
      ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   VkImageFormatProperties caps;
   CHECK(formats(pd, format, VK_IMAGE_TYPE_2D, tiling, usage, 0, &caps) == VK_SUCCESS &&
         (caps.sampleCounts & samples) && caps.maxExtent.width >= DP_SIDE && caps.maxExtent.height >= DP_SIDE &&
         caps.maxMipLevels && caps.maxArrayLayers,
         DS_PIXEL_CASE ": unsupported image format %d tiling %d samples %u", format, tiling, samples);
   VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = format, .extent = {DP_SIDE, DP_SIDE, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = samples, .tiling = tiling, .usage = usage, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
   CHECK(CreateImage(dev, &ci, NULL, &a->image) == VK_SUCCESS, "pixel image (format %d)", format);
   VkMemoryRequirements mr;
   GetImageMemoryRequirements(dev, a->image, &mr);
   int mt = memtype(mr.memoryTypeBits, tiling == VK_IMAGE_TILING_LINEAR ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : 0);
   CHECK(mt >= 0, "pixel image memory type (format %d)", format);
   a->flags = memprops.memoryTypes[mt].propertyFlags;
   a->size = mr.size;
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
   CHECK(AllocateMemory(dev, &ai, NULL, &a->memory) == VK_SUCCESS, "pixel image memory (format %d)", format);
   CHECK(BindImageMemory(dev, a->image, a->memory, 0) == VK_SUCCESS, "bind pixel image");
   VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = a->image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = {aspect, 0, 1, 0, 1}};
   CHECK(CreateImageView(dev, &vi, NULL, &a->view) == VK_SUCCESS, "pixel image view");
   return 1;
}

static int
dp_pipeline_create(struct dp_fixture *s, enum dp_mode mode, unsigned lane)
{
   const VkPipelineShaderStageCreateInfo shaders[] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
       .module = s->vs, .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
       .module = s->fs, .pName = "main"},
   };
   const VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   const VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   const VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .scissorCount = 1};
   const VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1};
   const VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_4_BIT, .pSampleMask = &dp_masks[lane]};
   const VkStencilOpState ss = {.failOp = VK_STENCIL_OP_KEEP, .depthFailOp = VK_STENCIL_OP_KEEP,
      .passOp = mode == DP_STENCIL ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,
      .compareOp = mode == DP_STENCIL ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL, .reference = 1,
      .compareMask = 0xff, .writeMask = mode == DP_STENCIL ? 0xff : 0};
   const VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = mode != DP_STENCIL, .depthWriteEnable = mode == DP_DEPTH,
      .depthCompareOp = mode == DP_PROBE ? VK_COMPARE_OP_GREATER : VK_COMPARE_OP_ALWAYS,
      .stencilTestEnable = mode != DP_DEPTH, .front = ss, .back = ss};
   const VkPipelineColorBlendAttachmentState blend = {.colorWriteMask = mode == DP_PROBE
      ? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT : 0};
   const VkPipelineColorBlendStateCreateInfo bc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &blend};
   const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   const VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = 2, .pDynamicStates = dyn};
   const VkGraphicsPipelineCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = shaders, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
      .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
      .pColorBlendState = &bc, .pDynamicState = &dy, .layout = s->layout, .renderPass = s->pass[DP_MARK]};
   CHECK(CreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &pc, NULL, &s->pipe[mode][lane]) == VK_SUCCESS,
         "pixel pipeline mode %d lane %u", mode, lane);
   return 1;
}

static int
dp_create(struct dp_fixture *s, VkPhysicalDevice pd, PFN_vkGetPhysicalDeviceImageFormatProperties formats)
{
   const VkFormat color = VK_FORMAT_R8G8B8A8_UNORM, depth = VK_FORMAT_D24_UNORM_S8_UINT;
   const VkImageAspectFlags ds_aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   if (!dp_image_create(&s->msaa, pd, formats, color, VK_SAMPLE_COUNT_4_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT) ||
       !dp_image_create(&s->resolve, pd, formats, color, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_LINEAR, VK_IMAGE_ASPECT_COLOR_BIT) ||
       !dp_image_create(&s->ds, pd, formats, depth, VK_SAMPLE_COUNT_4_BIT, VK_IMAGE_TILING_OPTIMAL, ds_aspects))
      return 0;
   VkImageSubresource sr = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
   GetImageSubresourceLayout(dev, s->resolve.image, &sr, &s->linear);
   const VkDeviceSize row = DP_SIDE * 4;
   CHECK(s->linear.rowPitch >= row && s->linear.offset <= s->resolve.size &&
         row <= s->resolve.size - s->linear.offset &&
         s->linear.rowPitch <= (s->resolve.size - s->linear.offset - row) / (DP_SIDE - 1) &&
         s->linear.rowPitch <= (SIZE_MAX - row) / (DP_SIDE - 1) &&
         s->linear.offset <= SIZE_MAX - ((DP_SIDE - 1) * s->linear.rowPitch + row),
         "pixel readback layout out of bounds");
   void *map = NULL;
   CHECK(MapMemory(dev, s->resolve.memory, 0, VK_WHOLE_SIZE, 0, &map) == VK_SUCCESS, "map pixel readback");
   s->mapping = map;

   /* Like the existing MSAA fixture: no deferred STORE+resolve for colour.
    * The four passes are compatible: only attachment ops/layouts differ. */
   VkAttachmentDescription a[] = {
      {.format = color, .samples = VK_SAMPLE_COUNT_4_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
       .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
       .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
       .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
      {.format = color, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
       .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
       .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
       .finalLayout = VK_IMAGE_LAYOUT_GENERAL},
      {.format = depth, .samples = VK_SAMPLE_COUNT_4_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
       .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
       .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
       .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL},
   };
   const VkAttachmentReference cr = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkAttachmentReference rr = {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkAttachmentReference dr = {2, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
      .pColorAttachments = &cr, .pResolveAttachments = &rr, .pDepthStencilAttachment = &dr};
   const VkRenderPassCreateInfo rc = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 3, .pAttachments = a, .subpassCount = 1, .pSubpasses = &sub};
   for (unsigned i = 0; i < DP_PASS_COUNT; i++) {
      if (i != DP_MARK) {
         a[2].initialLayout = a[2].finalLayout;
         a[2].loadOp = i == DP_CLEAR_DEPTH ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
         a[2].stencilLoadOp = i == DP_CLEAR_STENCIL ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
         a[2].storeOp = a[2].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      }
      CHECK(CreateRenderPass(dev, &rc, NULL, &s->pass[i]) == VK_SUCCESS, "pixel pass %u", i);
   }
   const VkImageView views[] = {s->msaa.view, s->resolve.view, s->ds.view};
   const VkFramebufferCreateInfo fc = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s->pass[DP_MARK],
      .attachmentCount = 3, .pAttachments = views, .width = DP_SIDE, .height = DP_SIDE, .layers = 1};
   CHECK(CreateFramebuffer(dev, &fc, NULL, &s->fb) == VK_SUCCESS, "pixel framebuffer");

   /* quad.vert generates a viewport-bounded quad at z=.5, independent of
    * the rasterizer's partial-scissor implementation. Viewport depth range
    * [0,.5] marks at .25, [0,1] probes at .5. solid.frag writes alpha=1. */
   s->vs = load_spv("quad.vert.spv");
   s->fs = load_spv("solid.frag.spv");
   CHECK(s->vs && s->fs, "pixel shaders");
   const VkPushConstantRange pc_range = {.stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .size = 16};
   const VkPipelineLayoutCreateInfo lc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1, .pPushConstantRanges = &pc_range};
   CHECK(CreatePipelineLayout(dev, &lc, NULL, &s->layout) == VK_SUCCESS, "pixel pipeline layout");
   for (enum dp_mode m = DP_DEPTH; m < DP_MODE_COUNT; m++)
      for (unsigned lane = 0; lane < DP_SAMPLES + (m == DP_PROBE ? 1u : 0u); lane++)
         if (!dp_pipeline_create(s, m, lane))
            return 0;

   const VkCommandPoolCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0};
   CHECK(CreateCommandPool(dev, &pc, NULL, &s->pool) == VK_SUCCESS, "pixel command pool");
   const VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   CHECK(AllocateCommandBuffers(dev, &ca, &s->cb) == VK_SUCCESS, "pixel command buffer");
   const VkFenceCreateInfo fc2 = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fc2, NULL, &s->fence) == VK_SUCCESS, "pixel fence");
   return 1;
}

static void
dp_destroy(struct dp_fixture *s)
{
   /* No pending submissions reach here. A wait failure exits the process. */
   if (s->fence) DestroyFence(dev, s->fence, NULL);
   if (s->pool) DestroyCommandPool(dev, s->pool, NULL);
   for (unsigned m = 0; m < DP_MODE_COUNT; m++)
      for (unsigned i = 0; i <= DP_SAMPLES; i++)
         if (s->pipe[m][i]) DestroyPipeline(dev, s->pipe[m][i], NULL);
   if (s->layout) DestroyPipelineLayout(dev, s->layout, NULL);
   if (s->vs) DestroyShaderModule(dev, s->vs, NULL);
   if (s->fs) DestroyShaderModule(dev, s->fs, NULL);
   if (s->fb) DestroyFramebuffer(dev, s->fb, NULL);
   for (unsigned i = 0; i < DP_PASS_COUNT; i++)
      if (s->pass[i]) DestroyRenderPass(dev, s->pass[i], NULL);
   if (s->mapping) UnmapMemory(dev, s->resolve.memory);
   const struct dp_image *images[] = {&s->msaa, &s->resolve, &s->ds};
   for (unsigned i = 0; i < 3; i++) {
      if (images[i]->view) DestroyImageView(dev, images[i]->view, NULL);
      if (images[i]->image) DestroyImage(dev, images[i]->image, NULL);
      if (images[i]->memory) FreeMemory(dev, images[i]->memory, NULL);
   }
}

static void
dp_begin(const struct dp_fixture *s, enum dp_pass pass)
{
   const VkClearValue clears[] = {{.color = {{0, 0, 0, 0}}}, {.color = {{0, 0, 0, 0}}},
      {.depthStencil = {1.0f, 0}}};
   const VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = s->pass[pass], .framebuffer = s->fb, .renderArea = {{0, 0}, {DP_SIDE, DP_SIDE}},
      .clearValueCount = 3, .pClearValues = clears};
   CmdBeginRenderPass(s->cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
   const VkRect2D sc = {{0, 0}, {DP_SIDE, DP_SIDE}};
   const float uv[4] = {1, 1, 0, 0};
   CmdSetScissor(s->cb, 0, 1, &sc);
   CmdPushConstants(s->cb, s->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof uv, uv);
}

static void
dp_mark(const struct dp_fixture *s)
{
   /* Integer geometry edges between pixels keep the pattern analytic while
    * avoiding llvmpipe 25.2's MSAA scissor-plane spill into adjacent pixels.
    * Both triangles use the same sample mask and share their diagonal. */
   for (unsigned i = 0; i < sizeof dp_depth; i++) {
      const VkViewport x = {i * DP_STRIPE, 0, DP_STRIPE, DP_SIDE, 0, .5f};
      const VkViewport y = {0, i * DP_STRIPE, DP_SIDE, DP_STRIPE, 0, .5f};
      for (unsigned q = 0; q < DP_SAMPLES; q++) {
         if (dp_depth[i] & dp_masks[q]) {
            CmdSetViewport(s->cb, 0, 1, &x);
            CmdBindPipeline(s->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipe[DP_DEPTH][q]);
            CmdDraw(s->cb, 6, 1, 0, 0);
         }
         if (dp_stencil[i] & dp_masks[q]) {
            CmdSetViewport(s->cb, 0, 1, &y);
            CmdBindPipeline(s->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipe[DP_STENCIL][q]);
            CmdDraw(s->cb, 6, 1, 0, 0);
         }
      }
   }
}

static void
dp_between_passes(const struct dp_fixture *s)
{
   const VkPipelineStageFlags2 fragtest = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
      VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
   const VkImageMemoryBarrier2 ds = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = fragtest, .srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .dstStageMask = fragtest,
      .dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = s->ds.image, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1}};
   /* The second pass discards the old color contents, but cannot race the
    * first pass's color writes/layout transitions on those same images. */
   const VkMemoryBarrier2 color = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
   const VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ds, .memoryBarrierCount = 1, .pMemoryBarriers = &color};
   CmdPipelineBarrier2(s->cb, &di);
}

static int
dp_render(struct dp_fixture *s, enum dp_pass pass, unsigned lane, uint8_t alpha[DP_SIDE * DP_SIDE])
{
   CHECK(ResetCommandPool(dev, s->pool, 0) == VK_SUCCESS, "reset pixel command pool");
   CHECK(ResetFences(dev, 1, &s->fence) == VK_SUCCESS, "reset pixel fence");
   const VkCommandBufferBeginInfo cb = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   CHECK(BeginCommandBuffer(s->cb, &cb) == VK_SUCCESS, "begin pixel commands");
   dp_begin(s, DP_MARK);
   dp_mark(s);
   if (pass != DP_MARK) {
      CmdEndRenderPass(s->cb);
      dp_between_passes(s);
      dp_begin(s, pass);
   }
   const VkViewport vp = {0, 0, DP_SIDE, DP_SIDE, 0, 1};
   CmdSetViewport(s->cb, 0, 1, &vp);
   CmdBindPipeline(s->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipe[DP_PROBE][lane]);
   CmdDraw(s->cb, 6, 1, 0, 0);
   CmdEndRenderPass(s->cb);
   /* Same color→host dependency as scene_draw's g_hostread: a fence by
    * itself doesn't make attachment writes visible through the mapping. */
   const VkMemoryBarrier2 hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
   const VkDependencyInfo hd = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &hb};
   CmdPipelineBarrier2(s->cb, &hd);
   CHECK(EndCommandBuffer(s->cb) == VK_SUCCESS, "end pixel commands");
   const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &s->cb};
   VkResult submit = QueueSubmit(queue, 1, &si, s->fence);
   VkResult wait = submit == VK_SUCCESS ? WaitForFences(dev, 1, &s->fence, VK_TRUE, 5000000000ull) : VK_NOT_READY;
   if (submit != VK_SUCCESS || wait != VK_SUCCESS) {
      /* Do not reach the legacy unbounded DeviceWaitIdle or destroy in-flight
       * objects. The isolated test process is disposable; a timeout is a fail. */
      printf("{\"test\":\"" DS_PIXEL_CASE "\",\"submit\":%d,\"wait\":%d,\"ok\":false}\n", submit, wait);
      fflush(stdout);
      _Exit(EXIT_FAILURE);
   }
   if (!(s->resolve.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
      const VkMappedMemoryRange r = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s->resolve.memory,
         .offset = 0, .size = VK_WHOLE_SIZE};
      CHECK(InvalidateMappedMemoryRanges(dev, 1, &r) == VK_SUCCESS, "invalidate pixel readback");
   }
   const uint8_t *base = (const uint8_t *)s->mapping + s->linear.offset;
   for (unsigned y = 0; y < DP_SIDE; y++)
      for (unsigned x = 0; x < DP_SIDE; x++)
         alpha[y * DP_SIDE + x] = base[y * s->linear.rowPitch + 4 * x + 3];
   return 1;
}

static unsigned
dp_compare(const uint8_t *got, const uint8_t *ref, unsigned mask, int diagnose)
{
   unsigned mismatches = 0, populated = 0;
   for (unsigned y = 0; y < DP_SIDE; y++) {
      for (unsigned x = 0; x < DP_SIDE; x++) {
         const unsigned bits = dp_depth[x / DP_STRIPE] & dp_stencil[y / DP_STRIPE] & mask;
         const unsigned n = (bits & 1) + ((bits >> 1) & 1) + ((bits >> 2) & 1) + ((bits >> 3) & 1);
         const int expected = (255 * n + 2) / 4, tol = n > 0 && n < 4;
         const unsigned i = y * DP_SIDE + x;
         populated += got[i] != 0;
         if (abs((int)got[i] - expected) <= tol && (!ref || got[i] == ref[i])) continue;
         if (!mismatches && diagnose)
            printf("{\"test\":\"" DS_PIXEL_CASE "\",\"mask\":%u,\"x\":%u,\"y\":%u,\"want\":%d,\"tolerance\":%d,"
                   "\"got\":%u,\"reference\":%d,\"ok\":false}\n",
                   mask, x, y, expected, tol, got[i], ref ? (int)ref[i] : -1);
         mismatches++;
      }
   }
   if (diagnose && mismatches)
      printf("{\"pixel_mismatches\":%u,\"mask\":%u,\"nonzero\":%u}\n", mismatches, mask, populated);
   return mismatches;
}

static int
test_d24s8_pixels(VkPhysicalDevice pd, PFN_vkGetPhysicalDeviceImageFormatProperties formats)
{
   if (g_fake) {
      printf("{\"test\":\"" DS_PIXEL_CASE "\",\"skipped\":\"fake backend\",\"pixels\":0,\"ok\":true}\n");
      return 1;
   }
   CHECK(formats, DS_PIXEL_CASE ": missing vkGetPhysicalDeviceImageFormatProperties");
   struct dp_fixture s = {0};
   uint8_t ref[DP_SIDE * DP_SIDE], got[DP_SIDE * DP_SIDE];
   const unsigned nonzero[] = {768, 768, 576, 576, 1920};
   unsigned compared = 0;
   int ok = dp_create(&s, pd, formats);
   for (unsigned lane = 0; ok && lane <= DP_SAMPLES; lane++) {
      const unsigned mask = dp_masks[lane];
      ok = dp_render(&s, DP_MARK, lane, ref) && dp_render(&s, DP_LOAD, lane, got);
      if (!ok) break;
      unsigned nr = 0, ng = 0;
      for (unsigned i = 0; i < sizeof ref; i++) {
         nr += ref[i] != 0;
         ng += got[i] != 0;
      }
      const unsigned rdiff = dp_compare(ref, NULL, mask, 1), gdiff = dp_compare(got, ref, mask, 1);
      ok = !rdiff && !gdiff && nr == nonzero[lane] && ng == nonzero[lane];
      printf("{\"pixel_mask\":%u,\"nonzero_reference\":%u,\"nonzero_load\":%u,\"expected_nonzero\":%u,\"ok\":%s}\n",
             mask, nr, ng, nonzero[lane], ok ? "true" : "false");
      if (ok) compared += DP_SIDE * DP_SIDE;
   }
   const unsigned total = (DP_SAMPLES + 1) * DP_SIDE * DP_SIDE;
   unsigned controls = 0;
   for (enum dp_pass pass = DP_CLEAR_DEPTH; ok && pass <= DP_CLEAR_STENCIL; pass++) {
      ok = dp_render(&s, pass, DP_SAMPLES, got);
      if (!ok) break;
      unsigned nonblack = 0;
      for (unsigned i = 0; i < sizeof got; i++)
         nonblack += got[i] != 0;
      /* Clear only ONE aspect while keeping the other LOAD: either alone
       * should turn the full probe black and be rejected by our main oracle. */
      const unsigned rejected = dp_compare(got, NULL, 15, 0);
      ok = !nonblack && rejected == nonzero[DP_SAMPLES];
      printf("{\"pixel_control\":\"%s\",\"nonzero\":%u,\"rejected\":%u,\"ok\":%s}\n",
             pass == DP_CLEAR_DEPTH ? "clear_depth" : "clear_stencil", nonblack, rejected, ok ? "true" : "false");
      controls += ok;
   }
   ok = ok && compared == total && controls == 2;
   printf("{\"test\":\"" DS_PIXEL_CASE "\",\"pixels\":%u,\"controls\":%u,\"row_pitch\":%llu,\"memory_flags\":%u,\"ok\":%s}\n",
          compared, controls, (unsigned long long)s.linear.rowPitch, s.resolve.flags, ok ? "true" : "false");
   dp_destroy(&s);
   return ok;
}

static int
test_two(int depth)
{
   struct scene s = {.mode = MODE_TRI};   /* scene_create() takes s->mode as an input */
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, depth)) return 0;
   int ok;
   if (!depth) {
      /* two touching, non-overlapping triangles (offsets -0.5 / +0.5 in NDC) */
      float rot[2][4] = {{1, 0, -.5f, 0}, {1, 0, .5f, 0}};
      if (!scene_draw(&s, 2, rot, f)) return 0;
      ok = report("two", &s, 16384.0, 1.5, 0);
   } else {
      /* same z, LESS test: the second (180 degree flipped, overlapping) draw is rejected where it
       * overlaps the first, but equal depth fails LESS everywhere it overlaps; it still shows
       * outside. Union area of triangle and its point reflection = 8192 + (8192 - overlap). */
      float rot[2][4] = {{1, 0, 0, 0}, {-1, 0, 0, 0}};
      if (!scene_draw(&s, 2, rot, f)) return 0;
      /* overlap of the triangle with its reflection through the centre of the bounding point (0,0):
       * computed numerically below on the host. */
      double ov = 0;
      {
         /* A=(-.5,-.5),(.5,-.5),(0,.5); B = -A. count px centres inside both */
         for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
               double px = (x + .5) / W * 2 - 1, py = (y + .5) / H * 2 - 1;
               int inA = py >= -.5 && py <= .5 && fabs(px) <= (py + .5) * .5;
               int inB = py >= -.5 && py <= .5 && fabs(px) <= (.5 - py) * .5;
               ov += inA && inB;
            }
      }
      /* with LESS and equal z, B appears only outside A; without depth it overwrites: same union.
       * Distinguish by colour: B's vertex colours differ from A at shared pixels, so compare the
       * centre pixel against what A alone would give (A wins when depth rejects B). */
      ok = report(g_depfmt == VK_FORMAT_D16_UNORM ? "depth16" : g_depfmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? "depth32s8" : "depth", &s, 16384.0 - ov, 2.5, 0);
      if (ok && !g_fake) {
         const uint8_t *p = s.px + 128 * s.pitch + 128 * 4; /* inside both */
         /* B centre colour is mix with bottom-left... just require non-zero and report it */
         printf("{\"test\":\"depth_centre\",\"rgba\":[%u,%u,%u,%u],\"overlap_px\":%.0f}\n", p[0], p[1], p[2], p[3], ov);
      }
   }
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* mode cases: expected coverage in px, tolerance %, optional centre/corner probes */
/* MSAA (MALI_EXPERIMENTAL_MSAA=1): the triangle is rendered into a 4-sample image and resolved (hardware Average writeback) into col.
 * Pixel checks on the resolved image: the interior keeps the colour, edge pixels have coverage 1/4..3/4 (alpha ~64/128/191), and
 * the coverage-weighted area is the triangle area. mode 2 additionally enables sampleRateShading (minSampleShading 1.0). */
static int
test_msaa(const char *name, int mode)
{
   /* Gate on the driver's advertised sample counts (g_fbcounts comes from the limits the driver reports, so
    * MALI_EXPERIMENTAL_MSAA=0 shows up here as "no 4x"), never on the env var: an env gate skips the test on a
    * driver that does advertise 4x, which is exactly the mistake that hid this case. */
   if (!(g_fbcounts & VK_SAMPLE_COUNT_4_BIT) || (mode == 2 && !g_feat.sampleRateShading)) {
      printf("{\"test\":\"%s\",\"skipped\":\"4x MSAA%s not advertised by the driver\",\"ok\":true}\n", name,
             mode == 2 ? " / sampleRateShading" : "");
      return 1;
   }
   g_msaa = mode;
   struct scene s = {.mode = MODE_TRI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   int made = scene_create(&s, 0);
   g_msaa = 0;
   if (!made) return 0;
   float rot[1][4] = {{ID[0], ID[1], ID[2], ID[3]}};
   if (!scene_draw(&s, 1, rot, f)) return 0;
   int ok = 1;
   if (!g_fake) {
      double wsum = 0;
      unsigned partial = 0, quarter = 0;
      for (int y = 0; y < H; y++)
         for (int x = 0; x < W; x++) {
            unsigned a = s.px[y * s.pitch + x * 4 + 3];
            wsum += a / 255.0;
            if (a > 0 && a < 255) {
               partial++;
               int k = (int)(a * 4 / 255.0 + 0.5);
               if (abs((int)a - k * 255 / 4) <= 10) quarter++;
            }
         }
      double err = fabs(wsum - 8192.0) / 8192.0 * 100.0;
      CHECK(err <= 1.5, "%s coverage-weighted area %.0f expected 8192 (%.2f%%)", name, wsum, err);
      const uint8_t *p = s.px + 106 * s.pitch + 128 * 4;   /* centroid: ~equal thirds */
      CHECK(abs(p[0] - 85) < 12 && abs(p[1] - 85) < 12 && abs(p[2] - 85) < 12 && p[3] == 255, "%s interior %u,%u,%u,%u", name, p[0], p[1], p[2], p[3]);
      CHECK(partial > 100, "%s only %u edge pixels with partial alpha (resolve did not average samples)", name, partial);
      CHECK(quarter * 10 >= partial * 9, "%s edge alpha not in quarter steps: %u/%u", name, quarter, partial);
      const uint8_t *o = s.px + 8 * s.pitch + 8 * 4;   /* outside: cleared transparent */
      CHECK(o[3] == 0, "%s outside pixel alpha %u", name, o[3]);
      printf("{\"test\":\"%s\",\"area\":%.0f,\"edge_px\":%u,\"quarter_px\":%u,\"ok\":true}\n", name, wsum, partial, quarter);
   } else {
      printf("{\"test\":\"%s\",\"skipped\":\"fake backend\",\"ok\":true}\n", name);
   }
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

static int
test_mode(const char *name, int mode, double expect, double tol)
{
   struct scene s = {.mode = MODE_TRI};   /* scene_create() takes s->mode as an input */
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, g_clearzs)) return 0;
   s.mode = mode;
   float rot[1][4] = {{1, 0, 0, 0}};
   int ok = 1;
   for (int i = 0; ok && i < g_loop; i++) {
      if (!scene_draw(&s, 1, rot, f)) return 0;
      if (!g_fake) {
         if (mode == MODE_CLEARATT) {
            /* blue background where the triangle is not: alpha 255 everywhere */
            uint32_t a = 0;
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) a += s.px[y * s.pitch + x * 4 + 3] == 255;
            CHECK(a == W * H, "clearattachments: %u opaque px", a);
            const uint8_t *c = s.px + 8 * s.pitch + 8 * 4;
            CHECK(c[2] == 255 && c[0] == 0 && c[1] == 0, "corner %u,%u,%u", c[0], c[1], c[2]);
            const uint8_t *t = s.px + 128 * s.pitch + 128 * 4;   /* triangle interior wins over the clear */
            CHECK(t[2] < 250 || t[0] > 5 || t[1] > 5, "triangle not drawn over clear");
         } else if (mode == MODE_CLEARQUAD) {
            /* the rect [100,160)^2 is exactly the clear colour (the triangle's pixels inside it are overwritten); nothing outside it is */
            uint32_t in = 0, out_blue = 0, out_cov = 0;
            for (int y = 0; y < H; y++)
               for (int x = 0; x < W; x++) {
                  const uint8_t *c = s.px + y * s.pitch + x * 4;
                  int blue = c[0] == 0 && c[1] == 0 && c[2] == 255 && c[3] == 255;
                  if (x >= 100 && x < 160 && y >= 100 && y < 160) in += blue;
                  else out_blue += blue, out_cov += c[3] != 0;
               }
            CHECK(in == 60 * 60, "clear quad: %u of 3600 px in the rect are the clear colour", in);
            CHECK(out_blue == 0, "clear quad leaked %u px outside the scissor", out_blue);
            CHECK(out_cov > 0, "triangle outside the rect vanished");
         } else {
            uint32_t cov = count_cov(&s);
            double err = fabs((double)cov - expect) / expect * 100.0;
            CHECK(err <= tol, "%s iteration %d coverage %u expect %.0f (%.2f%%)", name, i, cov, expect, err);
            if (mode == MODE_SCISSOR || mode == MODE_VPORT || mode == MODE_MVP) {   /* nothing right of the half line */
               uint32_t right = 0;
               for (int y = 0; y < H; y++) for (int x = W / 2; x < W; x++) right += s.px[y * s.pitch + x * 4 + 3] != 0;
               CHECK(right == 0, "%u px right of the half line", right);
            }
         }
      }
   }
   if (!g_fake)
      printf("{\"test\":\"%s\",\"n\":%d,\"expect\":%.0f,\"ok\":true}\n", name, g_loop, expect);
   else
      printf("{\"test\":\"%s\",\"skipped\":\"fake backend\",\"ok\":true}\n", name);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}


/* The in-flight frame list (mali_queue.c: struct mali_hwctx.fl[MALI_MAX_INFLIGHT] = 3, appended at hw_submit_multi)
 * is bounded by hw_job_begin's retire(max-1), which assumes ONE submission per command buffer. mali_cmd_submit does
 * not hold that: it submits the frames accumulated so far whenever an indirect draw arrives (the args are read on the
 * CPU, mali_cmd.c:1613-1627) and then the tail, so a command buffer with five frames whose second, third, fourth and
 * fifth draws are indirect appends five entries. On main the append h->fl[h->nfl] ran past fl[3] into nfl/cur_start
 * (mali_queue.c:414): ASan reports the heap-buffer-overflow, without it nfl becomes the retire-counter value and the
 * next retire memmoves a wild length. Nothing may be dropped either: an entry is the arena range a submission still
 * reads, so the fix retires (or grows), it never skips the append. */
static int
test_fl_bound(void)
{
   struct scene s = {.mode = MODE_MDI};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, 0)) return 0;
   s.mode = MODE_MDI;
   VkCommandBuffer cb;
   VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s.pool,
                                     .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   CHECK(AllocateCommandBuffers(dev, &ai, &cb) == VK_SUCCESS, "alloc cb");
   CHECK(BeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
           .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}) == VK_SUCCESS, "begin");
   for (int k = 0; k < 5; k++) {   /* five render passes = five frames = (four flushes + tail) submissions */
      if (k) {
         /* every pass writes the same colour attachment and the pass's own incoming dependency is TOP_OF_PIPE, which does
          * not order a write-after-write: make the previous pass's writes available/visible to this one */
         VkImageMemoryBarrier waw = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                     .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                     .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                     .oldLayout = s.rp == VK_NULL_HANDLE ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .image = s.col, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
         CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            0, 0, NULL, 0, NULL, 1, &waw);
      }
      VkClearValue cv[2] = {{.color = {{0, 0, 0, 0}}}, {.depthStencil = {1.0f, 0}}};
      VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s.rp, .framebuffer = s.fb,
                                  .renderArea = {{0, 0}, {W, H}}, .clearValueCount = s.depth ? 2 : 1, .pClearValues = cv};
      CmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
      CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipe);
      CmdSetViewport(cb, 0, 1, &(VkViewport){0, 0, W, H, 0.0f, 1.0f});
      CmdSetScissor(cb, 0, 1, &(VkRect2D){{0, 0}, {W, H}});
      VkBuffer vbs[2] = {s.vb[0], s.vb[1]};
      VkDeviceSize offs[2] = {0, 0};
      CmdBindVertexBuffers(cb, 0, 2, vbs, offs);
      CmdBindIndexBuffer(cb, s.ib, 16, VK_INDEX_TYPE_UINT32);
      CmdDrawIndexedIndirect(cb, s.ib, 64, 2, 20);   /* every frame is the drain point, so all four flushes happen */
      CmdEndRenderPass(cb);
   }
   CHECK(EndCommandBuffer(cb) == VK_SUCCESS, "end");
   VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   VkResult r = QueueSubmit(queue, 1, &si, f);
   CHECK(r == VK_SUCCESS, "submit = %d", r);
   CHECK(WaitForFences(dev, 1, &f, VK_TRUE, 20000000000ull) == VK_SUCCESS, "wait");
   ResetFences(dev, 1, &f);
   if (!g_fake)
      printf("{\"test\":\"fl_bound\",\"frames\":5,\"submissions\":5,\"ok\":true}\n");
   else
      printf("{\"test\":\"fl_bound\",\"submissions\":5,\"skipped\":\"buffer contents: fake backend\",\"ok\":true}\n");
   FreeCommandBuffers(dev, s.pool, 1, &cb);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return 1;
}

/* fillModeNonSolid: polygonMode LINE / POINT. Filled coverage of the quad modes is 16384 (idx) / 8192 (triangle); LINE must leave the
 * interior empty and cover only the edges (lo..hi pixels, triangle perimeter ~ 440 + diagonal for the quad), POINT only the vertices. */
static int
test_poly(const char *name, int mode, int poly, uint32_t lo, uint32_t hi, int cx, int cy)
{
   struct scene s = {.mode = mode};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   if (g_fake) { printf("{\"test\":\"%s\",\"skipped\":\"fake backend\",\"ok\":true}\n", name); return 1; }
   if (!g_feat.fillModeNonSolid) { printf("{\"test\":\"%s\",\"skipped\":\"fillModeNonSolid not advertised\",\"ok\":true}\n", name); return 1; }
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   memset(&g_fx, 0, sizeof g_fx);
   g_fx.poly = poly;
   if (!scene_create(&s, 0)) return 0;
   s.mode = mode;
   float rot[1][4] = {{1, 0, 0, 0}};
   int ok = scene_draw(&s, 1, rot, f);
   uint32_t cov = ok ? count_cov(&s) : 0;
   const uint8_t *c = s.px + cy * s.pitch + cx * 4;
   int good = ok && cov >= lo && cov <= hi && c[3] == 0;
   if (!good) { printf("{\"fail\":\"%s: coverage %u expected %u..%u, interior alpha %u (want 0)\"}\n", name, cov, lo, hi, c[3]); g_fail++; }
   else printf("{\"test\":\"%s\",\"cov\":%u,\"ok\":true}\n", name, cov);
   memset(&g_fx, 0, sizeof g_fx);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return good;
}

/* VK_EXT_extended_dynamic_state3 polygonMode: same scenes as test_poly, but the pipeline is created FILL with POLYGON_MODE_EXT dynamic and the mode
 * comes from vkCmdSetPolygonModeEXT. On the fake backend nothing renders: the draw must still build and its decoded stream (golden) differs from FILL. */
static int
test_poly_dyn(const char *name, int mode, int poly, uint32_t lo, uint32_t hi, int cx, int cy)
{
   struct scene s = {.mode = mode};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   if (!g_have_eds3) { printf("{\"test\":\"%s\",\"skipped\":\"extendedDynamicState3PolygonMode not advertised\",\"ok\":true}\n", name); return 1; }
   if (!g_feat.fillModeNonSolid) { printf("{\"test\":\"%s\",\"skipped\":\"fillModeNonSolid not advertised\",\"ok\":true}\n", name); return 1; }
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   memset(&g_fx, 0, sizeof g_fx);
   g_fx.poly = poly;
   g_fx.dynpoly = 1;
   if (!scene_create(&s, 0)) return 0;
   s.mode = mode;
   float rot[1][4] = {{1, 0, 0, 0}};
   int ok = scene_draw(&s, 1, rot, f);
   int good = ok;
   if (ok && !g_fake) {
      uint32_t cov = count_cov(&s);
      const uint8_t *c = s.px + cy * s.pitch + cx * 4;
      good = cov >= lo && cov <= hi && c[3] == 0;
      if (!good) { printf("{\"fail\":\"%s: coverage %u expected %u..%u, interior alpha %u (want 0)\"}\n", name, cov, lo, hi, c[3]); g_fail++; }
      else printf("{\"test\":\"%s\",\"cov\":%u,\"ok\":true}\n", name, cov);
   } else if (ok)
      printf("{\"test\":\"%s\",\"ok\":true,\"skipped\":\"pixels: fake backend\"}\n", name);
   memset(&g_fx, 0, sizeof g_fx);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return good;
}

/* R4: fixed-function state. Triangle (-.5,-.5) (.5,-.5) (0,.5) in Vulkan y-down NDC is clockwise on screen. */
enum { EXP_COV, EXP_SAME, EXP_DOUBLE, EXP_HALF, EXP_ZERO, EXP_ADDSQ, EXP_RONLY, EXP_X15, EXP_ONES, EXP_NOT, EXP_XOR, EXP_INV };
struct fxcase {
   const char *name;
   int depth, n;                  /* depth attachment, draws */
   float z[2];
   int exp;
   double cov;                    /* EXP_COV: expected pixels */
   int need;                      /* 1 = depthClamp, 2 = depthBiasClamp feature needed */
   void (*set)(void);
};

static void s_none(void) {}
static void s_back_cw(void) { g_fx.cull = VK_CULL_MODE_BACK_BIT; g_fx.cw = 1; }
static void s_back_ccw(void) { g_fx.cull = VK_CULL_MODE_BACK_BIT; }
static void s_front_cw(void) { g_fx.cull = VK_CULL_MODE_FRONT_BIT; g_fx.cw = 1; }
static void s_front_ccw(void) { g_fx.cull = VK_CULL_MODE_FRONT_BIT; }
static void s_dyn_back_ccw(void) { s_back_ccw(); g_fx.dyn = 1; }
static void s_dyn_front_ccw(void) { s_front_ccw(); g_fx.dyn = 1; }
static void blend(VkBlendFactor sf, VkBlendFactor df, VkBlendOp op) { g_fx.blend = 1; g_fx.sf = sf; g_fx.df = df; g_fx.op = op; }
static void s_add11(void) { blend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD); }
static void s_rsub11(void) { blend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_REVERSE_SUBTRACT); }
static void s_const_half(void) { blend(VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD); g_fx.bc[0] = g_fx.bc[1] = g_fx.bc[2] = g_fx.bc[3] = 0.5f; }
static void s_dyn_const_half(void) { s_const_half(); g_fx.dyn = 1; }
static void s_one_dst(void) { blend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_OP_ADD); }
static void s_one_src(void) { blend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_OP_ADD); }
static void s_dst_src(void) { blend(VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_OP_ADD); }
/* dualSrcBlend: dual.frag writes o0 = varying colour, o1 = (0.5, 0.5, 0.5, 0.5) */
static void s_d_src1c(void) { g_fx.dual = 1; blend(VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD); }
static void s_d_inv_src1a(void) { g_fx.dual = 1; blend(VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD); }
static void s_d_one_src1c(void) { g_fx.dual = 1; blend(VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_OP_ADD); }
/* logicOp (static logicOpEnable, colour logic op in the blend shader): the framebuffer is cleared to 0 before the draw (destination = 51,102,153,204) */
static void s_lop_clear(void) { g_fx.logic = 1 + VK_LOGIC_OP_CLEAR; }
static void s_lop_set(void) { g_fx.logic = 1 + VK_LOGIC_OP_SET; }
static void s_lop_copy(void) { g_fx.logic = 1 + VK_LOGIC_OP_COPY; }
static void s_lop_copy_inv(void) { g_fx.logic = 1 + VK_LOGIC_OP_COPY_INVERTED; }
static void s_lop_xor(void) { g_fx.logic = 1 + VK_LOGIC_OP_XOR; }   /* src ^ dst */
static void s_lop_invert(void) { g_fx.logic = 1 + VK_LOGIC_OP_INVERT; }   /* ~dst */
static void s_mask_r(void) { g_fx.wmask = 1; }
static void s_src_alpha(void) { blend(VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD); }
static void s_bias_off(void) { g_fx.bias = 1; }   /* bias enabled, factors 0: z = 1.0 fails LESS against the 1.0 clear */
static void s_bias_on(void) { g_fx.bias = 1; g_fx.bias_c = -1e5f; }
static void s_dyn_bias(void) { s_bias_on(); g_fx.dyn = 1; }
static void s_clamp(void) { g_fx.clamp = 1; }
static void s_clamp_noclip(void) { g_fx.clamp = 1; g_fx.dclip = 1; }   /* clamp + depthClipEnable FALSE: same as plain clamp */
static void s_clamp_clip(void) { g_fx.clamp = 1; g_fx.dclip = 2; }     /* clamp + depthClipEnable TRUE: z 1.5 is clipped */
static void s_bias_pos(void) { g_fx.bias = 1; g_fx.bias_c = 1e7f; }   /* z 0.5 + huge bias: fails LESS against the 1.0 clear */
static void s_bias_pos_clamp(void) { s_bias_pos(); g_fx.bias_clamp = 0.25f; }   /* clamped to +0.25: z 0.75 passes */
static void s_bias_neg_clamp(void) { g_fx.bias = 1; g_fx.bias_c = -1e7f; g_fx.bias_clamp = -0.25f; }   /* z 1.0 - 0.25 passes */
static void s_dyn_bias_pos_clamp(void) { s_bias_pos_clamp(); g_fx.dyn = 1; }

static const struct fxcase g_fxcases[] = {
   {"fx_cull_none", 0, 1, {0.5f}, EXP_COV, 8192, 0, s_none},
   {"fx_cull_back_cw", 0, 1, {0.5f}, EXP_COV, 8192, 0, s_back_cw},
   {"fx_cull_back_ccw", 0, 1, {0.5f}, EXP_COV, 0, 0, s_back_ccw},
   {"fx_cull_front_cw", 0, 1, {0.5f}, EXP_COV, 0, 0, s_front_cw},
   {"fx_cull_front_ccw", 0, 1, {0.5f}, EXP_COV, 8192, 0, s_front_ccw},
   {"fx_dyn_cull_back_ccw", 0, 1, {0.5f}, EXP_COV, 0, 0, s_dyn_back_ccw},
   {"fx_dyn_cull_front_ccw", 0, 1, {0.5f}, EXP_COV, 8192, 0, s_dyn_front_ccw},
   {"fx_blend_add11", 0, 2, {0.5f, 0.5f}, EXP_DOUBLE, 0, 0, s_add11},
   {"fx_blend_rsub11", 0, 2, {0.5f, 0.5f}, EXP_ZERO, 0, 0, s_rsub11},
   {"fx_blend_const", 0, 1, {0.5f}, EXP_HALF, 0, 0, s_const_half},
   {"fx_dyn_blend_const", 0, 1, {0.5f}, EXP_HALF, 0, 0, s_dyn_const_half},
   {"fx_blend_one_dstcolor", 0, 2, {0.5f, 0.5f}, EXP_ADDSQ, 0, 0, s_one_dst},
   {"fx_blend_one_srccolor", 0, 2, {0.5f, 0.5f}, EXP_ADDSQ, 0, 0, s_one_src},
   {"fx_blend_2srcdst", 0, 2, {0.5f, 0.5f}, EXP_ZERO, 0, 0, s_dst_src},
   {"fx_blend_srcalpha", 0, 2, {0.5f, 0.5f}, EXP_SAME, 0, 0, s_src_alpha},
   {"fx_logic_clear", 0, 1, {0.5f}, EXP_ZERO, 0, 8, s_lop_clear},
   {"fx_logic_set", 0, 1, {0.5f}, EXP_ONES, 0, 8, s_lop_set},
   {"fx_logic_copy", 0, 1, {0.5f}, EXP_SAME, 0, 8, s_lop_copy},
   {"fx_logic_copy_inv", 0, 1, {0.5f}, EXP_NOT, 0, 8, s_lop_copy_inv},
   {"fx_logic_xor", 0, 1, {0.5f}, EXP_XOR, 0, 8, s_lop_xor},
   {"fx_logic_invert", 0, 1, {0.5f}, EXP_INV, 0, 8, s_lop_invert},
   {"fx_dual_src1_color", 0, 1, {0.5f}, EXP_HALF, 0, 4, s_d_src1c},
   {"fx_dual_inv_src1_alpha", 0, 1, {0.5f}, EXP_HALF, 0, 4, s_d_inv_src1a},
   {"fx_dual_one_src1_color", 0, 2, {0.5f, 0.5f}, EXP_X15, 0, 4, s_d_one_src1c},
   {"fx_write_mask_r", 0, 1, {0.5f}, EXP_RONLY, 0, 0, s_mask_r},
   {"fx_bias_off", 1, 1, {1.0f}, EXP_COV, 0, 0, s_bias_off},
   {"fx_bias_on", 1, 1, {1.0f}, EXP_COV, 8192, 0, s_bias_on},
   {"fx_dyn_bias", 1, 1, {1.0f}, EXP_COV, 8192, 0, s_dyn_bias},
   {"fx_bias_pos_noclamp", 1, 1, {0.5f}, EXP_COV, 0, 0, s_bias_pos},
   {"fx_bias_pos_clamp", 1, 1, {0.5f}, EXP_COV, 8192, 2, s_bias_pos_clamp},
   {"fx_bias_neg_clamp", 1, 1, {1.0f}, EXP_COV, 8192, 2, s_bias_neg_clamp},
   {"fx_dyn_bias_pos_clamp", 1, 1, {0.5f}, EXP_COV, 8192, 2, s_dyn_bias_pos_clamp},
   {"fx_clip_off_range", 0, 1, {1.5f}, EXP_COV, 0, 0, s_none},
   {"fx_depth_clamp", 0, 1, {1.5f}, EXP_COV, 8192, 1, s_clamp},
   {"fx_dclip_clamp_noclip", 0, 1, {1.5f}, EXP_COV, 8192, 5, s_clamp_noclip},   /* needs VK_EXT_depth_clip_enable */
   {"fx_dclip_clamp_clip", 0, 1, {1.5f}, EXP_COV, 0, 5, s_clamp_clip},
};

static int
fx_run(const struct fxcase *c, uint8_t px[4], uint32_t *cov)
{
   struct scene s;
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   memset(&g_fx, 0, sizeof g_fx);
   g_fx.on = 1;
   g_fx.wmask = 0xf;
   c->set();
   memset(&s, 0, sizeof s);
   s.mode = MODE_TRI;
   if (!scene_create(&s, c->depth)) return 0;
   float rot[2][4] = {{1, 0, 0, c->z[0]}, {1, 0, 0, c->z[1]}};
   int ok = scene_draw(&s, c->n, rot, f);
   if (ok) {
      *cov = count_cov(&s);
      memcpy(px, s.px + 106 * s.pitch + 128 * 4, 4);
   }
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   memset(&g_fx, 0, sizeof g_fx);
   return ok;
}

static int
test_fx(void)
{
   int ok = 1;
   struct fxcase ref = {"ref", 0, 1, {0.5f}, EXP_SAME, 0, 0, s_none};
   uint8_t p[4] = {0}, q[4];
   uint32_t cov = 0;
   if (g_fake) {   /* the fake backend renders nothing, but every fx pipeline (shader + blend compile, per GPU class) must still build */
      for (unsigned i = 0; i < sizeof g_fxcases / sizeof *g_fxcases; i++) {
         const struct fxcase *c = &g_fxcases[i];
         struct scene s;
         if (g_only && strcmp(g_only, "fx") && strcmp(g_only, c->name)) continue;
         memset(&g_fx, 0, sizeof g_fx);
         g_fx.on = 1;
         g_fx.wmask = 0xf;
         c->set();
         memset(&s, 0, sizeof s);
         s.mode = MODE_TRI;
         printf("{\"test\":\"%s\",\"pipeline\":\"%s\"}\n", c->name, "creating");
         if (!scene_create(&s, c->depth)) return 0;
         scene_destroy(&s);
         memset(&g_fx, 0, sizeof g_fx);
      }
      printf("{\"test\":\"fx\",\"skipped\":\"fake backend: pipelines only\",\"ok\":true}\n");
      return 1;
   }
   if (!fx_run(&ref, p, &cov)) return 0;
   CHECK(abs(p[0] - 85) < 12 && p[3] == 255, "fx reference pixel %u,%u,%u,%u", p[0], p[1], p[2], p[3]);
   for (unsigned i = 0; ok && i < sizeof g_fxcases / sizeof *g_fxcases; i++) {
      const struct fxcase *c = &g_fxcases[i];
      if (g_only && strcmp(g_only, "fx") && strcmp(g_only, c->name)) continue;
      if ((c->need & 1) && !g_feat.depthClamp) { printf("{\"test\":\"%s\",\"skipped\":\"depthClamp not advertised\",\"ok\":true}\n", c->name); continue; }
      if ((c->need & 4) && !g_have_dclip) { printf("{\"test\":\"%s\",\"skipped\":\"VK_EXT_depth_clip_enable not advertised\",\"ok\":true}\n", c->name); continue; }
      if ((c->need & 8) && !g_feat.logicOp) { printf("{\"test\":\"%s\",\"skipped\":\"logicOp not advertised\",\"ok\":true}\n", c->name); continue; }
      if ((c->need & 2) && !g_feat.depthBiasClamp) { printf("{\"test\":\"%s\",\"skipped\":\"depthBiasClamp not advertised\",\"ok\":true}\n", c->name); continue; }
      if ((c->need & 4) && !g_feat.dualSrcBlend) { printf("{\"test\":\"%s\",\"skipped\":\"dualSrcBlend not advertised\",\"ok\":true}\n", c->name); continue; }
      if (!fx_run(c, q, &cov)) return 0;
      int good = 1;
      int e[4] = {p[0], p[1], p[2], p[3]};
      switch (c->exp) {
      case EXP_COV: good = fabs((double)cov - c->cov) <= c->cov * 0.02 + 8; break;
      case EXP_SAME: e[3] = 255; break;
      case EXP_DOUBLE: for (int k = 0; k < 3; k++) e[k] = e[k] * 2 > 255 ? 255 : e[k] * 2; e[3] = 255; break;
      case EXP_HALF: for (int k = 0; k < 3; k++) e[k] /= 2; e[3] = 127; break;
      case EXP_ZERO: e[0] = e[1] = e[2] = e[3] = 0; break;
      case EXP_ADDSQ: for (int k = 0; k < 3; k++) e[k] = e[k] + e[k] * e[k] / 255; e[3] = 255; break;
      case EXP_X15: for (int k = 0; k < 3; k++) e[k] = e[k] + e[k] / 2; e[3] = 255; break;
      case EXP_ONES: e[0] = e[1] = e[2] = e[3] = 255; break;
      case EXP_NOT: for (int k = 0; k < 4; k++) e[k] = 255 - (k == 3 ? 255 : e[k]); break;   /* ~src; the alpha written is 1.0 */
      case EXP_XOR: { const int d[4] = {51, 102, 153, 204}; for (int k = 0; k < 4; k++) e[k] = (k == 3 ? 255 : e[k]) ^ d[k]; break; }   /* src ^ dst */
      case EXP_INV: e[0] = 255 - 51; e[1] = 255 - 102; e[2] = 255 - 153; e[3] = 255 - 204; break;   /* ~dst */
      case EXP_RONLY: e[1] = e[2] = e[3] = 0; break;
      }
      if (c->exp != EXP_COV)
         for (int k = 0; k < 4; k++) good &= abs(q[k] - e[k]) <= 4;
      if (!good) {
         printf("{\"fail\":\"%s: pixel %u,%u,%u,%u expected %d,%d,%d,%d (coverage %u expected %.0f)\"}\n", c->name, q[0], q[1], q[2], q[3], e[0], e[1], e[2], e[3], cov, c->cov);
         g_fail++;
         ok = 0;
      } else {
         printf("{\"test\":\"%s\",\"cov\":%u,\"px\":[%u,%u,%u,%u],\"ok\":true}\n", c->name, cov, q[0], q[1], q[2], q[3]);
      }
   }
   return ok;
}

/* ring of 3 frames: three command buffers in one vkQueueSubmit, then three separate submits with a fence ring */
/* M13 occlusion: query 0 brackets the triangle draw, query 1 brackets nothing, query 2 a second draw (shifted triangle);
 * samples-passed must equal the covered-pixel count (1 sample/pixel) and 0 for the empty query. */
static int
test_occ(void)
{
   struct scene s = {.mode = MODE_TRI};   /* scene_create() takes s->mode as an input */
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, 0)) return 0;
   s.mode = MODE_TRI;
   VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 3};
   VkQueryPool qp;
   CHECK(CreateQueryPool(dev, &qi, NULL, &qp) == VK_SUCCESS, "CreateQueryPool");
   for (int i = 0; i < g_loop; i++) {
      VkCommandBuffer cb;
      VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
      CHECK(AllocateCommandBuffers(dev, &ai, &cb) == VK_SUCCESS, "alloc");
      VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                     .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      CHECK(BeginCommandBuffer(cb, &bi) == VK_SUCCESS, "begin");
      CmdResetQueryPool(cb, qp, 0, 3);
      VkClearValue cv = {.color = {{0, 0, 0, 0}}};
      VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s.rp,
                                  .framebuffer = s.fb, .renderArea = {{0, 0}, {W, H}}, .clearValueCount = 1, .pClearValues = &cv};
      CmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
      CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipe);
      VkViewport vp = {0, 0, W, H, 0.0f, 1.0f};
      VkRect2D sc = {{0, 0}, {W, H}};
      CmdSetViewport(cb, 0, 1, &vp);
      CmdSetScissor(cb, 0, 1, &sc);
      VkBuffer vbs[2] = {s.vb[0], s.vb[1]};
      VkDeviceSize offs[2] = {0, 0};
      CmdBindVertexBuffers(cb, 0, 2, vbs, offs);
      float rot[4] = {1, 0, 0, 0};
      CmdPushConstants(cb, s.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, rot);
      CmdBeginQuery(cb, qp, 0, VK_QUERY_CONTROL_PRECISE_BIT);
      CmdDraw(cb, 3, 1, 0, 0);
      CmdEndQuery(cb, qp, 0);
      CmdBeginQuery(cb, qp, 1, VK_QUERY_CONTROL_PRECISE_BIT);
      CmdEndQuery(cb, qp, 1);
      CmdBeginQuery(cb, qp, 2, VK_QUERY_CONTROL_PRECISE_BIT);
      CmdDraw(cb, 3, 1, 0, 0);
      CmdEndQuery(cb, qp, 2);
      CmdEndRenderPass(cb);
      CHECK(EndCommandBuffer(cb) == VK_SUCCESS, "end");
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
      CHECK(QueueSubmit(queue, 1, &si, f) == VK_SUCCESS, "submit");
      CHECK(WaitForFences(dev, 1, &f, VK_TRUE, 20000000000ull) == VK_SUCCESS, "wait");
      ResetFences(dev, 1, &f);
      FreeCommandBuffers(dev, s.pool, 1, &cb);
      if (g_fake) continue;
      uint64_t v[3] = {~0ull, ~0ull, ~0ull};
      VkResult r = GetQueryPoolResults(dev, qp, 0, 3, sizeof v, v, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
      CHECK(r == VK_SUCCESS, "GetQueryPoolResults = %d", r);
      uint32_t cov = count_cov(&s);
      CHECK(cov > 1000, "coverage %u", cov);
      CHECK(v[1] == 0, "empty query = %llu", (unsigned long long)v[1]);
      CHECK(v[0] == cov, "iteration %d query 0 = %llu, coverage %u", i, (unsigned long long)v[0], cov);
      CHECK(v[2] == cov, "iteration %d query 2 = %llu, coverage %u", i, (unsigned long long)v[2], cov);
   }
   printf("{\"test\":\"occlusion\",\"n\":%d,\"ok\":true%s}\n", g_loop, g_fake ? ",\"skipped\":\"results: fake backend\"" : "");
   DestroyQueryPool(dev, qp, NULL);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return 1;
}

static int
test_ring(void)
{
   struct scene s = {.mode = MODE_TRI};   /* scene_create() takes s->mode as an input */
   VkFence f[3];
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   for (int i = 0; i < 3; i++) CHECK(CreateFence(dev, &fi, NULL, &f[i]) == VK_SUCCESS, "fence");
   if (!scene_create(&s, 0)) return 0;
   s.mode = MODE_TRI;
   int ok = 1;
   int saved = g_reset;
   g_reset = 0;
   for (int i = 0; ok && i < g_loop; i++) {
      /* record three frames, submit each with its ring fence, wait the oldest as the ring wraps */
      VkCommandBuffer cb[3];
      VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 3};
      CHECK(AllocateCommandBuffers(dev, &ai, cb) == VK_SUCCESS, "alloc ring");
      for (int k = 0; k < 3; k++) {
         VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
         CHECK(BeginCommandBuffer(cb[k], &bi) == VK_SUCCESS, "begin");
         VkClearValue cv = {.color = {{0, 0, 0, 0}}};
         VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s.rp,
                                     .framebuffer = s.fb, .renderArea = {{0, 0}, {W, H}}, .clearValueCount = 1, .pClearValues = &cv};
         CmdBeginRenderPass(cb[k], &rb, VK_SUBPASS_CONTENTS_INLINE);
         CmdBindPipeline(cb[k], VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipe);
         VkViewport vp = {0, 0, W, H, 0, 1};
         VkRect2D sc = {{0, 0}, {W, H}};
         CmdSetViewport(cb[k], 0, 1, &vp);
         CmdSetScissor(cb[k], 0, 1, &sc);
         VkBuffer vbs[2] = {s.vb[0], s.vb[1]};
         VkDeviceSize offs[2] = {0, 0};
         CmdBindVertexBuffers(cb[k], 0, 2, vbs, offs);
         float rot[4] = {1, 0, (k - 1) * 0.25f, 0};
         CmdPushConstants(cb[k], s.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 16, rot);
         CmdDraw(cb[k], 3, 1, 0, 0);
         CmdEndRenderPass(cb[k]);
         CHECK(EndCommandBuffer(cb[k]) == VK_SUCCESS, "end");
      }
      for (int k = 0; k < 3; k++) {
         VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb[k]};
         CHECK(QueueSubmit(queue, 1, &si, f[k]) == VK_SUCCESS, "submit ring %d", k);
      }
      for (int k = 0; k < 3; k++) {
         CHECK(WaitForFences(dev, 1, &f[k], VK_TRUE, 20000000000ull) == VK_SUCCESS, "wait ring %d", k);
         ResetFences(dev, 1, &f[k]);
      }
      FreeCommandBuffers(dev, s.pool, 3, cb);
      if (!g_fake) {   /* last frame wins: triangle shifted by +0.25 NDC (clear before it) */
         uint32_t cov = count_cov(&s);
         double err = fabs((double)cov - 8192.0) / 8192.0 * 100.0;
         CHECK(err <= 1.0, "ring iteration %d coverage %u (%.2f%%)", i, cov, err);
      }
   }
   g_reset = saved;
   printf("{\"test\":\"ring3\",\"n\":%d,\"ok\":true%s}\n", g_loop, g_fake ? ",\"skipped\":\"pixels: fake backend\"" : "");
   scene_destroy(&s);
   for (int i = 0; i < 3; i++) DestroyFence(dev, f[i], NULL);
   return ok;
}

static int
near3(const uint8_t *p, int r, int g, int b, int tol)
{
   return abs(p[0] - r) <= tol && abs(p[1] - g) <= tol && abs(p[2] - b) <= tol && p[3] == 255;
}

/* consecutive draws that differ only in the dynamic-UBO offset (and, later, in firstInstance): each must get its own dynamic table, and the
 * reused static driver set must not leak one draw's data into the next. Pixels on hardware only. Four quarter triangles, last draw wins. */
static int
test_share_dyn(void)
{
   g_dyn = 1;
   g_share = 3;
   struct scene s = {.mode = MODE_UBO};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   int ok = scene_create(&s, 0);
   const float q[4][4] = {{.5f, 0, -.5f, -.5f}, {.5f, 0, .5f, -.5f}, {.5f, 0, -.5f, .5f}, {.5f, 0, .5f, .5f}};
   const int pos[8] = {0, 0, 1, 1, 2, 2, 3, 3};
   const uint32_t off[8] = {0, 1, 1, 2, 2, 2, 0, 1};   /* colour blocks A, B, C */
   const uint32_t fi_[8] = {0, 0, 0, 0, 0, 0, 1, 1};
   float rot[8][4];
   for (int i = 0; i < 8; i++) {
      memcpy(rot[i], q[pos[i]], sizeof rot[i]);
      g_share_off[i] = off[i];
      g_share_fi[i] = fi_[i];
   }
   if (ok) ok = scene_draw(&s, 8, (const float (*)[4])rot, f);
   if (ok && !g_fake) {
      static const int want[4][3] = {{255, 0, 128}, {0, 255, 0}, {0, 255, 0}, {255, 0, 128}};   /* last colour drawn at each position */
      for (int k = 0; k < 4; k++) {
         int cx = (int)((q[k][2] * .5f + .5f) * W), cy = (int)((q[k][3] * .5f + .5f) * H);
         const uint8_t *c = s.px + cy * s.pitch + cx * g_colbpp;
         CHECK(near3(c, want[k][0], want[k][1], want[k][2], 2), "share_dyn: triangle %d colour %u,%u,%u,%u", k, c[0], c[1], c[2], c[3]);
      }
      printf("{\"test\":\"share_dyn\",\"ok\":true}\n");
   } else if (ok) printf("{\"test\":\"share_dyn\",\"skipped\":\"fake backend\",\"ok\":true}\n");
   g_share = 0;
   g_dyn = 0;
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

/* firstInstance is baked into the per-instance attribute descriptors (build_draw_descs): a draw that differs only in firstInstance, or only
 * in the vertex-buffer offset, must not reuse the previous draw's driver set. Host: the frame with changes allocates more than the frame with
 * four identical draws (the fake backend counts the bytes); hardware: all four corner triangles are drawn. */
static int
test_share_inst(void)
{
   alloc_stats_start();
   float dummy[4][4] = {{0}};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   unsigned long long ab[3] = {0};
   int ok = 1;
   struct scene s;
   for (int pass = 0; ok && pass < 3; pass++) {
      g_inst = pass == 1 ? 1 : 2;   /* 2, 1, 2: the second identical frame removes the first-submit warm-up */
      s = (struct scene){.mode = MODE_TRI};
      ok = scene_create(&s, 0) && scene_draw(&s, 4, dummy, f);
      ab[pass] = alloc_bytes();
      if (ok && pass == 1 && !g_fake) {
         for (int k = 0; k < 4; k++) {
            int cx = (int)(((k & 1 ? .5f : -.5f) * .5f + .5f) * W) - 6, cy = (int)(((k & 2 ? .5f : -.5f) * .5f + .5f) * H) - 6;   /* inside the triangle: offset + (-0.1,-0.1) */
            CHECK(px_at(&s, cx, cy) != 0, "share_inst: corner %d triangle missing at %d,%d", k, cx, cy);
         }
         ok &= report("share_inst", &s, 4 * 2048.0, 3.0, 0);
      }
      scene_destroy(&s);
   }
   g_inst = 0;
   DestroyFence(dev, f, NULL);
   if (!ok) return 0;
   if (!g_fake) {   /* the byte counter is the fake-backend host assertion (the phone library has no /tmp stats file) */
      printf("{\"test\":\"share_inst_pixels\",\"ok\":true}\n");
      return 1;
   }
   unsigned long long same = ab[2] - ab[1], chg = ab[1] - ab[0];
   /* same-state frame 0 -> 2 differ by nothing; the changing frame must allocate at least 3 driver sets (3 x 17 x 32 B) more than an identical one */
   printf("{\"test\":\"share_inst\",\"alloc_identical\":%llu,\"alloc_changed\":%llu,\"ok\":%s}\n", same, chg, chg >= same + 3 * 17 * 32 ? "true" : "false");
   CHECK(chg >= same + 3 * 17 * 32, "share_inst: draws that differ in firstInstance / vertex buffer reused the driver set (%llu vs %llu bytes)", chg, same);
   return 1;
}

/* share_idx: the frame-build fast path skips the per-draw register packing when nothing differs (same_draw_words). The case
 * (MODE_SHAREIDX) is four draws whose per-draw words are identical and whose index buffer alternates A B A B, with an identical
 * pipeline rebind before the third: the index-buffer VA must be in the key (vkCmdBindIndexBuffer sets no dirty bit) and the rebind
 * must not stop the following draw from packing. The C side only records and submits; tests/check_share_idx.py decodes the CS and
 * counts the index-buffer register writes (check.sh "share_idx CS"). Explicit only: a new frame would change the vk_draw golden. */
static int
test_share_idx(void)
{
   struct scene s = {.mode = MODE_SHAREIDX};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   if (!scene_create(&s, 0)) return 0;
   float rot[1][4] = {{1, 0, 0, 0}};
   int ok = scene_draw(&s, 4, rot, f);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   if (ok) printf("{\"test\":\"share_idx\",\"draws\":4,\"ok\":true}\n");
   return ok;
}

/* share_dirty (fake backend byte counter): each state group's dirty bit must make the draw rebuild what depends on it, and rebinding an equal
 * pipeline must not. Frames of 4 draws: push constants, viewport, cull mode change between draws (more bytes than the identical frame) and the
 * same pipeline rebound (no more bytes). MALI_DIRTY_CHECK (check.sh) additionally aborts when a mask reuses what really changed. */
static int
test_share_dirty(void)
{
   if (!g_fake) {
      printf("{\"test\":\"share_dirty\",\"skipped\":\"fake backend byte counter\",\"ok\":true}\n");
      return 1;
   }
   alloc_stats_start();
   float same_rot[4][4] = {{0}}, var_rot[4][4] = {{0}};
   for (int i = 0; i < 4; i++) var_rot[i][0] = 0.1f * i;
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   static const char *names[5] = {"push", "viewport", "cullmode", "rebind_pipeline", "scissor"};
   int ok = 1;
   for (int k = 0; ok && k < 5; k++) {
      unsigned long long ab[3];
      for (int pass = 0; ok && pass < 3; pass++) {
         g_dirty = pass == 2 ? (k == 0 ? 0 : k) : (k == 0 ? 0 : 0);
         if (k == 3) g_dirty = pass == 2 ? 3 : 0;
         else if (k == 4) g_dirty = pass == 2 ? 4 : 0;
         else if (k == 1) g_dirty = pass == 2 ? 1 : 0;
         else if (k == 2) g_dirty = pass == 2 ? 2 : 0;
         struct scene s = {.mode = MODE_TRI};
         ok = scene_create(&s, 0) && scene_draw(&s, 4, k == 0 && pass == 2 ? var_rot : same_rot, f);
         ab[pass] = alloc_bytes();
         scene_destroy(&s);
      }
      g_dirty = 0;
      if (!ok) break;
      unsigned long long same = ab[1] - ab[0], chg = ab[2] - ab[1];
      int want_more = k < 3;   /* rebinding an equal pipeline and the scissor (a register) must not rebuild any table */
      int good = want_more ? chg >= same + 3 * 64 : chg <= same;
      printf("{\"test\":\"share_dirty\",\"bit\":\"%s\",\"alloc_identical\":%llu,\"alloc_changed\":%llu,\"ok\":%s}\n", names[k], same, chg, good ? "true" : "false");
      CHECK(good, "share_dirty %s: %llu bytes for the changing frame vs %llu for the identical one", names[k], chg, same);
   }
   DestroyFence(dev, f, NULL);
   return ok;
}

/* full-screen quad cases: push-constant-only FS colour, sampled texture, uniform buffer, descriptor updates between draws */
static int
test_quad(const char *name, int mode)
{
   struct scene s = {.mode = MODE_TRI};   /* scene_create() takes s->mode as an input */
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   s.mode = mode;
   if (!scene_create(&s, 0)) return 0;
   float one[1][4] = {{1, 0, 0, 0}};
   float two[2][4] = {{.5f, 0, -.5f, 0}, {.5f, 0, .5f, 0}};
   struct material_entry { VkDescriptorBufferInfo info; uint64_t padding[2]; };
   struct material_data { uint64_t prefix[2]; struct material_entry entries[2]; };
   VkDescriptorUpdateTemplate templ = VK_NULL_HANDLE;
   if (g_material_template) {
      VkDescriptorUpdateTemplateEntry entry = {.dstBinding = 9, .dstArrayElement = 2, .descriptorCount = 2,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .offset = offsetof(struct material_data, entries),
         .stride = sizeof(struct material_entry)};
      VkDescriptorUpdateTemplateCreateInfo ti = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
         .descriptorUpdateEntryCount = 1, .pDescriptorUpdateEntries = &entry,
         .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, .descriptorSetLayout = s.dsl};
      CHECK(CreateDescriptorUpdateTemplate(dev, &ti, NULL, &templ) == VK_SUCCESS, "material template");
   }
   if (g_material_sparse) {
      if (!scene_draw(&s, 1, one, f)) return 0;
      if (!g_fake) {
         VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s.colmem, .size = VK_WHOLE_SIZE};
         CHECK(InvalidateMappedMemoryRanges(dev, 1, &range) == VK_SUCCESS, "invalidate sparse control");
         const uint8_t *l = s.px + 128 * s.pitch + 64 * 4, *r = s.px + 128 * s.pitch + 192 * 4;
         CHECK(count_cov(&s) == W * H && near3(l, 0, 0, 255, 2) && near3(r, 0, 0, 255, 2) &&
               l[3] == 255 && r[3] == 255, "sparse initial blue control");
      }
   }
   for (int i = 0; i < g_loop; i++) {
      if (g_material) {
         VkDescriptorBufferInfo bi = {s.ubo[(i & 1) ? 2 : 0], 256, 96};
         VkDescriptorBufferInfo infos[2] = {{s.ubo[(i & 1) ? 0 : 2], 256, 96}, bi};
         VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s.dset[0], .dstBinding = 9,
            .dstArrayElement = g_material_sparse ? 2 : 3, .descriptorCount = g_material_sparse ? 2 : 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = g_material_sparse ? infos : &bi};
         if (g_material_template) {
            struct material_data data = {.entries = {{{s.ubo[1], 0, 96}, {0, 0}}, {bi, {0, 0}}}};
            if (g_material_sparse) data.entries[0].info = infos[0];
            UpdateDescriptorSetWithTemplate(dev, s.dset[0], templ, &data);
         } else UpdateDescriptorSets(dev, 1, &w, 0, NULL);
      }
      if (mode == MODE_DESCUPD) {   /* rewrite set 1 -> buffer B or C between submissions, then two draws with two sets */
         VkDescriptorBufferInfo bi = {s.ubo[1 + (i & 1)], 0, 16};
         VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s.dset[1], .dstBinding = 0,
                                   .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi};
         UpdateDescriptorSets(dev, 1, &w, 0, NULL);
      }
      if (!scene_draw(&s, mode == MODE_DESCUPD ? 2 : 1, mode == MODE_DESCUPD ? two : one, f)) return 0;
      if (g_fake) continue;
      if (g_material) {
         VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s.colmem, .size = VK_WHOLE_SIZE};
         CHECK(InvalidateMappedMemoryRanges(dev, 1, &range) == VK_SUCCESS, "invalidate material colour");
      }
      uint32_t cov = count_cov(&s);
      double expect = mode == MODE_DESCUPD ? 32768.0 : 65536.0;
      CHECK(cov == (uint32_t)expect, "%s iteration %d coverage %u expect %.0f", name, i, cov, expect);
      const uint8_t *c = s.px + 128 * s.pitch + 128 * 4;
      if (mode == MODE_PUSHFS) CHECK(near3(c, 191, 64, 128, 2), "pc colour %u,%u,%u,%u", c[0], c[1], c[2], c[3]);
      if (g_material_sparse) {
         const uint8_t *l = s.px + 128 * s.pitch + 64 * 4, *r = s.px + 128 * s.pitch + 192 * 4;
         CHECK(((i & 1) ? near3(l, 64, 128, 191, 2) : near3(l, 0, 255, 0, 2)) && l[3] == 255,
               "sparse iteration %d first binding colour %u,%u,%u,%u", i, l[0], l[1], l[2], l[3]);
         CHECK(((i & 1) ? near3(r, 0, 255, 0, 2) : near3(r, 64, 128, 191, 2)) && r[3] == 255,
               "sparse iteration %d spilled binding colour %u,%u,%u,%u", i, r[0], r[1], r[2], r[3]);
      } else if (g_material) {
         CHECK((i & 1) ? near3(c, 0, 255, 0, 2) : near3(c, 64, 128, 191, 2),
               "material iteration %d colour %u,%u,%u,%u", i, c[0], c[1], c[2], c[3]);
      } else if (mode == MODE_UBO) CHECK(near3(c, 64, 128, 191, 2), "ubo colour %u,%u,%u,%u", c[0], c[1], c[2], c[3]);
      /* set 7 carries colour C and the shader reads ONLY set 7: the last of eight bound sets must reach the SRT */
      if (mode == MODE_SETS8) CHECK(near3(c, 0, 255, 0, 2), "sets8 colour %u,%u,%u,%u (set 7's UBO)", c[0], c[1], c[2], c[3]);
      if (mode == MODE_DESCUPD) {
         const uint8_t *l = s.px + 128 * s.pitch + 64 * 4, *r = s.px + 128 * s.pitch + 192 * 4;
         CHECK(near3(l, 64, 128, 191, 2), "left (set 0) %u,%u,%u,%u", l[0], l[1], l[2], l[3]);
         if (i & 1) CHECK(near3(r, 0, 255, 0, 2), "right (set 1 = C) %u,%u,%u,%u", r[0], r[1], r[2], r[3]);
         else CHECK(near3(r, 255, 0, 128, 2), "right (set 1 = B) %u,%u,%u,%u", r[0], r[1], r[2], r[3]);
      }
      if (mode == MODE_TEX) {
         unsigned bad = 0, checked = 0;
         for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
               if ((x & 31) == 0 || (x & 31) == 31 || (y & 31) == 0 || (y & 31) == 31) continue;   /* texel borders: rounding */
               const uint8_t *p = s.px + y * s.pitch + x * 4;
               checked++;
               bad += !near3(p, (x / 32) * 32, (y / 32) * 32, 128, 1);
            }
         CHECK(bad == 0, "texture: %u of %u px differ from the texel colour (first texel px %u,%u,%u,%u)", bad, checked,
               s.px[16 * 4], s.px[16 * 4 + 1], s.px[16 * 4 + 2], s.px[16 * 4 + 3]);
      }
   }
   printf("{\"test\":\"%s\",\"n\":%d,\"ok\":true%s}\n", name, g_loop, g_fake ? ",\"skipped\":\"pixels: fake backend\"" : "");
   if (templ) DestroyDescriptorUpdateTemplate(dev, templ, NULL);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return 1;
}

/* Mutable-format views (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT): the view's format decides the encoding. zink presents the
 * window through an SRGB view of a UNORM swapchain image (notes/apilog.md: vfmt=50 over ifmt=44), so a linear 0.5 grey
 * written through an SRGB view must be encoded on write (188, not 128), and the reverse (SRGB image, UNORM view) must
 * not be (128, not 188). Sampling: the same texel 128 through an SRGB view decodes to linear (55 in a UNORM target),
 * through a UNORM view it stays 128.
 * The render pass' attachment format is the VIEW format (Vulkan requires the framebuffer view to match it); the image
 * keeps its own format plus VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT. */
static int
vfmt_run(const char *name, VkFormat imgfmt, VkFormat viewfmt, VkFormat texfmt, VkFormat texvfmt, unsigned want)
{
   struct scene s = {.mode = MODE_PUSHFS};
   VkFence f;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(CreateFence(dev, &fi, NULL, &f) == VK_SUCCESS, "fence");
   static const float grey[4] = {0.5f, 0.5f, 0.5f, 1.0f};
   static const float qclear[4] = {0.25f, 0.25f, 0.25f, 0.25f};   /* the sampled cases: 0x40 in every channel, a value
                                                                  * they never draw (55, 128), so a missing draw cannot pass */
   static const float quarter[4] = {0.25f, 0.25f, 0.25f, 1.0f};   /* the draw's colour: differs from the clear, so a
                                                                   * missing render-target write cannot pass as the clear */
   g_colfmt = imgfmt;
   g_vfmt = viewfmt;
   g_texfmt = texfmt;
   g_texvfmt = texvfmt;
   g_clear_f = texfmt ? qclear : grey;
   memcpy(g_pcfs, quarter, sizeof g_pcfs);
   g_hostread = 1;
   if (texfmt) s.mode = MODE_TEX;
   int ok = scene_create(&s, 0);
   float one[1][4] = {{1, 0, 0, 0}};
   if (ok) ok = scene_draw(&s, 1, one, f);
   g_hostread = 0;
   uint32_t got = 0;
   /* the pixel checks are hardware-only: the fake backend renders nothing, and the MALI_SOFT CPU rasteriser renders only
    * pipelines the test registers CPU programs for (view_format registers none), so it is not a verdict either */
   const int pixels = ok && !g_fake;
   if (pixels) {
      /* the allocation is HOST_VISIBLE (not necessarily HOST_COHERENT): invalidate before the host reads the mapping */
      VkMappedMemoryRange mmr = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s.colmem, .offset = 0,
                                 .size = VK_WHOLE_SIZE};
      InvalidateMappedMemoryRanges(dev, 1, &mmr);
      got = px_at(&s, W / 2, H / 2) & 0xff;
      ok = got + 2 >= want && got <= want + 2;
   }
   printf("{\"test\":\"%s\",\"image\":%d,\"view\":%d,\"px\":%u,\"want\":%u,\"ok\":%s%s}\n", name, (int)imgfmt,
          (int)viewfmt, got, want, ok ? "true" : "false",
          pixels ? "" : g_fake ? ",\"skipped\":\"fake backend\"" : ",\"skipped\":\"no pixels\"");
   CHECK(ok, "%s: pixel %u want %u", name, got, want);
   g_colfmt = VK_FORMAT_R8G8B8A8_UNORM;
   g_vfmt = VK_FORMAT_UNDEFINED;
   g_texfmt = g_texvfmt = VK_FORMAT_UNDEFINED;
   g_clear_f = NULL;
   memcpy(g_pcfs, (const float[4]){0.75f, 0.25f, 0.5f, 1.0f}, sizeof g_pcfs);
   scene_destroy(&s);
   DestroyFence(dev, f, NULL);
   return ok;
}

static int
test_view_format(void)
{
   int ok = 1;
   /* UNORM image, SRGB view: the 0.25 linear draw (clear stays 0.5 grey) -> sRGB 137 (the bug renders 64) */
   ok &= vfmt_run("view_srgb_over_unorm", VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB,
                  VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, 137);
   /* SRGB image, UNORM view: the 0.25 draw stays 64 (the bug renders 137) */
   ok &= vfmt_run("view_unorm_over_srgb", VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM,
                  VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, 64);
   /* sampled: texel 128 through an SRGB view decodes to linear and lands as 55 in the UNORM target; a UNORM view gives
    * 128. These clear to 0.25 grey (0x40), so a missing draw reads 64 and fails (see vfmt_run's qclear). */
   ok &= vfmt_run("view_sample_srgb", VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED,
                  VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, 55);
   ok &= vfmt_run("view_sample_unorm", VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED,
                  VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, 128);
   return ok;
}

/* ---- lane 1: geometry shaders (notes/gs-design.md §4) ----
 * A *provable* pass-through GS (1-in/1-out, in order, every output a copy of the matching input vertex) must draw exactly
 * what the same pipeline draws without the geometry stage: same coverage, same pixels, and — the assertion that matters —
 * no extra work: the draw record is unchanged, so MALI_PROF=2's ndraws/nops and many_draws' us_per_draw cannot move
 * (both are run with --gs in the PR). Everything else must still be refused, with the named reason check.sh greps.
 * The advertised feature bit stays FALSE: MALI_EXPERIMENTAL_GS=1 is the development gate, and the first gs_reject row
 * proves the gate is the only way in. */
static int
test_gs_passthrough(void)
{
   const char *gse = getenv("MALI_EXPERIMENTAL_GS");
   if (!gse || strcmp(gse, "1")) {   /* the driver'"'"'s exact predicate: "0" or "1x" is the gate off */
      printf("{\"test\":\"gs_passthrough\",\"skipped\":\"MALI_EXPERIMENTAL_GS not set (geometryShader is not advertised)\",\"ok\":true}\n");
      return 1;
   }
   struct scene a, b;
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   CHECK(CreateFence(dev, &fi, NULL, &fence) == VK_SUCCESS, "fence");
   float rot[1][4] = {{1, 0, 0, 0.5f}};
   memset(&a, 0, sizeof a);
   memset(&b, 0, sizeof b);
   a.mode = b.mode = MODE_TRI;
   int ok = 0, drew = 0;
   g_gs = NULL;   /* the baseline must be the plain pipeline whatever a previous case left selected */
   if (!scene_create(&a, 0))
      goto out;
   g_gs = "gs_pass.geom.spv";
   if (!scene_create(&b, 0))   /* the same pipeline, plus the geometry stage: creation is the host half of the gate */
      goto out;
   if (g_fake) {
      printf("{\"test\":\"gs_passthrough\",\"skipped\":\"fake backend: pipelines only\",\"ok\":true}\n");
      ok = 1;
      goto out;
   }
   if (!scene_draw(&a, 1, rot, fence) || !scene_draw(&b, 1, rot, fence))
      goto out;
   drew = 1;
   {
      const uint32_t cov_a = count_cov(&a), cov_b = count_cov(&b);
      uint32_t diff = 0, maxd = 0;
      for (int y = 0; y < H; y++)
         for (int x = 0; x < W; x++) {
            const uint8_t *p = a.px + y * a.pitch + x * 4, *q = b.px + y * b.pitch + x * 4;
            int d = 0;
            for (int c = 0; c < 4; c++) {
               const int e = abs((int)p[c] - (int)q[c]);
               if (e > d) d = e;
            }
            if (d) diff++;
            if (d > (int)maxd) maxd = (uint32_t)d;
         }
      printf("{\"test\":\"gs_passthrough\",\"cov\":[%u,%u],\"diff_px\":%u,\"max_diff\":%u,\"ok\":%s}\n",
             cov_a, cov_b, diff, maxd, (cov_a == 8192 && diff == 0) ? "true" : "false");
      ok = cov_a == 8192 && diff == 0;
   }
out:
   if (drew) { /* both scenes own their own images: nothing to undo */ }
   scene_destroy(&a);
   scene_destroy(&b);
   DestroyFence(dev, fence, NULL);
   g_gs = NULL;
   return ok;
}

/* Every geometry shader lane 1 does not accept must be refused at pipeline creation with VK_ERROR_FEATURE_NOT_PRESENT and
 * a name for why (the driver prints it under MALI_PIPE_DBG; check.sh greps each row's reason). The last row is the gate
 * itself: the same pass-through shader without MALI_EXPERIMENTAL_GS, which is the state every application sees. */
static const struct { const char *geom; VkPrimitiveTopology topo; int gate_off; const char *why; } g_gs_rejects[] = {
   {"gs_computed.geom.spv", VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,  0, "an output is computed, not copied from the input vertex"},
   {"gs_amplify.geom.spv",  VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,  0, "max_vertices 6 is not 3"},
   {"gs_loop.geom.spv",     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,  0, "control flow (opcode"},
   {"gs_primid.geom.spv",   VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,  0, "gl_PrimitiveID"},
   {"gs_pass.geom.spv",     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, 0, "pass-through GS needs a triangle list topology"},
   {"gs_pass.geom.spv",     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,  1, "geometryShader is not advertised"},
};

static int
test_gs_reject(void)
{
   int ok = 1;
   for (unsigned i = 0; i < sizeof g_gs_rejects / sizeof *g_gs_rejects; i++) {
      struct scene s;
      memset(&s, 0, sizeof s);
      s.mode = MODE_TRI;
      g_gs = g_gs_rejects[i].geom;
      g_topo = g_gs_rejects[i].topo;
      g_gs_expect_fail = 1;
      /* each row sets the gate it means: a classifier-rejection row must reach the classifier, not the
       * "geometryShader is not advertised" refusal that a run without the env would report instead */
      if (g_gs_rejects[i].gate_off)
         unsetenv("MALI_EXPERIMENTAL_GS");
      else
         setenv("MALI_EXPERIMENTAL_GS", "1", 1);
      const int refused = scene_create(&s, 0);
      g_gs_expect_fail = 0;
      g_topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      scene_destroy(&s);
      if (g_gs_rejects[i].gate_off)
         setenv("MALI_EXPERIMENTAL_GS", "1", 1);
      g_gs = NULL;
      printf("{\"test\":\"gs_reject\",\"case\":\"%s %s\",\"reason\":\"%s\",\"refused\":%s,\"ok\":%s}\n",
             g_gs_rejects[i].geom, g_gs_rejects[i].gate_off ? "gate off" : "gate on", g_gs_rejects[i].why,
             refused ? "true" : "false", refused ? "true" : "false");
      ok &= refused;
   }
   return ok;
}

int
main(int argc, char **argv)
{
   const char *icd = NULL;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--direct") && i + 1 < argc) icd = argv[++i];
      else if (!strcmp(argv[i], "--loop") && i + 1 < argc) g_loop = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--loop-reset")) g_reset = 1;
      else if (!strcmp(argv[i], "--only") && i + 1 < argc) g_only = argv[++i];
      else if (!strcmp(argv[i], "--spv-dir") && i + 1 < argc) g_spv = argv[++i];
      else if (!strcmp(argv[i], "--gs") && i + 1 < argc) g_gs = argv[++i];   /* lane 1: draw every case through this geometry shader */
      else if (!strcmp(argv[i], "--topo") && i + 1 < argc) g_topo = !strcmp(argv[++i], "strip") ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      else { fprintf(stderr, "usage: t_vk_draw --direct icd.so [--loop N] [--loop-reset] [--only case] [--gs geom.spv] [--topo list|strip]\n"); return 2; }
   }
   if (!icd) { fprintf(stderr, "--direct required\n"); return 2; }
   const char *be = getenv("MALI_BACKEND");
   g_fake = be && !strcmp(be, "fake");

   void *lib = dlopen(icd, RTLD_NOW | RTLD_LOCAL);
   if (!lib) { printf("{\"fail\":\"dlopen: %s\"}\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
   VkResult (*negotiate)(uint32_t *) = (VkResult (*)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   uint32_t iv = 5;
   if (!gipa || !negotiate || negotiate(&iv)) { printf("{\"fail\":\"icd entry\"}\n"); return 1; }

   PFN_vkCreateInstance CreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   const char *iext[] = {"VK_KHR_get_physical_device_properties2", "VK_KHR_external_memory_capabilities",
                         "VK_KHR_external_semaphore_capabilities", "VK_KHR_external_fence_capabilities"};
   ici.enabledExtensionCount = 4;
   ici.ppEnabledExtensionNames = iext;
   VkInstance inst;
   if (CreateInstance(&ici, NULL, &inst) != VK_SUCCESS) { printf("{\"fail\":\"CreateInstance\"}\n"); return 1; }
   PFN_vkEnumeratePhysicalDevices EPD = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
   PFN_vkGetPhysicalDeviceMemoryProperties GMP = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
   PFN_vkGetPhysicalDeviceProperties GPP = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
   PFN_vkGetPhysicalDeviceFeatures GPF = (PFN_vkGetPhysicalDeviceFeatures)gipa(inst, "vkGetPhysicalDeviceFeatures");
   PFN_vkCreateDevice CreateDevice = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
   PFN_vkGetDeviceProcAddr GDPA = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
   PFN_vkDestroyInstance DestroyInstance = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
   VkPhysicalDevice pd;
   uint32_t cnt = 1;
   VkResult r = EPD(inst, &cnt, &pd);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || cnt < 1) { printf("{\"fail\":\"no device\"}\n"); return 1; }
   VkPhysicalDeviceProperties pp;
   GPP(pd, &pp);
   GMP(pd, &memprops);
   g_fbcounts = pp.limits.framebufferColorSampleCounts;
   printf("{\"device\":\"%s\"}\n", pp.deviceName);

   float prio = 1.0f;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
   VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi};
   GPF(pd, &g_feat);
   VkPhysicalDeviceFeatures en = {.depthClamp = g_feat.depthClamp, .independentBlend = g_feat.independentBlend, .fillModeNonSolid = g_feat.fillModeNonSolid, .depthBiasClamp = g_feat.depthBiasClamp, .multiViewport = g_feat.multiViewport, .dualSrcBlend = g_feat.dualSrcBlend, .logicOp = g_feat.logicOp, .sampleRateShading = g_feat.sampleRateShading,
                                   .multiDrawIndirect = g_feat.multiDrawIndirect};   /* the frame-bound case records drawCount 2 */
   di.pEnabledFeatures = &en;
   /* VK_EXT_depth_clip_enable: enabled when advertised (feature struct chained without a Features2) */
   VkPhysicalDeviceDepthClipEnableFeaturesEXT dce_f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT};
   const char *dce_ext[] = {"VK_EXT_depth_clip_enable", "VK_EXT_extended_dynamic_state3"};
   const char *en_ext[2];
   VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
   /* blitreplay records vkCmdPipelineBarrier2 and vkCmdBeginRendering: the 1.3 core commands are only legal with these
    * two feature bits enabled, not merely with a 1.3 physical device */
   VkPhysicalDeviceVulkan13Features v13_f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
   VkPhysicalDeviceVulkan13Features v13_en = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
   {
      PFN_vkGetPhysicalDeviceFeatures2 GPF2 = (PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2");
      PFN_vkEnumerateDeviceExtensionProperties EDE = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
      uint32_t ne = 0;
      EDE(pd, NULL, &ne, NULL);
      VkExtensionProperties eps[128];
      if (ne > 128) ne = 128;
      EDE(pd, NULL, &ne, eps);
      int has = 0, has3 = 0;
      for (uint32_t i = 0; i < ne; i++) {
         has |= !strcmp(eps[i].extensionName, dce_ext[0]);
         has3 |= !strcmp(eps[i].extensionName, dce_ext[1]);
      }
      v13_f.pNext = &dce_f;
      dce_f.pNext = &eds3_f;
      VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &v13_f};
      GPF2(pd, &f2);
      if (!v13_f.synchronization2 || !v13_f.dynamicRendering) {
         printf("{\"fail\":\"no synchronization2/dynamicRendering\"}\n");
         return 1;
      }
      VkPhysicalDeviceVulkan13Features v13_en_local = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
         .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE};
      v13_en = v13_en_local;   /* di.pNext is read after this block: the struct has to outlive it */
      void *chain = NULL;
      if (has3 && (eds3_f.extendedDynamicState3PolygonMode || eds3_f.extendedDynamicState3DepthClipEnable)) {
         /* enable only the two bits blitreplay sets dynamically; its depthClipEnable setter needs its own bit, which is
          * not what g_have_dclip (the static VK_EXT_depth_clip_enable path) tracks */
         g_have_eds3 = eds3_f.extendedDynamicState3PolygonMode;
         g_have_dyn_dclip = eds3_f.extendedDynamicState3DepthClipEnable;
         VkPhysicalDeviceExtendedDynamicState3FeaturesEXT e3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
                                                               .extendedDynamicState3PolygonMode = (VkBool32)!!g_have_eds3,
                                                               .extendedDynamicState3DepthClipEnable = (VkBool32)!!g_have_dyn_dclip};
         eds3_f = e3;
         eds3_f.pNext = NULL;
         en_ext[di.enabledExtensionCount++] = dce_ext[1];
         chain = &eds3_f;
      }
      if (has && dce_f.depthClipEnable) {
         g_have_dclip = 1;
         dce_f.pNext = chain;
         chain = &dce_f;
         en_ext[di.enabledExtensionCount++] = dce_ext[0];
      }
      v13_en.pNext = chain;
      di.pNext = &v13_en;
      di.ppEnabledExtensionNames = en_ext;
   }
   if (CreateDevice(pd, &di, NULL, &dev) != VK_SUCCESS) { printf("{\"fail\":\"CreateDevice\"}\n"); return 1; }
#define LOAD(n) n = (PFN_vk##n)GDPA(dev, "vk" #n); if (!n) { printf("{\"fail\":\"missing vk" #n "\"}\n"); return 1; }
   DEV_FNS(LOAD)
   if (g_only && (CASE_ON("material_ubo_template") || CASE_ON("material_sparse_template"))) {
      LOAD(CreateDescriptorUpdateTemplate)
      LOAD(UpdateDescriptorSetWithTemplate)
      LOAD(DestroyDescriptorUpdateTemplate)
   }
   CmdBindVertexBuffers2_ = (PFN_vkCmdBindVertexBuffers2)GDPA(dev, "vkCmdBindVertexBuffers2");
   CmdSetPolygonModeEXT_ = (PFN_vkCmdSetPolygonModeEXT)GDPA(dev, "vkCmdSetPolygonModeEXT");
   CmdSetDepthClipEnableEXT_ = g_have_dyn_dclip ? (PFN_vkCmdSetDepthClipEnableEXT)GDPA(dev, "vkCmdSetDepthClipEnableEXT") : NULL;
   if (g_have_eds3 && !CmdSetPolygonModeEXT_) { printf("{\"fail\":\"missing vkCmdSetPolygonModeEXT\"}\n"); return 1; }
   GetDeviceQueue(dev, 0, 0, &queue);

   int ok = 1;
   if (g_only && (CASE_ON("no_color_blend") || CASE_ON("unused_color_blend"))) {
      struct scene s = {.mode = MODE_TRI};
      VkFence fence = VK_NULL_HANDLE;
      VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      float rot[1][4] = {{1, 0, 0, 0}};
      g_no_color_blend = CASE_ON("unused_color_blend") ? 2 : 1;
      ok &= scene_create(&s, 0);
      if (ok) ok &= CreateFence(dev, &fi, NULL, &fence) == VK_SUCCESS;
      if (ok) ok &= scene_draw(&s, 1, rot, fence);
      scene_destroy(&s);
      if (fence) DestroyFence(dev, fence, NULL);
      g_no_color_blend = 0;
   }
   if (CASE_ON("triangle") || CASE_ON("rot")) ok &= test_triangle();
   if (ok && g_only && CASE_ON("indirect_gpu")) ok &= test_indirect_gpu();
   if (ok && g_only && CASE_ON("blitreplay")) ok &= test_blitreplay();   /* --only only: it allocates two 800x600 images */
   if (ok && g_only && CASE_ON("blitwin")) { setenv("BLITREPLAY", "6", 1); ok &= test_blitreplay(); unsetenv("BLITREPLAY"); }   /* the twin control: our own shaders */
   if (ok && CASE_ON("sparse_loc")) { g_sparse = 1; ok &= test_triangle(); g_sparse = 0; }   /* same triangle as "triangle" through attribute locations 0 and 2 */
   if (ok && CASE_ON("two")) ok &= test_two(0);
   if (ok && CASE_ON("depth")) ok &= test_two(1);
   /* D16 / D32S8 depth attachments (the depth test result must match D32F) */
   if (ok && CASE_ON("load_depth")) ok &= test_load("load_depth", 0);
   if (ok && CASE_ON("nocol_depth")) ok &= test_nocol("nocol_depth", 0);
   if (ok && CASE_ON("nofs_depth")) ok &= test_nocol("nofs_depth", 0);
   if (ok && CASE_ON("nofs_stencil")) ok &= test_nocol("nofs_stencil", 1);
   if (ok && CASE_ON("nocol_stencil")) ok &= test_nocol("nocol_stencil", 1);
   if (ok && CASE_ON("dyn_stride")) ok &= test_dynstride("dyn_stride", 0);
   if (ok && CASE_ON("dyn_stride_rebind")) ok &= test_dynstride("dyn_stride_rebind", 1);   /* plain BindVertexBuffers after BindVertexBuffers2 keeps the stride */
   if (ok && CASE_ON("discard_both")) ok &= test_discard("discard_both", 1);
   if (ok && CASE_ON("discard_vs_only")) ok &= test_discard("discard_vs_only", 2);
   if (ok && CASE_ON("int_clear_rgba8ui")) ok &= test_int_clear("int_clear_rgba8ui", VK_FORMAT_R8G8B8A8_UINT, 4, 0x073264c8u);
   if (ok && CASE_ON("int_clear_rg16ui")) ok &= test_int_clear("int_clear_rg16ui", VK_FORMAT_R16G16_UINT, 4, 0x006400c8u);
   if (ok && CASE_ON("int_clear_r8ui")) ok &= test_int_clear("int_clear_r8ui", VK_FORMAT_R8_UINT, 1, 0xc8u);
   {
      static const float sn1[4] = { 1, -1, 0, 1 }, f15[4] = { 1.5f, 1.5f, 1.5f, 1.5f };
      if (ok && CASE_ON("rt_clear_r8snorm")) ok &= test_int_clear_f("rt_clear_r8snorm", VK_FORMAT_R8_SNORM, 1, 0x7fu, sn1);
      if (ok && CASE_ON("rt_clear_rgba8snorm")) ok &= test_int_clear_f("rt_clear_rgba8snorm", VK_FORMAT_R8G8B8A8_SNORM, 4, 0x7f00817fu, sn1);
      if (ok && CASE_ON("rt_clear_a8b8g8r8snorm")) ok &= test_int_clear_f("rt_clear_a8b8g8r8snorm", VK_FORMAT_A8B8G8R8_SNORM_PACK32, 4, 0x7f00817fu, sn1);
      if (ok && CASE_ON("rt_clear_r16unorm")) ok &= test_int_clear_f("rt_clear_r16unorm", VK_FORMAT_R16_UNORM, 2, 0xffffu, sn1);
      if (ok && CASE_ON("rt_clear_rg16snorm")) ok &= test_int_clear_f("rt_clear_rg16snorm", VK_FORMAT_R16G16_SNORM, 4, 0x80017fffu, sn1);
      if (ok && CASE_ON("rt_clear_r32f")) ok &= test_int_clear_f("rt_clear_r32f", VK_FORMAT_R32_SFLOAT, 4, 0x3fc00000u, f15);
      if (ok && CASE_ON("rt_clear_rgba32f")) ok &= test_int_clear_f("rt_clear_rgba32f", VK_FORMAT_R32G32B32A32_SFLOAT, 16, 0x3fc00000u, f15);
      if (ok && CASE_ON("rt_clear_a8b8g8r8ui")) ok &= test_int_clear("rt_clear_a8b8g8r8ui", VK_FORMAT_A8B8G8R8_UINT_PACK32, 4, 0x073264c8u);
      if (ok && CASE_ON("rt_clear_a2b10g10r10ui")) ok &= test_int_clear("rt_clear_a2b10g10r10ui", VK_FORMAT_A2B10G10R10_UINT_PACK32, 4, 0xc32190c8u);
   }
   if (ok && CASE_ON("load_depth16")) { g_depfmt = VK_FORMAT_D16_UNORM; ok &= test_load("load_depth16", 0); g_depfmt = VK_FORMAT_D32_SFLOAT; }
   /* Source-engine/wined3d content: D24S8 depth LOAD (zs_format 2, 24-bit UNORM preload) and packed colour formats.
    * Explicit only: the golden dump sequence stays as it was. */
   if (ok && g_only && CASE_ON("load_depth24s8")) { g_depfmt = VK_FORMAT_D24_UNORM_S8_UINT; ok &= test_load("load_depth24s8", 0); g_depfmt = VK_FORMAT_D32_SFLOAT; }
   if (ok && g_only && CASE_ON("load_colour_argb8")) { g_colfmt = VK_FORMAT_A8B8G8R8_UNORM_PACK32; g_colbpp = 4; ok &= test_load("load_colour_argb8", 2); g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; g_colbpp = 4; }
   if (ok && CASE_ON("load_stencil")) ok &= test_load("load_stencil", 1);
   if (ok && CASE_ON("st_op_invert")) ok &= test_load("st_op_invert", 3);
   if (ok && CASE_ON("st_op_decwrap")) ok &= test_load("st_op_decwrap", 4);
   if (ok && CASE_ON("load_colour_f16")) { g_colfmt = VK_FORMAT_R16G16B16A16_SFLOAT; g_colbpp = 8; ok &= test_load("load_colour_f16", 2); g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; g_colbpp = 4; }
   if (ok && CASE_ON("load_colour_rgba8ui")) { g_colfmt = VK_FORMAT_R8G8B8A8_UINT; g_colbpp = 4; ok &= test_load("load_colour_rgba8ui", 2); g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; g_colbpp = 4; }   /* RAW-format preload (kinds 12..16) */
   if (ok && CASE_ON("load_colour_rg16sint")) { g_colfmt = VK_FORMAT_R16G16_SINT; g_colbpp = 4; g_clear_u = 1; ok &= test_load("load_colour_rg16sint", 2); g_clear_u = 0; g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; g_colbpp = 4; }   /* non-zero clear: a LOAD that writes zeros must fail */
   if (ok && CASE_ON("load_colour_rgba8snorm")) { g_colfmt = VK_FORMAT_R8G8B8A8_SNORM; g_colbpp = 4; ok &= test_load("load_colour_rgba8snorm", 2); g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; g_colbpp = 4; }   /* RAW-format preload (kinds 12..16) */
   if (ok && CASE_ON("load_colour_rgba16unorm")) { g_colfmt = VK_FORMAT_R16G16B16A16_UNORM; g_colbpp = 8; ok &= test_load("load_colour_rgba16unorm", 2); g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; g_colbpp = 4; }   /* RAW-format preload (kinds 12..16) */
   if (ok && CASE_ON("load_colour_r32f")) { g_colfmt = VK_FORMAT_R32_SFLOAT; g_colbpp = 4; ok &= test_load("load_colour_r32f", 2); g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; g_colbpp = 4; }   /* RAW-format preload (kinds 12..16) */
   if (ok && CASE_ON("load_colour_rgba16uint")) { g_colfmt = VK_FORMAT_R16G16B16A16_UINT; g_colbpp = 8; ok &= test_load("load_colour_rgba16uint", 2); g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; g_colbpp = 4; }   /* RAW-format preload (kinds 12..16) */
   if (ok && CASE_ON("load_colour_a2b10")) { g_colfmt = VK_FORMAT_A2B10G10R10_UNORM_PACK32; ok &= test_load("load_colour_a2b10", 2); g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; }
   if (ok && CASE_ON("load_colour_a1r5")) { g_colfmt = VK_FORMAT_A1R5G5B5_UNORM_PACK16; g_colbpp = 2; ok &= test_load("load_colour_a1r5", 2); g_colfmt = VK_FORMAT_R8G8B8A8_UNORM; g_colbpp = 4; }
   if (ok && CASE_ON("depth16")) { g_depfmt = VK_FORMAT_D16_UNORM; ok &= test_two(1); g_depfmt = VK_FORMAT_D32_SFLOAT; }
   if (ok && CASE_ON("depth32s8")) { g_depfmt = VK_FORMAT_D32_SFLOAT_S8_UINT; ok &= test_two(1); g_depfmt = VK_FORMAT_D32_SFLOAT; }
   if (ok && CASE_ON("stencil")) {
      ok &= test_stencil(VK_FORMAT_S8_UINT);
      ok &= test_stencil(VK_FORMAT_D32_SFLOAT_S8_UINT);
      ok &= test_stencil(VK_FORMAT_D24_UNORM_S8_UINT);
   }
   if (ok && CASE_ON("poly")) {
      ok &= test_poly("poly_line_tri", MODE_TRI, 1, 250, 1500, 128, 106);
      ok &= test_poly("poly_point_tri", MODE_TRI, 2, 1, 40, 128, 106);
      ok &= test_poly("poly_line_idx16", MODE_IDX16, 1, 250, 2500, 100, 130);
      ok &= test_poly("poly_line_idx32", MODE_IDX32, 1, 250, 2500, 100, 130);
      ok &= test_poly("poly_line_mdi", MODE_MDI, 1, 250, 5000, 100, 130);
      ok &= test_poly_dyn("poly_dyn_line_tri", MODE_TRI, 1, 250, 1500, 128, 106);
      ok &= test_poly_dyn("poly_dyn_point_tri", MODE_TRI, 2, 1, 40, 128, 106);
      ok &= test_poly_dyn("poly_dyn_line_idx16", MODE_IDX16, 1, 250, 2500, 100, 130);
   }
   if (ok && CASE_ON("idx16")) ok &= test_mode("idx16", MODE_IDX16, 16384.0, 0.5);
   if (ok && CASE_ON("idx32")) ok &= test_mode("idx32", MODE_IDX32, 16384.0, 0.5);
   if (ok && CASE_ON("mdi")) ok &= test_mode("mdi", MODE_MDI, 16384.0, 0.5);
   if (ok && g_only && CASE_ON("fl_bound")) ok &= test_fl_bound();
   if (ok && CASE_ON("scissor")) ok &= test_mode("scissor", MODE_SCISSOR, 8192.0, 0.5);
   if (ok && CASE_ON("viewport")) ok &= test_mode("viewport", MODE_VPORT, 8192.0, 0.5);
   if (ok && CASE_ON("multivp")) {
      if (g_feat.multiViewport) ok &= test_mode("multivp", MODE_MVP, 8192.0, 0.5);
      else printf("{\"test\":\"multivp\",\"skipped\":\"multiViewport not advertised\",\"ok\":true}\n");
   }
   if (ok && CASE_ON("degrade")) ok &= test_degrade("degrade");
   if (ok && CASE_ON("clearatt")) ok &= test_mode("clearatt", MODE_CLEARATT, 0, 0);
   if (ok && CASE_ON("clearquad")) ok &= test_mode("clearquad", MODE_CLEARQUAD, 0, 0);
   if (ok && CASE_ON("clearquad_zs")) { g_clearzs = 1; ok &= test_mode("clearquad_zs", MODE_CLEARQUAD, 0, 0); g_clearzs = 0; }
   if (ok && (CASE_ON("fx") || (g_only && !strncmp(g_only, "fx_", 3)))) ok &= test_fx();
   if (ok && CASE_ON("msaa_resolve4")) ok &= test_msaa("msaa_resolve4", 1);
   if (ok && CASE_ON("msaa_sample_shading")) ok &= test_msaa("msaa_sample_shading", 2);
   if (ok && g_only && CASE_ON("dxvk_frame")) ok &= test_dxvk_frame();   /* explicit only: timing bench */
   if (ok && g_only && CASE_ON("gs_passthrough")) ok &= test_gs_passthrough();
   if (ok && g_only && CASE_ON("gs_reject")) ok &= test_gs_reject();
   if (ok && g_only && CASE_ON("many_draws")) ok &= test_many();   /* explicit only: 50k-draw frames are too big for the golden dumps */
   if (ok && CASE_ON("share")) ok &= test_share();
   if (ok && CASE_ON("share")) ok &= test_share_dyn();
   if (ok && CASE_ON("share")) ok &= test_share_inst();
   if (ok && CASE_ON("share")) ok &= test_share_dirty();
   if (ok && g_only && CASE_ON("share_idx")) ok &= test_share_idx();   /* explicit only: not in the goldens */
   if (ok && CASE_ON("ring")) ok &= test_ring();
   if (ok && CASE_ON("occlusion")) ok &= test_occ();
   if (ok && CASE_ON("pushfs")) ok &= test_quad("pushfs", MODE_PUSHFS);
   if (ok && CASE_ON("ubo")) ok &= test_quad("ubo", MODE_UBO);
   if (ok && g_only && CASE_ON("material_ubo")) {
      g_material = g_hostread = 1;
      if (g_loop < 4) g_loop = 4;
      ok &= test_quad("material_ubo", MODE_UBO);
      g_material = g_hostread = 0;
   }
   if (ok && g_only && CASE_ON("material_ubo_template")) {
      g_material = g_material_template = g_hostread = 1;
      if (g_loop < 4) g_loop = 4;
      ok &= test_quad("material_ubo_template", MODE_UBO);
      g_material = g_material_template = g_hostread = 0;
   }
   if (ok && g_only && (CASE_ON("material_sparse") || CASE_ON("material_sparse_template"))) {
      g_material = g_material_sparse = g_hostread = 1;
      g_material_template = CASE_ON("material_sparse_template");
      if (g_loop < 4) g_loop = 4;
      ok &= test_quad(g_only, MODE_UBO);
      g_material = g_material_sparse = g_material_template = g_hostread = 0;
   }
   if (ok && g_only && CASE_ON("sets8")) ok &= test_quad("sets8", MODE_SETS8);   /* explicit only: the 8-set layout is not in the goldens */
   if (ok && CASE_ON("descupd")) ok &= test_quad("descupd", MODE_DESCUPD);
   if (ok && CASE_ON("texture")) ok &= test_quad("texture", MODE_TEX);
   if (ok && g_only && CASE_ON("view_format")) ok &= test_view_format();   /* explicit only: mutable-format views, not in the goldens */
   if (ok && g_only && CASE_ON("msaa_load_roundtrip")) ok &= load_roundtrip("msaa_load_roundtrip");
   if (ok && g_only && CASE_ON("msaa_load_resolve")) ok &= test_msaa_load("msaa_load_resolve");
   /* the row prints \`msaa_load_stencil_d24s8\` (the case adds the suffix): accept that name too, so --only with the
    * name the test prints selects it */
   if (ok && g_only && (CASE_ON("msaa_load_stencil") || CASE_ON("msaa_load_stencil_d24s8")))
      ok &= test_msaa_stencil_load("msaa_load_stencil", 5);
   if (ok && g_only && CASE_ON("msaa_load_stencil_s8")) ok &= test_msaa_stencil_load("msaa_load_stencil", 6);

   if (ok && g_only && CASE_ON(DS_PIXEL_CASE))
      ok &= test_d24s8_pixels(pd, (PFN_vkGetPhysicalDeviceImageFormatProperties)
                              gipa(inst, "vkGetPhysicalDeviceImageFormatProperties"));

   DeviceWaitIdle(dev);
   DestroyDevice(dev, NULL);
   DestroyInstance(inst, NULL);
   dlclose(lib);
   printf("{\"pass\":%s}\n", (ok && !g_fail) ? "true" : "false");
   return (ok && !g_fail) ? 0 : 1;
}
