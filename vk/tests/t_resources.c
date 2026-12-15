/* SPDX-License-Identifier: MIT */
/* M5+M7 end-to-end (offline, fake backend): buffer + image + view + sampler + memory + bind, descriptor set layout/pool/set,
 * vkUpdateDescriptorSets and vkUpdateDescriptorSetWithTemplate, then the packed descriptor bytes of the set are compared with the
 * packers' output. White-box: linked statically with the driver objects (build.sh), calls the entrypoints through
 * vk_icdGetInstanceProcAddr exactly like a loader would, and reads the set memory through the driver's own structs.
 *   t_resources            (needs MALI_BACKEND=fake and MALI_FAKE_GPU=v11|v13 in the environment). Exit 0 = pass. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "kbase_draw.h"
#include "kbase_cs.h"
#include "mali_image.h"
#include "mali_crc.h"
#include "mali_cs_emit.h"
#include "kbase_fb.h"
#include "mali_pipeline_layout.h"
#include "mali_queue.h"
#include "vk_buffer.h"
#include "genxml/v10_pack.h"
#include "lib/pan_encoder.h"

PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char *);
VKAPI_ATTR void VKAPI_CALL mali_CmdPipelineBarrier2(VkCommandBuffer, const VkDependencyInfo *);

static int g_fail;

/* Linked with -Wl,--wrap=memset: counts memset(NULL, _, 0), which is UB even for n == 0 (UBSan nonnull-attribute). */
extern void *__real_memset(void *, int, size_t);
static int g_null_memset;
void *__wrap_memset(void *p, int c, size_t n);
void *__wrap_memset(void *p, int c, size_t n)
{
   if (!p && !n)
      g_null_memset++;
   return __real_memset(p, c, n);
}
#define CHECK(c, ...)                                                                                                    \
   do {                                                                                                                  \
      if (!(c)) {                                                                                                        \
         printf("{\"fail\":\"%s:%d\",\"expr\":\"%s\",\"detail\":\"", __FILE__, __LINE__, #c);                           \
         printf("" __VA_ARGS__);                                                                                         \
         printf("\"}\n");                                                                                                \
         g_fail = 1;                                                                                                     \
         return 1;                                                                                                       \
      }                                                                                                                  \
   } while (0)

static VkInstance inst;
static VkDevice dev;
static PFN_vkVoidFunction (*gdpa)(VkDevice, const char *);
#define F(n) static PFN_vk##n p_##n;
#define LOAD(n) do { p_##n = (PFN_vk##n)gdpa(dev, "vk" #n); if (!p_##n) { printf("{\"fail\":\"missing vk" #n "\"}\n"); return 1; } } while (0)
F(CreateBuffer) F(DestroyBuffer) F(GetBufferMemoryRequirements) F(CreateImage) F(DestroyImage) F(GetImageMemoryRequirements)
F(CreateImageView) F(DestroyImageView) F(CreateSampler) F(DestroySampler) F(CreateBufferView) F(DestroyBufferView)
F(AllocateMemory) F(FreeMemory) F(BindBufferMemory) F(BindImageMemory) F(CreateDescriptorSetLayout) F(DestroyDescriptorSetLayout)
F(CreateDescriptorPool) F(DestroyDescriptorPool) F(AllocateDescriptorSets) F(FreeDescriptorSets) F(UpdateDescriptorSets)
F(CreateDescriptorUpdateTemplateKHR) F(DestroyDescriptorUpdateTemplateKHR) F(UpdateDescriptorSetWithTemplateKHR)
F(CreatePipelineLayout) F(DestroyPipelineLayout) F(DestroyDevice)

/* The five BC classes with UNORM/sRGB twins share decoded bytes. Check the
 * actual combined-sampler slot against the requested RGBA8 transfer function
 * and the plane address against the selected mip/layer of the same shadow. */
static int
test_bc_twin_views(VkPhysicalDevice pd, unsigned arch, VkDescriptorSet set, VkSampler sampler)
{
   static const struct {
      VkFormat pair[2];
      enum mali_bc_shader shader;
      unsigned mode;
   } cases[] = {
      {{VK_FORMAT_BC1_RGB_UNORM_BLOCK, VK_FORMAT_BC1_RGB_SRGB_BLOCK}, MALI_BC_BC1, 3},
      {{VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC1_RGBA_SRGB_BLOCK}, MALI_BC_BC1, 0},
      {{VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC2_SRGB_BLOCK}, MALI_BC_BC1, 1},
      {{VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK}, MALI_BC_BC1, 2},
      {{VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK}, MALI_BC_BC7, 0},
   };
   PFN_vkGetPhysicalDeviceImageFormatProperties query =
      (PFN_vkGetPhysicalDeviceImageFormatProperties)vk_icdGetInstanceProcAddr(inst, "vkGetPhysicalDeviceImageFormatProperties");
   struct mali_fmt rgba[2];
   CHECK(query && mali_format_get(arch, VK_FORMAT_R8G8B8A8_UNORM, &rgba[0]) &&
         mali_format_get(arch, VK_FORMAT_R8G8B8A8_SRGB, &rgba[1]) &&
         rgba[0].plane[0].hw != rgba[1].plane[0].hw, "distinct RGBA8 hardware formats");
   unsigned views = 0;
   for (unsigned f = 0; f < sizeof cases / sizeof *cases; f++) {
      for (unsigned base = 0; base < 2; base++) {
         VkImageCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
            .imageType = VK_IMAGE_TYPE_2D, .format = cases[f].pair[base], .extent = {20, 12, 1},
            .mipLevels = 2, .arrayLayers = 2, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
         };
         VkImageFormatProperties props;
         CHECK(query(pd, ci.format, ci.imageType, ci.tiling, ci.usage, ci.flags, &props) == VK_SUCCESS &&
               props.maxMipLevels >= 2 && props.maxArrayLayers >= 2 && props.maxExtent.width >= 20 &&
               props.maxExtent.height >= 12 && (props.sampleCounts & ci.samples), "mutable BC support %u", ci.format);
         VkImage image;
         CHECK(p_CreateImage(dev, &ci, NULL, &image) == VK_SUCCESS, "mutable BC image %u", ci.format);
         VkMemoryRequirements req;
         p_GetImageMemoryRequirements(dev, image, &req);
         CHECK(req.memoryTypeBits && req.alignment && req.size, "BC memory requirements");
         VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size + req.alignment};
         while (!(req.memoryTypeBits & (1u << ai.memoryTypeIndex))) ai.memoryTypeIndex++;
         VkDeviceMemory memory;
         CHECK(p_AllocateMemory(dev, &ai, NULL, &memory) == VK_SUCCESS, "BC memory");
         CHECK(p_BindImageMemory(dev, image, memory, req.alignment) == VK_SUCCESS, "BC bind");
         const struct mali_image *img = mali_image_from_handle(image);
         const struct mali_bc_layout *bc = &img->bc_lay;
         CHECK(img->bc && !img->native_view && bc->fmt->sh == cases[f].shader && bc->fmt->mode == cases[f].mode,
               "BC decoder %u", ci.format);
         const uint64_t expected_va = mali_memory_from_handle(memory)->bo.gpu_va + req.alignment +
            bc->shadow.base + bc->shadow.array_stride + bc->shadow.lv[1].off;
         for (unsigned srgb = 0; srgb < 2; srgb++) {
            VkImageViewCreateInfo vi = {
               .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
               .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = cases[f].pair[srgb],
               .components = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A},
               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 1, 1},
            };
            VkImageView view;
            CHECK(p_CreateImageView(dev, &vi, NULL, &view) == VK_SUCCESS, "BC view %u", vi.format);
            VkDescriptorImageInfo ii = {sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
               .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
            p_UpdateDescriptorSets(dev, 1, &w, 0, NULL);
            const struct mali_image_view *v = mali_image_view_from_handle(view);
            struct mali_hw_desc tex, plane;
            memcpy(&tex, mali_dset_from_handle(set)->cpu + 32, sizeof tex);
            CHECK((tex.w[0] >> 10) == rgba[srgb].plane[0].hw, "BC transfer image %u view %u", ci.format, vi.format);
            CHECK(tex.w[1] == (9u | (5u << 16)) && (tex.w[2] & 0xfff) == (2u | (1u << 3) | (3u << 9)),
                  "BC dimensions and BGRA swizzle");
            CHECK(v->payload_entries == 1 && ((uint64_t)tex.w[5] << 32 | tex.w[4]) == v->payload_va, "BC payload");
            memcpy(&plane, v->payload, sizeof plane);
            CHECK(((uint64_t)plane.w[3] << 32 | plane.w[2]) == expected_va && plane.w[4] == bc->shadow.lv[1].row,
                  "BC shared shadow mip and layer");
            p_DestroyImageView(dev, view, NULL);
            views++;
         }
         p_DestroyImage(dev, image, NULL);
         p_FreeMemory(dev, memory, NULL);
      }
   }
   printf("{\"test\":\"bc_twin_views\",\"views\":%u,\"ok\":true}\n", views);
   return 0;
}

static int
same(const void *a, const void *b, size_t n, const char *what)
{
   if (!memcmp(a, b, n)) return 0;
   const uint32_t *x = a, *y = b;
   printf("{\"fail\":\"bytes\",\"what\":\"%s\"", what);
   for (size_t i = 0; i < n / 4; i++)
      printf(",\"w%zu\":\"%08x/%08x\"", i, x[i], y[i]);
   printf("}\n");
   g_fail = 1;
   return 1;
}

/* Watch the submit thread's unlocks while the lock is still held. A waiter
 * must not see a queue fence with the NULL owner used for foreign imports. */
static _Thread_local struct {
   struct mali_device *device;
   struct mali_sync *signals;
   unsigned unlocks;
   bool missing_owner;
} observe;

extern int __real_pthread_mutex_unlock(pthread_mutex_t *);
int __wrap_pthread_mutex_unlock(pthread_mutex_t *);
int __wrap_pthread_mutex_unlock(pthread_mutex_t *mutex)
{
   if (observe.device && mutex == &observe.device->sync_lock) {
      observe.unlocks++;
      for (unsigned i = 0; i < 2; i++)
         if (observe.signals[i].fd >= 0 && observe.signals[i].owner != &observe.device->queue.vk)
            observe.missing_owner = true;
   }
   return __real_pthread_mutex_unlock(mutex);
}

/* Drive the queue callback directly on this otherwise idle device. The fake
 * backend returns an EFD_CLOEXEC eventfd. A submit-side dup drops that flag.
 * The signal imports and a present reader must outlive slot replacement. */
static int
test_present_fence_ownership(struct mali_device *md)
{
   /* Device creation can unwind before a runtime queue exists. */
   struct mali_device *partial = calloc(1, sizeof(*partial));
   CHECK(partial && mali_queue_device_init(partial) == VK_SUCCESS, "partial queue init");
   CHECK(partial->present_fence_fd == -1, "no owned fence before queue setup");
   mali_queue_device_finish(partial);
   free(partial);

   struct vk_queue *q = &md->queue.vk;
   CHECK(mali_queue_last_fence_dup(md) == -1, "new device has no present fence");
   struct mali_sync s[3];
   struct vk_sync_signal signals[3] = {0};
   for (unsigned i = 0; i < 3; i++) {
      CHECK(vk_sync_init(&md->vk, &s[i].vk, &mali_sync_type, 0, 0) == VK_SUCCESS, "init sync");
      signals[i].sync = &s[i].vk;
      signals[i].stage_mask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
   }
   struct vk_queue_submit submit = {.signal_count = 2, .signals = signals};
   observe.device = md;
   observe.signals = s;
   observe.unlocks = 0;
   observe.missing_owner = false;
   VkResult result = q->driver_submit(q, &submit);
   observe.device = NULL;
   observe.signals = NULL;
   CHECK(result == VK_SUCCESS, "first signal submit");
   CHECK(!observe.missing_owner && observe.unlocks && observe.unlocks <= 3,
         "publish owner with fd, two signals plus present, unlocks=%u", observe.unlocks);
   printf("{\"test\":\"queue_signal_publication\",\"signals\":2,\"unlocks\":%u,\"ok\":true}\n", observe.unlocks);
   int first = md->present_fence_fd;
   CHECK(first >= 0 && fcntl(first, F_GETFD) == FD_CLOEXEC, "retain fake backend fence flags");
   int reader = mali_queue_last_fence_dup(md);
   CHECK(reader >= 0 && reader != first && s[0].fd != first && s[1].fd != first &&
         s[0].fd != s[1].fd && s[0].owner == q && s[1].owner == q, "independent signal and reader handles");
   if (!getenv("MALI_FENCE_ALWAYS")) {
      struct vk_queue_submit empty = {0};
      CHECK(q->driver_submit(q, &empty) == VK_SUCCESS && md->present_fence_fd == first,
            "unfenced submit preserves present fence");
   }
   submit.signal_count = 1;
   submit.signals = &signals[2];
   CHECK(q->driver_submit(q, &submit) == VK_SUCCESS, "replacement signal submit");
   CHECK(fcntl(first, F_GETFD) == -1 && errno == EBADF, "old device handle released");
   CHECK(md->present_fence_fd != s[2].fd && fcntl(md->present_fence_fd, F_GETFD) == FD_CLOEXEC,
         "new device handle retained");
   int fds[] = {reader, s[0].fd, s[1].fd, s[2].fd, md->present_fence_fd};
   for (unsigned i = 0; i < 5; i++) {
      struct pollfd p = {.fd = fds[i], .events = POLLIN};
      CHECK(poll(&p, 1, 1000) == 1 && (p.revents & POLLIN), "live signalled fence %u", i);
   }
   close(reader);
   CHECK(vk_sync_import_sync_file(&md->vk, &s[0].vk, md->present_fence_fd) == VK_SUCCESS &&
         s[0].fd >= 0 && s[0].fd != md->present_fence_fd && !s[0].signaled && !s[0].owner,
         "foreign import clears previous queue owner");
   CHECK(vk_sync_import_sync_file(&md->vk, &s[1].vk, -1) == VK_SUCCESS &&
         s[1].fd < 0 && s[1].signaled && !s[1].owner, "signalled import clears previous queue owner");
   for (unsigned i = 0; i < 3; i++)
      vk_sync_finish(&md->vk, &s[i].vk);
   CHECK(fcntl(md->present_fence_fd, F_GETFD) == FD_CLOEXEC, "signal teardown preserves device handle");
   printf("{\"test\":\"present_fence_ownership\",\"ok\":true}\n");
   return 0;
}

static int
test_block_texel_view_objects(VkPhysicalDevice pd, unsigned arch)
{
   PFN_vkGetPhysicalDeviceFormatProperties get_fmt =
      (PFN_vkGetPhysicalDeviceFormatProperties)vk_icdGetInstanceProcAddr(inst, "vkGetPhysicalDeviceFormatProperties");
   PFN_vkGetPhysicalDeviceImageFormatProperties get_image_fmt =
      (PFN_vkGetPhysicalDeviceImageFormatProperties)vk_icdGetInstanceProcAddr(inst, "vkGetPhysicalDeviceImageFormatProperties");
   CHECK(get_fmt && get_image_fmt, "block view format queries");
   /* Individual format queries permit ETC2/EAC use without enabling the
    * aggregate textureCompressionETC2 feature. Raw views require both flags,
    * one mip and one layer; no maintenance6 multiple-layer property is needed.
    * The clump codes are Generic Plane encodings from Mesa's v10.xml. */
   const struct { VkFormat image, raw; unsigned bytes, clump; } formats[] = {
      { VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, VK_FORMAT_R32G32_UINT, 8, 32 },
      { VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK, VK_FORMAT_R32G32_UINT, 8, 32 },
      { VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK, VK_FORMAT_R32G32_UINT, 8, 38 },
      { VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK, VK_FORMAT_R32G32_UINT, 8, 38 },
      { VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, VK_FORMAT_R32G32B32A32_UINT, 16, 37 },
      { VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK, VK_FORMAT_R32G32B32A32_UINT, 16, 37 },
      { VK_FORMAT_EAC_R11_UNORM_BLOCK, VK_FORMAT_R32G32_UINT, 8, 33 },
      { VK_FORMAT_EAC_R11_SNORM_BLOCK, VK_FORMAT_R32G32_UINT, 8, 34 },
      { VK_FORMAT_EAC_R11G11_UNORM_BLOCK, VK_FORMAT_R32G32B32A32_UINT, 16, 35 },
      { VK_FORMAT_EAC_R11G11_SNORM_BLOCK, VK_FORMAT_R32G32B32A32_UINT, 16, 36 },
   };
   const VkImageViewType types[] = { VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_3D };
   const struct { unsigned level, w, h, z, blocks_x, blocks_y; } cases[] = {
      { 0, 67, 39, 9, 17, 10 }, { 1, 33, 19, 4, 9, 5 },
      { 2, 16, 9, 2, 4, 3 }, { 5, 2, 1, 1, 1, 1 },
   };
   VkDescriptorSetLayoutBinding binding = {
      .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
   };
   VkDescriptorSetLayoutCreateInfo lci = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding,
   };
   VkDescriptorSetLayout layout;
   CHECK(p_CreateDescriptorSetLayout(dev, &lci, NULL, &layout) == VK_SUCCESS, "block view descriptor layout");
   VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1 };
   VkDescriptorPoolCreateInfo pci = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps,
   };
   VkDescriptorPool pool;
   CHECK(p_CreateDescriptorPool(dev, &pci, NULL, &pool) == VK_SUCCESS, "block view descriptor pool");
   VkDescriptorSetAllocateInfo sai = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
      .descriptorSetCount = 1, .pSetLayouts = &layout,
   };
   VkDescriptorSet set;
   CHECK(p_AllocateDescriptorSets(dev, &sai, &set) == VK_SUCCESS, "block view descriptor set");
   unsigned views = 0;
   for (unsigned f = 0; f < sizeof(formats) / sizeof(formats[0]); f++) {
      const VkFormat pair[] = { formats[f].image, formats[f].raw };
      for (unsigned raw = 0; raw < 2; raw++) {
         VkFormatProperties props;
         get_fmt(pd, pair[raw], &props);
         const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
         CHECK((props.optimalTilingFeatures & needed) == needed, "block view format %u/%u features", f, raw);
      }
      for (unsigned t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
         const bool volume = types[t] == VK_IMAGE_VIEW_TYPE_3D;
         VkImageCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT,
            .imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = formats[f].image,
            .extent = {67, 39, volume ? 9 : 1}, .mipLevels = 6, .arrayLayers = volume ? 1 : 2,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         };
         VkImageFormatProperties props;
         CHECK(get_image_fmt(pd, ci.format, ci.imageType, ci.tiling, ci.usage, ci.flags, &props) == VK_SUCCESS,
               "block image support format %u type %u", f, t);
         CHECK(props.maxExtent.width >= ci.extent.width && props.maxExtent.height >= ci.extent.height &&
               props.maxExtent.depth >= ci.extent.depth && props.maxMipLevels >= ci.mipLevels &&
               props.maxArrayLayers >= ci.arrayLayers && (props.sampleCounts & ci.samples), "block image limits %u/%u", f, t);
         VkImage image;
         CHECK(p_CreateImage(dev, &ci, NULL, &image) == VK_SUCCESS, "block image %u/%u", f, t);
         VkMemoryRequirements req;
         p_GetImageMemoryRequirements(dev, image, &req);
         CHECK(req.size && req.alignment && req.memoryTypeBits && req.size <= props.maxResourceSize, "block image requirements");
         uint32_t memory_type = 0;
         while (!(req.memoryTypeBits & (1u << memory_type))) memory_type++;
         /* A nonzero binding offset and second array layer catch accidental
          * use of allocation, image, or shadow bases in the view payload. */
         VkMemoryAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.alignment + req.size,
            .memoryTypeIndex = memory_type,
         };
         VkDeviceMemory memory;
         CHECK(p_AllocateMemory(dev, &ai, NULL, &memory) == VK_SUCCESS, "block image memory");
         CHECK(p_BindImageMemory(dev, image, memory, req.alignment) == VK_SUCCESS, "block image bind");
         const struct mali_image *img = mali_image_from_handle(image);
         const struct mali_plane_layout *p = &img->lay.plane[0];
         const uint64_t image_va = mali_memory_from_handle(memory)->bo.gpu_va + req.alignment;
         CHECK(img->va == image_va && p->bs == formats[f].bytes && p->bw == 4 && p->bh == 4, "native block image layout");
         for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            const unsigned layer = volume ? 0 : 1;
            const struct mali_slice *slice = &p->slice[cases[c].level];
            const uint64_t expected_va = image_va + p->offset + slice->offset + layer * p->array_stride;
            const uint32_t pixels = (cases[c].w - 1) | ((cases[c].h - 1) << 16);
            const uint32_t blocks = (cases[c].blocks_x - 1) | ((cases[c].blocks_y - 1) << 16);
            VkImageView handles[2];
            struct mali_hw_desc planes[2];
            for (unsigned raw = 0; raw < 2; raw++) {
               VkImageViewCreateInfo vci = {
                  .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = types[t], .format = pair[raw],
                  .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, cases[c].level, 1, layer, 1 },
               };
               CHECK(p_CreateImageView(dev, &vci, NULL, &handles[raw]) == VK_SUCCESS, "block view %u/%u/%u/%u", f, t, c, raw);
               const struct mali_image_view *v = mali_image_view_from_handle(handles[raw]);
               struct mali_fmt fmt;
               CHECK(mali_format_get(arch, pair[raw], &fmt), "block view hardware format");
               CHECK(v->vd.format == pair[raw] && v->vd.base_level == cases[c].level && v->vd.base_layer == layer &&
                     v->vd.levels == 1 && v->vd.layers == 1 && v->payload_entries == 1, "block view selection %u/%u/%u/%u", f, t, c, raw);
               const struct mali_hw_desc *tex = &v->tex;
               CHECK(tex->w[1] == (raw ? blocks : pixels), "block view dimensions %u/%u/%u/%u: %08x", f, t, c, raw, tex->w[1]);
               CHECK((tex->w[0] >> 10) == fmt.plane[0].hw && ((tex->w[0] >> 4) & 7) == (volume ? 3 : 2),
                     "block view texture format/type %u/%u/%u/%u", f, t, c, raw);
               CHECK(tex->w[6] == 0 && tex->w[7] == (volume ? cases[c].z - 1 : 0), "block view array/depth extent");
               CHECK(!!(tex->w[2] & (1u << 12)) == (!raw || img->lay.d.tiled), "block view texel interleave");
               CHECK(((uint64_t)tex->w[5] << 32 | tex->w[4]) == v->payload_va, "block view payload pointer");
               memcpy(&planes[raw], v->payload, sizeof(planes[raw]));
               const uint32_t *words = planes[raw].w;
               CHECK((words[0] >> 24) == (raw ? (formats[f].bytes == 8 ? 3 : 4) : formats[f].clump), "block view plane format");
               CHECK(((uint64_t)words[3] << 32 | words[2]) == expected_va, "block view native subresource address");
               /* These small images fit the fields shared by v10/v11/v13;
                * v11+ size/stride high bits are zero. */
               CHECK(words[1] == slice->size && words[4] == slice->row_stride &&
                     words[6] == (volume ? slice->surface_stride : 0) &&
                     words[7] == pixels, "block view native plane geometry");
               VkDescriptorImageInfo ii = { VK_NULL_HANDLE, handles[raw], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
               VkWriteDescriptorSet write = {
                  .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii,
               };
               p_UpdateDescriptorSets(dev, 1, &write, 0, NULL);
               if (same(mali_dset_from_handle(set)->cpu, tex, sizeof(*tex), "block view sampled descriptor")) return 1;
               views++;
            }
            CHECK(!memcmp(&planes[0].w[1], &planes[1].w[1], 7 * sizeof(uint32_t)), "native/raw plane layout equality");
            p_DestroyImageView(dev, handles[1], NULL);
            p_DestroyImageView(dev, handles[0], NULL);
         }
         p_DestroyImage(dev, image, NULL);
         p_FreeMemory(dev, memory, NULL);
      }
   }
   p_DestroyDescriptorPool(dev, pool, NULL);
   p_DestroyDescriptorSetLayout(dev, layout, NULL);
   printf("{\"test\":\"block_texel_view_objects\",\"views\":%u,\"ok\":true}\n", views);
   return 0;
}

static int
run(void)
{
   PFN_vkCreateInstance ci = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(NULL, "vkCreateInstance");
   /* BLOCK_TEXEL_VIEW_COMPATIBLE is core in Vulkan 1.1. */
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   CHECK(ci(&ici, NULL, &inst) == VK_SUCCESS, "instance");
   PFN_vkEnumeratePhysicalDevices en = (PFN_vkEnumeratePhysicalDevices)vk_icdGetInstanceProcAddr(inst, "vkEnumeratePhysicalDevices");
   uint32_t n = 1;
   VkPhysicalDevice pd;
   CHECK(en(inst, &n, &pd) == VK_SUCCESS && n == 1, "no device (MALI_BACKEND=fake?)");
   PFN_vkCreateDevice cd = (PFN_vkCreateDevice)vk_icdGetInstanceProcAddr(inst, "vkCreateDevice");
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
   const char *exts[] = {"VK_KHR_descriptor_update_template"};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 1, .ppEnabledExtensionNames = exts};
   VkPhysicalDeviceFeatures enabled = {.textureCompressionBC = VK_TRUE};
   dci.pEnabledFeatures = &enabled;
   CHECK(cd(pd, &dci, NULL, &dev) == VK_SUCCESS, "device");
   gdpa = (PFN_vkVoidFunction(*)(VkDevice, const char *))vk_icdGetInstanceProcAddr(inst, "vkGetDeviceProcAddr");
   LOAD(CreateBuffer); LOAD(DestroyBuffer); LOAD(GetBufferMemoryRequirements); LOAD(CreateImage); LOAD(DestroyImage);
   LOAD(GetImageMemoryRequirements); LOAD(CreateImageView); LOAD(DestroyImageView); LOAD(CreateSampler); LOAD(DestroySampler);
   LOAD(CreateBufferView); LOAD(DestroyBufferView); LOAD(AllocateMemory); LOAD(FreeMemory); LOAD(BindBufferMemory);
   LOAD(BindImageMemory); LOAD(CreateDescriptorSetLayout); LOAD(DestroyDescriptorSetLayout); LOAD(CreateDescriptorPool);
   LOAD(DestroyDescriptorPool); LOAD(AllocateDescriptorSets); LOAD(FreeDescriptorSets); LOAD(UpdateDescriptorSets);
   LOAD(CreateDescriptorUpdateTemplateKHR); LOAD(DestroyDescriptorUpdateTemplateKHR); LOAD(UpdateDescriptorSetWithTemplateKHR);
   LOAD(CreatePipelineLayout); LOAD(DestroyPipelineLayout); LOAD(DestroyDevice);
   struct mali_device *md = mali_device_from_handle(dev);
   if (test_present_fence_ownership(md)) return 1;
   const unsigned arch = mali_device_pdev(md)->gpu.arch_major;
   if (test_block_texel_view_objects(pd, arch)) return 1;

   /* buffer */
   VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
   VkBuffer buf;
   CHECK(p_CreateBuffer(dev, &bci, NULL, &buf) == VK_SUCCESS, "buffer");
   VkMemoryRequirements br, ir;
   p_GetBufferMemoryRequirements(dev, buf, &br);
   CHECK(br.size == 4096 && br.alignment >= 256 && br.memoryTypeBits == 3, "buffer reqs %llu/%llu/%x", (unsigned long long)br.size,
         (unsigned long long)br.alignment, br.memoryTypeBits);
   /* image */
   VkImageCreateInfo ici2 = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                             .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {8, 8, 1}, .mipLevels = 1, .arrayLayers = 1,
                             .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                             .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
   VkImage img;
   CHECK(p_CreateImage(dev, &ici2, NULL, &img) == VK_SUCCESS, "image");
   p_GetImageMemoryRequirements(dev, img, &ir);
   CHECK(ir.size >= 8 * 8 * 4 && ir.alignment >= 64, "image reqs %llu", (unsigned long long)ir.size);
   /* memory + bind */
   uint64_t img_off = (br.size + ir.alignment - 1) & ~(ir.alignment - 1);
   VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = img_off + ir.size, .memoryTypeIndex = 0};
   VkDeviceMemory mem;
   CHECK(p_AllocateMemory(dev, &mai, NULL, &mem) == VK_SUCCESS, "memory");
   CHECK(p_BindBufferMemory(dev, buf, mem, 0) == VK_SUCCESS, "bind buffer");
   CHECK(p_BindImageMemory(dev, img, mem, img_off) == VK_SUCCESS, "bind image");
   {
      VkImage crc_image;
      VkImageCreateInfo crc_ci = ici2;
      crc_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      VkMemoryAllocateInfo cmai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 16384, .memoryTypeIndex = 0};
      VkDeviceMemory cmem;
      CHECK(p_AllocateMemory(dev, &cmai, NULL, &cmem) == VK_SUCCESS, "CRC memory");
      unsigned before = mali_fake_live_bos(md->kdev);
      CHECK(p_CreateImage(dev, &crc_ci, NULL, &crc_image) == VK_SUCCESS, "CRC image");
      CHECK(p_BindImageMemory(dev, crc_image, cmem, 0) == VK_SUCCESS, "bind CRC image");
      struct mali_image *crc_img = mali_image_from_handle(crc_image);
      const char *crc_env = getenv("MALI_CRC");
      bool expected = crc_env && !strcmp(crc_env, "1") && (arch == 10 || arch == 11);
      CHECK(crc_img->crc_have == expected, "CRC allocation switch");
      CHECK(mali_fake_live_bos(md->kdev) == before + (unsigned)expected, "CRC BO count after bind");
      if (expected)
         CHECK(crc_img->crc_bo.cpu && crc_img->crc_bo.size >= 192 && crc_img->crc_row_stride == 64,
               "CRC BO layout");
      if (expected && !strcmp(crc_env, "1")) {
         struct mali_env env = {.arch = arch, .tile_log2 = 10};
         struct mali_frame frame = {.width = 8, .height = 8, .area = {0, 0, 8, 8},
                                    .has_colour = true, .samples = 1};
         frame.colour.va = crc_img->va;
         frame.colour.row_stride = 32;
         frame.colour.store = true;
         frame.colour.crc_va = crc_img->crc_bo.gpu_va;
         frame.colour.crc_row_stride = crc_img->crc_row_stride;
         frame.colour.crc_state = crc_img->crc_state;
         uint8_t fbd[KB_FB_DESC_SIZE_ZS];
         uint32_t flags;
         CHECK(!mali_render_pack_fbd(&env, &frame, fbd, 0, 0), "CRC before barrier pack");
         memcpy(&flags, fbd + 12 * 4, sizeof flags);
         CHECK((flags & (3u << 30)) == (3u << 30), "CRC before barrier");
         VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = crc_image};
         VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                 .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
         mali_CmdPipelineBarrier2(VK_NULL_HANDLE, &dep);
         CHECK(!mali_render_pack_fbd(&env, &frame, fbd, 0, 0), "CRC after barrier pack");
         memcpy(&flags, fbd + 12 * 4, sizeof flags);
         CHECK((flags & (3u << 30)) == (3u << 30), "CRC survives UNDEFINED barrier");
      }
      p_DestroyImage(dev, crc_image, NULL);
      CHECK(mali_fake_live_bos(md->kdev) == before, "CRC BO released with image");
       VkExternalMemoryImageCreateInfo external = {
          .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
          .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
       };
       for (unsigned k = 0; k < 11; k++) {
         VkImageCreateInfo bad = crc_ci;
         if (k == 0) bad.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
         if (k == 1) bad.usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
         if (k == 2) bad.tiling = VK_IMAGE_TILING_LINEAR;
         if (k == 3) bad.flags |= VK_IMAGE_CREATE_ALIAS_BIT;
          if (k == 4) bad.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
          if (k == 5) bad.samples = VK_SAMPLE_COUNT_4_BIT;
          if (k == 6) bad.arrayLayers = 2;
          if (k == 7) bad.mipLevels = 2;
          if (k == 8) bad.pNext = &external;
          if (k == 9) bad.format = VK_FORMAT_R16G16B16A16_SFLOAT;
          if (k == 10) bad.format = VK_FORMAT_R8_UNORM;
         CHECK(p_CreateImage(dev, &bad, NULL, &crc_image) == VK_SUCCESS, "ineligible image %u", k);
         CHECK(p_BindImageMemory(dev, crc_image, cmem, 0) == VK_SUCCESS, "bind ineligible %u", k);
         CHECK(!mali_image_from_handle(crc_image)->crc_have, "CRC ineligible %u", k);
         p_DestroyImage(dev, crc_image, NULL);
      }
      CHECK(mali_fake_live_bos(md->kdev) == before, "ineligible images leaked BO");
      if (expected) {
         VkBuffer alias;
         CHECK(p_CreateBuffer(dev, &bci, NULL, &alias) == VK_SUCCESS, "alias buffer");
         CHECK(p_BindBufferMemory(dev, alias, cmem, 0) == VK_SUCCESS, "bind buffer first");
         CHECK(p_CreateImage(dev, &crc_ci, NULL, &crc_image) == VK_SUCCESS, "image after buffer");
         CHECK(p_BindImageMemory(dev, crc_image, cmem, 0) == VK_SUCCESS, "bind overlapping image");
         CHECK(!mali_image_from_handle(crc_image)->crc_have, "prior overlapping buffer disables CRC");
          p_DestroyImage(dev, crc_image, NULL);
          p_DestroyBuffer(dev, alias, NULL);
          CHECK(p_CreateBuffer(dev, &bci, NULL, &alias) == VK_SUCCESS, "prior disjoint buffer");
          CHECK(p_BindBufferMemory(dev, alias, cmem, 4096) == VK_SUCCESS, "bind prior disjoint buffer");
          CHECK(p_CreateImage(dev, &crc_ci, NULL, &crc_image) == VK_SUCCESS, "image after disjoint buffer");
          CHECK(p_BindImageMemory(dev, crc_image, cmem, 0) == VK_SUCCESS, "bind image disjoint");
          CHECK(mali_image_from_handle(crc_image)->crc_have, "prior disjoint buffer retains CRC");
          p_DestroyImage(dev, crc_image, NULL);
          p_DestroyBuffer(dev, alias, NULL);
         CHECK(p_CreateImage(dev, &crc_ci, NULL, &crc_image) == VK_SUCCESS, "image before buffer");
         CHECK(p_BindImageMemory(dev, crc_image, cmem, 0) == VK_SUCCESS, "bind image first");
         CHECK(mali_image_from_handle(crc_image)->crc_have, "unaliased image gets CRC");
         struct mali_image *aliased = mali_image_from_handle(crc_image);
         struct mali_env env = {.arch = arch, .tile_log2 = 10};
         struct mali_frame frame = {.width = 8, .height = 8, .area = {0, 0, 8, 8},
                                    .has_colour = true, .samples = 1};
         frame.colour.va = aliased->va; frame.colour.row_stride = 32; frame.colour.store = true;
         frame.colour.crc_va = aliased->crc_bo.gpu_va;
         frame.colour.crc_row_stride = aliased->crc_row_stride; frame.colour.crc_state = aliased->crc_state;
         uint8_t fbd[KB_FB_DESC_SIZE_ZS]; uint32_t flags;
         CHECK(!mali_render_pack_fbd(&env, &frame, fbd, 0, 0), "alias baseline pack");
         memcpy(&flags, fbd + 12 * 4, sizeof flags);
         CHECK((flags & (3u << 30)) == (3u << 30), "alias baseline CRC read/write");
         CHECK(p_CreateBuffer(dev, &bci, NULL, &alias) == VK_SUCCESS, "later alias buffer");
         CHECK(p_BindBufferMemory(dev, alias, cmem, 4096) == VK_SUCCESS, "bind disjoint buffer");
         CHECK(!atomic_load(&mali_image_from_handle(crc_image)->crc_state->dead), "disjoint buffer keeps CRC");
         p_DestroyBuffer(dev, alias, NULL);
         CHECK(p_CreateBuffer(dev, &bci, NULL, &alias) == VK_SUCCESS, "overlap buffer");
         CHECK(p_BindBufferMemory(dev, alias, cmem, 0) == VK_SUCCESS, "bind later overlap");
         CHECK(atomic_load(&mali_image_from_handle(crc_image)->crc_state->dead), "later buffer kills CRC");
         CHECK(!mali_render_pack_fbd(&env, &frame, fbd, 0, 0), "alias post-write pack");
         memcpy(&flags, fbd + 12 * 4, sizeof flags);
         CHECK(!(flags & (3u << 30)), "alias disables subsequent CRC read/write");
         if (getenv("MALI_PROF")) {
            FILE *counter = tmpfile(); int saved = dup(STDERR_FILENO);
            CHECK(counter && saved >= 0, "alias counter capture");
            if (counter && saved >= 0) {
               fflush(stderr); dup2(fileno(counter), STDERR_FILENO); mali_crc_dead_print();
               fflush(stderr); dup2(saved, STDERR_FILENO); close(saved);
               rewind(counter); char line[1024] = {0}; if (!fgets(line, sizeof line, counter)) line[0] = '\0';
               CHECK(strstr(line, "dead_by_alias=1"), "one alias death: %s", line);
               fclose(counter);
            }
         }
         p_DestroyBuffer(dev, alias, NULL);
         p_DestroyImage(dev, crc_image, NULL);
      }
      p_FreeMemory(dev, cmem, NULL);
   }
   struct mali_memory *mm = mali_memory_from_handle(mem);
   struct mali_buffer *mb = mali_buffer_from_handle(buf);
   CHECK(mb->vk.device_address == mm->bo.gpu_va, "buffer va");
   CHECK(mali_image_from_handle(img)->va == mm->bo.gpu_va + img_off, "image va");
   /* F (#240): Vulkan 1.4 moves the usage mask into VkBufferUsageFlags2CreateInfoKHR, and VkBufferCreateInfo::usage must
    * then be 0. The front end reads vk.usage for every usage decision (INDIRECT: host touch at bind time, indirect memory
    * types), so a chain-only buffer must still record INDIRECT. */
   VkBufferUsageFlags2CreateInfoKHR u2ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR,
                                            .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
   VkBufferCreateInfo u2bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096, .pNext = &u2ci,
                               .usage = 0, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
   VkBuffer u2buf;
   CHECK(p_CreateBuffer(dev, &u2bci, NULL, &u2buf) == VK_SUCCESS, "chain-only usage buffer");
   const VkBufferUsageFlags u2 = mali_buffer_from_handle(u2buf)->vk.usage;
   CHECK(u2 & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, "VkBufferUsageFlags2CreateInfoKHR ignored: usage %08x", u2);
   CHECK(u2 & VK_BUFFER_USAGE_TRANSFER_SRC_BIT, "chain-only TRANSFER_SRC lost: usage %08x", u2);
   p_DestroyBuffer(dev, u2buf, NULL);
   /* negative control: the bit must come from the mask, not from "any chain is indirect" */
   u2ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
   CHECK(p_CreateBuffer(dev, &u2bci, NULL, &u2buf) == VK_SUCCESS, "chain-only TRANSFER_SRC buffer");
   CHECK(!(mali_buffer_from_handle(u2buf)->vk.usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT),
         "a chain-only TRANSFER_SRC buffer gained INDIRECT");
   p_DestroyBuffer(dev, u2buf, NULL);
   /* view, sampler, texel buffer view */
   VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = VK_FORMAT_R8G8B8A8_UNORM,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   VkImageView view;
   CHECK(p_CreateImageView(dev, &vci, NULL, &view) == VK_SUCCESS, "view");
   VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = VK_LOD_CLAMP_NONE};
   VkSampler smp;
   CHECK(p_CreateSampler(dev, &sci, NULL, &smp) == VK_SUCCESS, "sampler");
   VkBufferViewCreateInfo bvci = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buf,
                                  .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 256, .range = 1024};
   VkBufferView bview;
   CHECK(p_CreateBufferView(dev, &bvci, NULL, &bview) == VK_SUCCESS, "buffer view");

   /* layout: 0 UBO, 1 combined image sampler, 2 storage buffer, 3 uniform texel buffer */
   VkDescriptorSetLayoutBinding lb[4] = {
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL},
      {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_ALL, NULL},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL},
      {3, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL},
   };
   VkDescriptorSetLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = lb};
   VkDescriptorSetLayout dsl;
   CHECK(p_CreateDescriptorSetLayout(dev, &lci, NULL, &dsl) == VK_SUCCESS, "dsl");
   VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
   VkPipelineLayout pl;
   CHECK(p_CreatePipelineLayout(dev, &plci, NULL, &pl) == VK_SUCCESS, "pipeline layout");
   struct mali_flat_layout fl;
   CHECK(mali_pipeline_layout_flatten(vk_pipeline_layout_from_handle(pl), &fl) == VK_SUCCESS && fl.c.nsets == 1 &&
            fl.c.set[0].slot_count == 5, "flatten slots=%u", fl.c.set[0].slot_count);
   VkDescriptorPoolSize ps[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
                                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 2}};
   VkDescriptorPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 2, .poolSizeCount = 4, .pPoolSizes = ps};
   VkDescriptorPool pool;
   CHECK(p_CreateDescriptorPool(dev, &pci, NULL, &pool) == VK_SUCCESS, "pool");
   VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                      .descriptorSetCount = 1, .pSetLayouts = &dsl};
   VkDescriptorSet set;
   CHECK(p_AllocateDescriptorSets(dev, &dai, &set) == VK_SUCCESS, "set");
   if (test_bc_twin_views(pd, arch, set, smp)) return 1;

   {  /* zero-capacity pool + zero-binding layout: alloc_set must not memset(NULL, 0, 0) */
      VkDescriptorSetLayoutCreateInfo elci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      VkDescriptorSetLayout edsl;
      CHECK(p_CreateDescriptorSetLayout(dev, &elci, NULL, &edsl) == VK_SUCCESS, "empty dsl");
      VkDescriptorPoolCreateInfo epci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1};
      VkDescriptorPool epool;
      CHECK(p_CreateDescriptorPool(dev, &epci, NULL, &epool) == VK_SUCCESS, "empty pool");
      VkDescriptorSetAllocateInfo edai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = epool,
                                          .descriptorSetCount = 1, .pSetLayouts = &edsl};
      VkDescriptorSet eset;
      int before = g_null_memset;
      CHECK(p_AllocateDescriptorSets(dev, &edai, &eset) == VK_SUCCESS, "empty set");
      CHECK(g_null_memset == before, "memset(NULL,0,0) in alloc_set");
      p_DestroyDescriptorPool(dev, epool, NULL);
      p_DestroyDescriptorSetLayout(dev, edsl, NULL);
   }

   VkDescriptorBufferInfo bi0 = {buf, 256, 512}, bi2 = {buf, 1024, VK_WHOLE_SIZE};
   VkDescriptorImageInfo ii = {smp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
   VkWriteDescriptorSet w[4] = {
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
       .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi0},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
       .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1,
       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi2},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 3, .descriptorCount = 1,
       .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, .pTexelBufferView = &bview},
   };
   p_UpdateDescriptorSets(dev, 4, w, 0, NULL);

   /* expected bytes, built independently of the set */
   struct mali_dset *s = mali_dset_from_handle(set);
   const uint64_t va = mm->bo.gpu_va;
   struct mali_hw_desc e[5], tex_e;
   mali_pack_buffer(arch, &e[0], va + 256, 512);
   struct mali_image_view *iv = mali_image_view_from_handle(view);
   CHECK(mali_image_view_desc(view, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &tex_e) == 0, "view desc");
   CHECK(iv->payload_va != 0 && tex_e.w[4] == (uint32_t)iv->payload_va, "texture payload pointer");
   e[1] = tex_e;
   /* M5 sampler = libkbase's nearest/clamp sampler (mali_pack_sampler) plus maxLod (word 1). Bit 21 (round-to-nearest-even) is
    * NOT set for NEAREST/NEAREST and bit 26 (clamp integer array indices) is never set (audit-descriptors.md #4,
    * panvk_vX_sampler.c:112-118): the two bits are the whole difference to libkbase's reference. */
   struct mali_hw_desc ks;
   mali_pack_sampler(arch, &ks, 1, 1, 9);
   e[2] = mali_sampler_from_handle(smp)->hw;
   CHECK(!(e[2].w[0] & ((1u << 21) | (1u << 26))), "sampler word0 %08x: NEAREST clears 21, 26 stays clear", e[2].w[0]);
   CHECK((e[2].w[0] & ~((1u << 21) | (1u << 26))) == (ks.w[0] & ~((1u << 21) | (1u << 26))),
         "sampler word0 %08x vs %08x outside those two bits", e[2].w[0], ks.w[0]);
   CHECK(!memcmp(&e[2].w[2], &ks.w[2], 24), "sampler tail");
   mali_pack_buffer(arch, &e[3], va + 1024, 4096 - 1024);
   struct mali_fmt f;
   CHECK(mali_format_get(arch, VK_FORMAT_R32G32B32A32_SFLOAT, &f), "fmt");
   mali_pack_texel_buffer(&e[4], &f, va + 256, 1024);
   CHECK(s->layout->slot_count == 5, "slot_count");
   /* slots: 0 UBO, 1-2 texture + sampler, 3 SSBO, 4 texel buffer */
   if (same(s->cpu + 0 * 32, &e[0], 32, "ubo")) return 1;
   if (same(s->cpu + 1 * 32, &e[1], 32, "texture")) return 1;
   if (same(s->cpu + 2 * 32, &e[2], 32, "sampler")) return 1;
   if (same(s->cpu + 3 * 32, &e[3], 32, "ssbo whole-size")) return 1;
   if (same(s->cpu + 4 * 32, &e[4], 32, "texel buffer")) return 1;
   /* spot checks on literal bytes: buffer descriptor = size, va; texture is a 2D RGBA8 8x8 */
   const uint32_t *u = (const uint32_t *)s->cpu;
   CHECK(u[1] == 512 && u[2] == (uint32_t)(va + 256) && u[3] == (uint32_t)((va + 256) >> 32), "ubo literal %u", u[1]);
   CHECK(((const uint32_t *)(s->cpu + 4 * 32))[4] == 16 && ((const uint32_t *)(s->cpu + 4 * 32))[1] == 1024, "texel literal");
   CHECK(s->va != 0 && s->cpu != NULL, "set memory");

   /* template: rewrite everything with different offsets, compare with a plain update of the same values */
   struct {
      VkDescriptorBufferInfo ubo, ssbo;
      VkDescriptorImageInfo img;
   } td = {{buf, 512, 256}, {buf, 2048, 128}, ii};
   VkDescriptorUpdateTemplateEntry te[3] = {
      {0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, offsetof(__typeof__(td), ubo), sizeof(VkDescriptorBufferInfo)},
      {1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, offsetof(__typeof__(td), img), sizeof(VkDescriptorImageInfo)},
      {2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(__typeof__(td), ssbo), sizeof(VkDescriptorBufferInfo)},
   };
   VkDescriptorUpdateTemplateCreateInfo tci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
      .descriptorUpdateEntryCount = 3, .pDescriptorUpdateEntries = te,
      .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, .descriptorSetLayout = dsl};
   VkDescriptorUpdateTemplate tpl;
   CHECK(p_CreateDescriptorUpdateTemplateKHR(dev, &tci, NULL, &tpl) == VK_SUCCESS, "template");
   p_UpdateDescriptorSetWithTemplateKHR(dev, set, tpl, &td);
   mali_pack_buffer(arch, &e[0], va + 512, 256);
   mali_pack_buffer(arch, &e[3], va + 2048, 128);
   if (same(s->cpu + 0 * 32, &e[0], 32, "template ubo")) return 1;
   if (same(s->cpu + 1 * 32, &e[1], 32, "template texture")) return 1;
   if (same(s->cpu + 3 * 32, &e[3], 32, "template ssbo")) return 1;
   if (same(s->cpu + 4 * 32, &e[4], 32, "template texel untouched")) return 1;
   p_DestroyDescriptorUpdateTemplateKHR(dev, tpl, NULL);

   /* free, reset, teardown */
   p_DestroyDescriptorPool(dev, pool, NULL);
   p_DestroyPipelineLayout(dev, pl, NULL);
   p_DestroyDescriptorSetLayout(dev, dsl, NULL);
   p_DestroyBufferView(dev, bview, NULL);
   p_DestroySampler(dev, smp, NULL);
   p_DestroyImageView(dev, view, NULL);
   p_DestroyImage(dev, img, NULL);
   p_DestroyBuffer(dev, buf, NULL);
   p_FreeMemory(dev, mem, NULL);
   p_DestroyDevice(dev, NULL);
   return 0;
}

/* kb_draw_attr_instance (VK_EXT_vertex_attribute_divisor descriptor encoding): type, frequency, R/E/D against an independent 128-bit-free
 * reconstruction: (D + 2^31) * divisor must equal 2^(32+R) to within one divisor (E records the rounding direction). */
static int
test_attr_instance(void)
{
   uint32_t a[8];
   /* Execute the actual generated CSF arithmetic for indirect firstInstance,
    * including both signed halves of the input domain and wraparound. */
   static const uint32_t bases[] = {0, 1, 3, 4, 20, 0x7fffffffu, 0x80000000u, 0xffffffffu};
   static const uint32_t strides[] = {0, 1, 4, 12, 20, 0xffffffffu};
   for (unsigned i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
      for (unsigned j = 0; j < sizeof(strides) / sizeof(strides[0]); j++) {
         uint64_t ins[160];
         uint32_t regs[4] = {bases[i], 0, 0, 0};
         unsigned n = kb_cs_mul_imm32(ins, 1, 2, 0, strides[j], 17);
         CHECK(n <= 160, "indirect multiply overflow");
         for (unsigned pc = 0; pc < n; pc++) {
            uint64_t w = ins[pc];
            unsigned op = w >> 56, dst = (w >> 48) & 255, src = (w >> 40) & 255;
            if (op == KB_CS_OP_MOVE32) regs[dst] = (uint32_t)w;
            else if (op == KB_CS_OP_ADD_IMM32) regs[dst] = regs[src] + (uint32_t)w;
            else if (op == KB_CS_OP_BRANCH) {
               unsigned cond = (w >> 28) & 15;
               if (cond == 6 || (cond == 5 && (int32_t)regs[src] >= 0))
                  pc += (int16_t)w;
            } else CHECK(0, "unknown multiply opcode %u", op);
         }
         CHECK(regs[1] == 17u + bases[i] * strides[j] && regs[0] == bases[i],
               "indirect base %u stride %u result %u", bases[i], strides[j], regs[1]);
         static const uint32_t divs[] = {0, 1, 4, 20};
         for (unsigned d = 0; d < sizeof(divs) / sizeof(divs[0]); d++)
            for (uint32_t instance = 0; instance < 42; instance++) {
               uint32_t advance = divs[d] ? instance / divs[d] : 0;
               uint32_t actual = regs[1] + advance * strides[j];
               uint32_t want = 17u + (bases[i] + advance) * strides[j];
               CHECK(actual == want, "indirect divisor %u instance %u", divs[d], instance);
            }
      }
   }
   static const uint32_t base_divisors[] = {0, 1, 4, 20};
   for (unsigned i = 0; i < sizeof(base_divisors) / sizeof(base_divisors[0]); i++) {
      uint32_t divisor = base_divisors[i];
      kb_draw_attr_1d(a, 0x123, 0, 18, 16, 12);
      kb_draw_attr_instance_base(a, divisor, 12, 3);
      CHECK(a[2] == 52 && a[4] == (divisor ? 12u : 0u),
            "direct firstInstance 3 divisor %u offset %u stride %u", divisor, a[2], a[4]);
      for (uint32_t instance = 0; instance < 45; instance++) {
         uint32_t hw = a[2] + (divisor ? instance / divisor * a[4] : 0);
         uint32_t expected = 16 + (3 + (divisor ? instance / divisor : 0)) * 12;
         CHECK(hw == expected, "direct instance %u divisor %u", instance, divisor);
      }
   }
   /* Compare the entire descriptor against Mesa's generated v10 packer and
    * divisor helper, including the POT and NPOT cases used by CTS. */
   static const uint32_t divisors[] = {1, 2, 4, 8, 3, 5, 7, 20, 1000, 65535, 0xfffffff};
   for (unsigned i = 0; i < sizeof(divisors) / sizeof(divisors[0]); i++) {
      uint32_t d = divisors[i];
      struct MALI_ATTRIBUTE m = {
         MALI_ATTRIBUTE_header,
         .attribute_type = MALI_ATTRIBUTE_TYPE_1D,
         .frequency = MALI_ATTRIBUTE_FREQUENCY_INSTANCE,
         .format = 0x123, .buffer_index = 18, .offset = 16, .stride = 8,
      };
      if (d > 1 && !(d & (d - 1))) {
         m.attribute_type = MALI_ATTRIBUTE_TYPE_1D_POT_DIVISOR;
         m.divisor_r = __builtin_ctz(d);
      } else if (d > 1) {
         m.attribute_type = MALI_ATTRIBUTE_TYPE_1D_NPOT_DIVISOR;
         m.divisor_d = pan_compute_npot_divisor(d, &m.divisor_r, &m.divisor_e);
      }
      struct mali_attribute_packed expected;
      MALI_ATTRIBUTE_pack(&expected, &m);
      kb_draw_attr_1d(a, 0x123, 0, 18, 16, 8);
      kb_draw_attr_instance(a, d);
      CHECK(!memcmp(a, &expected, sizeof(a)), "Mesa descriptor divisor %u", d);
   }
   kb_draw_attr_1d(a, 0x123, 0, 18, 16, 8);
   kb_draw_attr_instance(a, 1);
   CHECK(((a[0] >> 4) & 0xf) == 1 && !(a[0] & (1u << 8)) && ((a[1] >> 6) & 3) == 1 && a[5] == 0 && a[2] == 16 && a[3] == 18 && a[4] == 8,
         "divisor 1: %08x %08x", a[0], a[1]);
   kb_draw_attr_1d(a, 0x123, 0, 18, 16, 8);
   kb_draw_attr_instance(a, 8);
   CHECK(((a[0] >> 4) & 0xf) == 2 && ((a[1] >> 24) & 31) == 3 && !((a[1] >> 29) & 1) && a[5] == 0, "divisor 8 (POT): %08x %08x %08x", a[0], a[1], a[5]);
   static const struct { uint32_t div, d, r, e; } npot[] = {{3, 715827883, 1, 0}, {5, 1288490189, 2, 0}, {7, 306783378, 2, 1}, {6, 715827883, 2, 0},
                                                           {1000, 51539608, 9, 0}, {65535, 32769, 15, 0}, {0xfffffff, 8, 27, 1}};
   for (unsigned i = 0; i < sizeof npot / sizeof *npot; i++) {
      kb_draw_attr_1d(a, 0x123, 0, 18, 16, 8);
      kb_draw_attr_instance(a, npot[i].div);
      CHECK(((a[0] >> 4) & 0xf) == 3 && ((a[1] >> 6) & 3) == 1 && ((a[1] >> 24) & 31) == npot[i].r && ((a[1] >> 29) & 1) == npot[i].e && a[5] == npot[i].d,
            "divisor %u: type %u R %u E %u D %u", npot[i].div, (a[0] >> 4) & 0xf, (a[1] >> 24) & 31, (a[1] >> 29) & 1, a[5]);
   }
   for (uint32_t d = 3; d < 5000; d += 2) {   /* odd: always NPOT */
      kb_draw_attr_1d(a, 0x123, 0, 18, 16, 8);
      kb_draw_attr_instance(a, d);
      unsigned r = (a[1] >> 24) & 31;
      uint64_t m = (uint64_t)((uint64_t)a[5] + ((uint64_t)1 << 31)) * d, want = (uint64_t)1 << (32 + r);
      CHECK(r == 31 - (unsigned)__builtin_clz(d) && (m > want ? m - want : want - m) <= d / 2 + 1, "divisor %u: D %u R %u", d, a[5], r);
   }
   printf("{\"test\":\"attr_instance\",\"ok\":true}\n");
   return 0;
}

static int g_allocs, g_frees;
static void *
cnt_alloc(void *u, size_t n, size_t al, VkSystemAllocationScope sc)
{
   g_allocs++;
   return aligned_alloc(al > 16 ? al : 16, (n + 15) & ~(size_t)15);
}
static void *
cnt_realloc(void *u, void *p, size_t n, size_t al, VkSystemAllocationScope sc)
{
   if (!p) g_allocs++;
   return realloc(p, n);
}
static void
cnt_free(void *u, void *p)
{
   if (p) g_frees++;
   free(p);
}

/* Leak regressions: event/query-pool BOs freed through the owning device, foreign-set free, pool allocator callbacks. */
static int
test_leaks(void)
{
   uint32_t n = 1;
   VkPhysicalDevice pd;
   PFN_vkEnumeratePhysicalDevices en = (PFN_vkEnumeratePhysicalDevices)vk_icdGetInstanceProcAddr(inst, "vkEnumeratePhysicalDevices");
   CHECK(en(inst, &n, &pd) == VK_SUCCESS && n == 1, "pd");
   PFN_vkCreateDevice cd = (PFN_vkCreateDevice)vk_icdGetInstanceProcAddr(inst, "vkCreateDevice");
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi};
   VkDevice A, B;
   CHECK(cd(pd, &dci, NULL, &A) == VK_SUCCESS, "device A");
   PFN_vkVoidFunction (*gp)(VkDevice, const char *) = (PFN_vkVoidFunction(*)(VkDevice, const char *))vk_icdGetInstanceProcAddr(inst, "vkGetDeviceProcAddr");
   PFN_vkCreateEvent cev = (PFN_vkCreateEvent)gp(A, "vkCreateEvent");
   PFN_vkDestroyEvent dev_ = (PFN_vkDestroyEvent)gp(A, "vkDestroyEvent");
   PFN_vkCreateQueryPool cqp = (PFN_vkCreateQueryPool)gp(A, "vkCreateQueryPool");
   PFN_vkDestroyQueryPool dqp = (PFN_vkDestroyQueryPool)gp(A, "vkDestroyQueryPool");
   PFN_vkDestroyDevice dd = (PFN_vkDestroyDevice)gp(A, "vkDestroyDevice");
   PFN_vkCreateDescriptorSetLayout cdsl = (PFN_vkCreateDescriptorSetLayout)gp(A, "vkCreateDescriptorSetLayout");
   PFN_vkDestroyDescriptorSetLayout ddsl = (PFN_vkDestroyDescriptorSetLayout)gp(A, "vkDestroyDescriptorSetLayout");
   PFN_vkCreateDescriptorPool cdp = (PFN_vkCreateDescriptorPool)gp(A, "vkCreateDescriptorPool");
   PFN_vkDestroyDescriptorPool ddp = (PFN_vkDestroyDescriptorPool)gp(A, "vkDestroyDescriptorPool");
   PFN_vkAllocateDescriptorSets ads = (PFN_vkAllocateDescriptorSets)gp(A, "vkAllocateDescriptorSets");
   PFN_vkFreeDescriptorSets fds = (PFN_vkFreeDescriptorSets)gp(A, "vkFreeDescriptorSets");
   CHECK(cev && dev_ && cqp && dqp && dd && cdsl && ddsl && cdp && ddp && ads && fds, "entrypoints");
   struct mali_device *ma = mali_device_from_handle(A);
   unsigned base = mali_fake_live_bos(ma->kdev);

   VkEventCreateInfo eci = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
   VkQueryPoolCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 8};
   VkEvent ev;
   VkQueryPool qp;
   CHECK(cev(A, &eci, NULL, &ev) == VK_SUCCESS, "event");
   CHECK(cqp(A, &qci, NULL, &qp) == VK_SUCCESS, "qpool");
   CHECK(mali_fake_live_bos(ma->kdev) > base, "event/qpool BOs live on A");
   CHECK(cd(pd, &dci, NULL, &B) == VK_SUCCESS, "device B");   /* B is now the bound device (g_cur) */
   struct mali_device *mb = mali_device_from_handle(B);
   unsigned bbase = mali_fake_live_bos(mb->kdev);
   dev_(A, ev, NULL);
   dqp(A, qp, NULL);
   CHECK(mali_fake_live_bos(ma->kdev) == base, "A BOs freed via A: %u vs %u", mali_fake_live_bos(ma->kdev), base);
   CHECK(mali_fake_live_bos(mb->kdev) == bbase, "B untouched");

   /* create on A while B is the bound device, destroy B first, then free A's objects (no dangling owner, BOs go back to A) */
   CHECK(cev(A, &eci, NULL, &ev) == VK_SUCCESS, "event while B bound");
   CHECK(cqp(A, &qci, NULL, &qp) == VK_SUCCESS, "qpool while B bound");
   CHECK(mali_fake_live_bos(ma->kdev) > base, "BOs live on A (B bound)");
   CHECK(mali_fake_live_bos(mb->kdev) == bbase, "nothing allocated on B");
   dd(B, NULL);
   B = VK_NULL_HANDLE;
   dev_(A, ev, NULL);
   dqp(A, qp, NULL);
   CHECK(mali_fake_live_bos(ma->kdev) == base, "A BOs freed after B destroyed: %u vs %u", mali_fake_live_bos(ma->kdev), base);
   CHECK(cd(pd, &dci, NULL, &B) == VK_SUCCESS, "device B again");
   mb = mali_device_from_handle(B);

   /* wrong-pool free must not unlink/free/decrement */
   VkDescriptorSetLayoutBinding bd = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL};
   VkDescriptorSetLayoutCreateInfo lci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &bd};
   VkDescriptorSetLayout l;
   CHECK(cdsl(A, &lci, NULL, &l) == VK_SUCCESS, "layout");
   VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4};
   VkDescriptorPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
                                     .maxSets = 2, .poolSizeCount = 1, .pPoolSizes = &ps};
   VkAllocationCallbacks ac = {.pfnAllocation = cnt_alloc, .pfnReallocation = cnt_realloc, .pfnFree = cnt_free};
   VkDescriptorPool p1, p2;
   g_allocs = g_frees = 0;
   CHECK(cdp(A, &pci, &ac, &p1) == VK_SUCCESS, "pool1");
   CHECK(g_allocs > 0, "pool create used app allocator");
   CHECK(cdp(A, &pci, NULL, &p2) == VK_SUCCESS, "pool2");
   VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = p1, .descriptorSetCount = 1, .pSetLayouts = &l};
   VkDescriptorSet s;
   CHECK(ads(A, &ai, &s) == VK_SUCCESS, "alloc set");
   struct mali_dpool *dp1 = mali_dpool_from_handle(p1);
   CHECK(dp1->nsets == 1, "nsets 1");
   CHECK(fds(A, p2, 1, &s) == VK_SUCCESS, "free via wrong pool");
   CHECK(dp1->nsets == 1 && dp1->sets, "set still live in p1 (nsets %u)", dp1->nsets);
   CHECK(fds(A, p1, 1, &s) == VK_SUCCESS && dp1->nsets == 0, "free via owner");
   ddp(A, p1, &ac);
   CHECK(g_frees == g_allocs, "allocator balanced: %d allocs %d frees", g_allocs, g_frees);
   ddp(A, p2, NULL);
   ddsl(A, l, NULL);
   dd(B, NULL);
   dd(A, NULL);
   printf("{\"test\":\"leaks\",\"ok\":true}\n");
   return 0;
}

int
main(void)
{
   const char *b = getenv("MALI_BACKEND");
   if (!b || strcmp(b, "fake")) {
      printf("{\"test\":\"t_resources\",\"pass\":false,\"error\":\"needs MALI_BACKEND=fake\"}\n");
      return 1;
   }
   int r = test_attr_instance();
   if (!r) r = run();
   if (!r) r = test_leaks();
   printf("{\"test\":\"t_resources\",\"pass\":%s}\n", r || g_fail ? "false" : "true");
   return r || g_fail;
}
