/* SPDX-License-Identifier: MIT */
/* Actual images and recorded meta jobs on the fake backend. The linker wrapper
 * observes, but still calls, production materialization. Only copy jobs are
 * replayed on the CPU; this is not evidence of GPU sampling or decode output. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mali_image.h"
#include "mali_meta.h"

PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance, const char *);
extern int mali_meta_ref_oob;

#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "t_native_upload:%d: ", __LINE__); \
   fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } } while (0)
#define VK_OK(c) CHECK((c) == VK_SUCCESS, "%s", #c)
#define F(n) static PFN_vk##n p_##n;
F(CreateImage) F(DestroyImage) F(GetImageMemoryRequirements) F(GetDeviceImageMemoryRequirements)
F(CreateImageView) F(DestroyImageView) F(CreateBuffer) F(DestroyBuffer) F(GetBufferMemoryRequirements)
F(AllocateMemory) F(FreeMemory) F(MapMemory) F(UnmapMemory) F(BindImageMemory) F(BindBufferMemory)
F(CreateCommandPool) F(DestroyCommandPool) F(AllocateCommandBuffers) F(FreeCommandBuffers)
F(BeginCommandBuffer) F(EndCommandBuffer)
F(CmdCopyBufferToImage2) F(CmdCopyImage2) F(CmdPipelineBarrier2) F(DestroyDevice)

static VkDevice dev;
static VkPhysicalDevice physical;
static PFN_vkGetPhysicalDeviceImageFormatProperties image_properties;
static VkPhysicalDeviceMemoryProperties memory_props;
static VkCommandPool pool;
static unsigned arch, captured_count;
static unsigned descriptor_allocations;
static uint64_t descriptor_bytes;
static bool capture;
static struct mali_meta_job captured[64];

int __real_mali_meta_materialize(const struct mali_meta_job *, struct mali_meta_mem *, struct mali_dispatch *);
int __wrap_mali_meta_materialize(const struct mali_meta_job *, struct mali_meta_mem *, struct mali_dispatch *);
int
__wrap_mali_meta_materialize(const struct mali_meta_job *j, struct mali_meta_mem *m, struct mali_dispatch *d)
{
   if (capture) {
      CHECK(captured_count < sizeof captured / sizeof *captured, "capture capacity");
      CHECK(!j->inline_data, "unexpected inline data");
      captured[captured_count++] = *j;
   }
   unsigned before = m->n;
   int r = __real_mali_meta_materialize(j, m, d);
   if (capture && !r) {
      descriptor_allocations += m->n - before;
      for (unsigned i = before; i < m->n; i++) descriptor_bytes += m->a[i].size;
   }
   return r;
}

static unsigned
minify(unsigned n, unsigned level)
{
   n >>= level;
   return n ? n : 1;
}

static uint64_t
native_upload_align64(uint64_t n)
{
   return (n + 63) & ~63ull;
}

struct memory {
   VkDeviceMemory handle;
   uint8_t *cpu;
   uint64_t va, size;
};

static struct memory
allocate(VkMemoryRequirements req, uint64_t extra)
{
   unsigned type;
   for (type = 0; type < memory_props.memoryTypeCount; type++) {
      VkMemoryPropertyFlags f = memory_props.memoryTypes[type].propertyFlags;
      if ((req.memoryTypeBits & (1u << type)) &&
          (f & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
          (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
         break;
   }
   CHECK(type < memory_props.memoryTypeCount, "host-visible memory type");
   struct memory m = {.size = req.size + extra};
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = m.size, .memoryTypeIndex = type};
   VK_OK(p_AllocateMemory(dev, &ai, NULL, &m.handle));
   VK_OK(p_MapMemory(dev, m.handle, 0, m.size, 0, (void **)&m.cpu));
   m.va = mali_memory_from_handle(m.handle)->bo.gpu_va;
   memset(m.cpu, 0xa5, m.size);
   return m;
}

static void
release(struct memory *m)
{
   p_UnmapMemory(dev, m->handle);
   p_FreeMemory(dev, m->handle, NULL);
}

struct image {
   VkImage handle;
   VkImageView view;
   struct memory mem;
   struct mali_image *obj;
   VkImageCreateInfo ci;
   uint64_t bind_offset, bytes, native_size, layer_stride, mip_offset[4], slice_stride[4];
   uint32_t row[4];
   uint8_t *expected;
   unsigned block_bytes;
};

/* Independent block-row arithmetic, including the small mips and padding. */
static void
oracle_layout(struct image *im, unsigned shadow_bpt)
{
   uint64_t native = 0, shadow = 0;
   for (unsigned l = 0; l < 4; l++) {
      unsigned w = minify(im->ci.extent.width, l), h = minify(im->ci.extent.height, l);
      unsigned z = minify(im->ci.extent.depth, l);
      im->mip_offset[l] = native;
      im->row[l] = ((w + 3) / 4) * im->block_bytes;
      if (!mali_bc_is_bc(im->ci.format)) im->row[l] = native_upload_align64(im->row[l]);
      im->slice_stride[l] = im->row[l] * ((h + 3) / 4);
      native = native_upload_align64(native + im->slice_stride[l] * z);
      shadow += native_upload_align64(((w + 3) & ~3u) * shadow_bpt) * ((h + 3) & ~3u) * z;
   }
   im->layer_stride = native;
   im->native_size = native * im->ci.arrayLayers;
   im->bytes = im->native_size + (im->obj->bc ? shadow * im->ci.arrayLayers : 0);
}

static struct image
make_image(VkFormat format, bool volume, unsigned variant)
{
   const struct mali_bc_fmt *fmt = mali_bc_format(format);
   CHECK(fmt, "compressed format %u", format);
   struct image im = {.block_bytes = fmt->block_bytes};
   VkImageFormatListCreateInfo formats = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
      .viewFormatCount = 1, .pViewFormats = &format};
   im.ci = (VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = format,
      .extent = {13, 9, volume ? 5 : 1}, .mipLevels = 4, .arrayLayers = volume ? 1 : 3,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
   if (variant == 1) im.ci.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   if (variant == 2) im.ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   if (variant == 3) im.ci.pNext = &formats;
   VkImageFormatProperties properties;
   VK_OK(image_properties(physical, format, im.ci.imageType, im.ci.tiling, im.ci.usage, im.ci.flags, &properties));
   CHECK(properties.maxExtent.width >= 13 && properties.maxExtent.height >= 9 &&
      properties.maxExtent.depth >= im.ci.extent.depth && properties.maxMipLevels >= 4 &&
      properties.maxArrayLayers >= im.ci.arrayLayers && (properties.sampleCounts & VK_SAMPLE_COUNT_1_BIT),
      "advertised image properties");
   VK_OK(p_CreateImage(dev, &im.ci, NULL, &im.handle));
   im.obj = mali_image_from_handle(im.handle);
   bool shadow = variant != 0 || mali_bc_is_bc(format);
   CHECK(im.obj->bc == shadow, "format %u variant %u: decode flag %u expected %u", format, variant, im.obj->bc, shadow);
   CHECK(im.obj->native_view == (shadow && mali_bc_is_etc2(format)), "native-view flag");
   CHECK(!im.obj->lay.d.tiled && !im.obj->lay.afbc, "linear native block layout");
   oracle_layout(&im, fmt->shadow_bpt);
   VkMemoryRequirements req;
   p_GetImageMemoryRequirements(dev, im.handle, &req);
   VkDeviceImageMemoryRequirements di = {.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &im.ci};
   VkMemoryRequirements2 queried = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
   p_GetDeviceImageMemoryRequirements(dev, &di, &queried);
   CHECK(req.size == im.bytes && queried.memoryRequirements.size == req.size, "image allocation size");
   CHECK(req.alignment == queried.memoryRequirements.alignment && req.memoryTypeBits == queried.memoryRequirements.memoryTypeBits,
      "precreation and object requirements");
   im.bind_offset = req.alignment;
   im.mem = allocate(req, 2 * req.alignment);
   im.expected = malloc(im.mem.size);
   CHECK(im.expected, "expected allocation");
   memcpy(im.expected, im.mem.cpu, im.mem.size);
   VK_OK(p_BindImageMemory(dev, im.handle, im.mem.handle, im.bind_offset));
   CHECK(im.obj->va == im.mem.va + im.bind_offset, "nonzero bind offset");
   VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im.handle,
      .viewType = volume ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = format,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 4, 0, im.ci.arrayLayers}};
   VK_OK(p_CreateImageView(dev, &vi, NULL, &im.view));
   struct mali_image_view *v = mali_image_view_from_handle(im.view);
   CHECK(v->emitted && v->emitted_for_va == im.obj->va, "bound view descriptor");
   CHECK(v->vd.format == (mali_bc_is_bc(format) ? fmt->shadow : format), "native sampling format");
   CHECK(v->payload_entries == 4 * im.ci.arrayLayers, "view mip/layer payload");
   im.ci.pNext = NULL; /* The temporary create-info chain has served both queries. */
   return im;
}

static void
destroy_image(struct image *im)
{
   p_DestroyImageView(dev, im->view, NULL);
   p_DestroyImage(dev, im->handle, NULL);
   release(&im->mem);
   free(im->expected);
}

static void
transition(VkCommandBuffer cb, const struct image *im, bool source)
{
   VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = source ? VK_PIPELINE_STAGE_2_COPY_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
      .srcAccessMask = source ? VK_ACCESS_2_TRANSFER_WRITE_BIT : 0,
      .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .dstAccessMask = source ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .oldLayout = source ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = source ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = im->handle, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 4, 0, im->ci.arrayLayers}};
   VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
   p_CmdPipelineBarrier2(cb, &d);
}

static uint64_t
image_offset(const struct image *im, VkImageSubresourceLayers sub, VkOffset3D p)
{
   return im->bind_offset + sub.baseArrayLayer * im->layer_stride + im->mip_offset[sub.mipLevel] +
      p.z * im->slice_stride[sub.mipLevel] + (p.y / 4) * im->row[sub.mipLevel] + (p.x / 4) * im->block_bytes;
}

static void
order_writes(VkCommandBuffer cb)
{
   VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
      .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
   VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
   p_CmdPipelineBarrier2(cb, &d);
}

static void
oracle_upload(struct image *im, const uint8_t *src, const VkBufferImageCopy2 *r)
{
   unsigned row = ((r->bufferRowLength ? r->bufferRowLength : r->imageExtent.width) + 3) / 4 * im->block_bytes;
   unsigned slice = ((r->bufferImageHeight ? r->bufferImageHeight : r->imageExtent.height) + 3) / 4 * row;
   unsigned depth = im->ci.imageType == VK_IMAGE_TYPE_3D ? r->imageExtent.depth : r->imageSubresource.layerCount;
   uint64_t stride = im->ci.imageType == VK_IMAGE_TYPE_3D ? im->slice_stride[r->imageSubresource.mipLevel] : im->layer_stride;
   uint64_t dst = image_offset(im, r->imageSubresource, r->imageOffset);
   for (unsigned z = 0; z < depth; z++)
      for (unsigned y = 0; y < (r->imageExtent.height + 3) / 4; y++)
         memcpy(im->expected + dst + z * stride + y * im->row[r->imageSubresource.mipLevel],
            src + r->bufferOffset + z * slice + y * row, ((r->imageExtent.width + 3) / 4) * im->block_bytes);
}

static void
upload(VkCommandBuffer cb, struct image *im, VkBuffer buffer, const uint8_t *src, bool partial)
{
   VkBufferImageCopy2 r[4] = {0};
   unsigned count = partial ? 2 : 4;
   bool volume = im->ci.imageType == VK_IMAGE_TYPE_3D;
   for (unsigned l = 0; l < count; l++) {
      r[l] = (VkBufferImageCopy2){.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2,
         .bufferOffset = 256 + l * 2048, .bufferRowLength = 24, .bufferImageHeight = 16,
         .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, im->ci.arrayLayers},
         .imageExtent = {minify(13, l), minify(9, l), minify(im->ci.extent.depth, l)}};
      if (partial) {
         r[l].bufferOffset += 1024;
         r[l].imageOffset = (VkOffset3D){4, l ? 0 : 4, volume && !l ? 1 : 0};
         r[l].imageExtent = (VkExtent3D){l ? 2 : 8, 4, volume && !l ? 3 : 1};
         if (!volume) r[l].imageSubresource.baseArrayLayer = 1, r[l].imageSubresource.layerCount = 2;
      }
      oracle_upload(im, src, &r[l]);
   }
   VkCopyBufferToImageInfo2 ci = {.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2,
      .srcBuffer = buffer, .dstImage = im->handle, .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .regionCount = count, .pRegions = r};
   p_CmdCopyBufferToImage2(cb, &ci);
}

static void
image_copy(VkCommandBuffer cb, struct image *dst, const struct image *src)
{
   VkImageCopy2 r[2] = {0};
   for (unsigned i = 0; i < 2; i++) {
      unsigned l = i ? 3 : 0;
      r[i] = (VkImageCopy2){.sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
         .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1},
         .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, dst->ci.arrayLayers - 1, 1},
         .extent = {i ? 1 : 4, i ? 1 : 4, 1}};
      memcpy(dst->expected + image_offset(dst, r[i].dstSubresource, r[i].dstOffset),
         src->expected + image_offset(src, r[i].srcSubresource, r[i].srcOffset), dst->block_bytes);
   }
   VkCopyImageInfo2 ci = {.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2, .srcImage = src->handle,
      .srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .dstImage = dst->handle,
      .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .regionCount = 2, .pRegions = r};
   p_CmdCopyImage2(cb, &ci);
}

static void
replay(const struct memory *mem, unsigned nmem, const struct image *src, const struct image *dst)
{
   unsigned copies = 0, source_decodes = 0, destination_decodes = 0;
   mali_meta_ref_oob = 0;
   for (unsigned i = 0; i < captured_count; i++) {
      struct mali_meta_job j = captured[i];
      CHECK(j.nbind == 2, "two bound surfaces");
      if (j.sh != MALI_META_COPY) {
         const struct image *im = j.bind[1].va == src->obj->va + src->native_size ? src : dst;
         const struct mali_bc_fmt *fmt = mali_bc_format(im->ci.format);
         CHECK(im->obj->bc && j.sh == MALI_META_BC_FIRST + (int)fmt->sh, "fallback decode shader");
         CHECK(j.bind[0].va == im->obj->va && j.bind[0].size == im->native_size &&
            j.bind[1].va == im->obj->va + im->native_size && j.bind[1].size == im->bytes - im->native_size,
            "decode reads native blocks and writes the shadow");
         if (im == src) source_decodes++; else destination_decodes++;
      }
      for (unsigned b = 0; b < j.nbind; b++) {
         unsigned k;
         for (k = 0; k < nmem; k++) {
            uint64_t off = j.bind[b].va - mem[k].va;
            if (j.bind[b].va >= mem[k].va && off <= mem[k].size && j.bind[b].size <= mem[k].size - off) {
               j.bind[b].va = (uint64_t)(uintptr_t)(mem[k].cpu + off);
               break;
            }
         }
         CHECK(k < nmem, "meta binding outside its allocated memory");
      }
      if (j.sh == MALI_META_COPY) {
         mali_meta_ref_run(&j);
         copies++;
      }
   }
   CHECK(!mali_meta_ref_oob, "copy reference out of bounds");
   CHECK(copies == 12 && source_decodes == 4 && destination_decodes == (dst->obj->bc ? 8 : 0),
      "copy/source-decode/destination-decode jobs %u/%u/%u", copies, source_decodes, destination_decodes);
}

static void
test_case(VkFormat format, bool volume, unsigned variant, VkBuffer staging, struct memory staging_mem)
{
   struct image src = make_image(format, volume, 1), dst = make_image(format, volume, variant);
   VkCommandBuffer cb;
   VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VK_OK(p_AllocateCommandBuffers(dev, &ai, &cb));
   VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   VK_OK(p_BeginCommandBuffer(cb, &bi));
   captured_count = 0;
   descriptor_allocations = 0;
   descriptor_bytes = 0;
   capture = true;
   transition(cb, &src, false);
   transition(cb, &dst, false);
   upload(cb, &src, staging, staging_mem.cpu, false);
   upload(cb, &dst, staging, staging_mem.cpu, false);
   order_writes(cb);
   upload(cb, &dst, staging, staging_mem.cpu, true);
   order_writes(cb);
   transition(cb, &src, true);
   image_copy(cb, &dst, &src);
   capture = false;
   VK_OK(p_EndCommandBuffer(cb));
   replay((struct memory[]){staging_mem, src.mem, dst.mem}, 3, &src, &dst);
   CHECK(descriptor_allocations == captured_count && descriptor_bytes == 64ull * captured_count,
      "materialized descriptor allocations");
   CHECK(!memcmp(src.mem.cpu, src.expected, src.mem.size), "source compressed bytes and guards");
   CHECK(!memcmp(dst.mem.cpu, dst.expected, dst.mem.size), "destination compressed bytes and guards");
   printf("{\"test\":\"native_upload_case\",\"arch\":%u,\"format\":%u,\"volume\":%s,\"variant\":%u,"
      "\"native_bytes\":%llu,\"allocation_bytes\":%llu,\"destination_copy_jobs\":8,\"destination_decode_jobs\":%u,"
      "\"command_descriptor_allocations\":%u,\"command_descriptor_bytes\":%llu,\"pass\":true}\n",
      arch, format, volume ? "true" : "false", variant, (unsigned long long)dst.native_size,
      (unsigned long long)dst.bytes, dst.obj->bc ? 8 : 0, descriptor_allocations, (unsigned long long)descriptor_bytes);
   p_FreeCommandBuffers(dev, pool, 1, &cb);
   destroy_image(&dst);
   destroy_image(&src);
}

int
main(void)
{
   CHECK(getenv("MALI_BACKEND") && !strcmp(getenv("MALI_BACKEND"), "fake"), "requires MALI_BACKEND=fake");
   CHECK(!getenv("MALI_IMAGE_TILED") || getenv("MALI_IMAGE_TILED")[0] != '1', "requires the default linear internal layout");
   VkInstance inst;
   PFN_vkCreateInstance ci = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VK_OK(ci(&ici, NULL, &inst));
   PFN_vkEnumeratePhysicalDevices en = (PFN_vkEnumeratePhysicalDevices)vk_icdGetInstanceProcAddr(inst, "vkEnumeratePhysicalDevices");
   uint32_t count = 1;
   VK_OK(en(inst, &count, &physical));
   CHECK(count == 1, "one fake device");
   PFN_vkGetPhysicalDeviceMemoryProperties mp = (PFN_vkGetPhysicalDeviceMemoryProperties)vk_icdGetInstanceProcAddr(inst, "vkGetPhysicalDeviceMemoryProperties");
   mp(physical, &memory_props);
   image_properties = (PFN_vkGetPhysicalDeviceImageFormatProperties)vk_icdGetInstanceProcAddr(inst, "vkGetPhysicalDeviceImageFormatProperties");
   PFN_vkGetPhysicalDeviceFeatures gf = (PFN_vkGetPhysicalDeviceFeatures)vk_icdGetInstanceProcAddr(inst, "vkGetPhysicalDeviceFeatures");
   VkPhysicalDeviceFeatures available;
   gf(physical, &available);
   PFN_vkCreateDevice cd = (PFN_vkCreateDevice)vk_icdGetInstanceProcAddr(inst, "vkCreateDevice");
   float priority = 1;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
   VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
      .synchronization2 = VK_TRUE, .maintenance4 = VK_TRUE};
   /* Without the ETC2 aggregate feature, Vulkan permits individually queried
    * format support. make_image checks each requested configuration above. */
   VkPhysicalDeviceFeatures enabled = {.textureCompressionBC = available.textureCompressionBC,
      .textureCompressionETC2 = available.textureCompressionETC2};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .pEnabledFeatures = &enabled};
   VK_OK(cd(physical, &dci, NULL, &dev));
   PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)vk_icdGetInstanceProcAddr(inst, "vkGetDeviceProcAddr");
#define LOAD(n) do { p_##n = (PFN_vk##n)gdpa(dev, "vk" #n); CHECK(p_##n, "vk" #n); } while (0)
   LOAD(CreateImage); LOAD(DestroyImage); LOAD(GetImageMemoryRequirements); LOAD(GetDeviceImageMemoryRequirements);
   LOAD(CreateImageView); LOAD(DestroyImageView); LOAD(CreateBuffer); LOAD(DestroyBuffer); LOAD(GetBufferMemoryRequirements);
   LOAD(AllocateMemory); LOAD(FreeMemory); LOAD(MapMemory); LOAD(UnmapMemory); LOAD(BindImageMemory); LOAD(BindBufferMemory);
   LOAD(CreateCommandPool); LOAD(DestroyCommandPool); LOAD(AllocateCommandBuffers); LOAD(FreeCommandBuffers);
   LOAD(BeginCommandBuffer); LOAD(EndCommandBuffer);
   LOAD(CmdCopyBufferToImage2); LOAD(CmdCopyImage2); LOAD(CmdPipelineBarrier2); LOAD(DestroyDevice);
   arch = mali_device_pdev(mali_device_from_handle(dev))->gpu.arch_major;
   VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VK_OK(p_CreateCommandPool(dev, &pi, NULL, &pool));
   VkBuffer staging;
   VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 16384, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
   VK_OK(p_CreateBuffer(dev, &bci, NULL, &staging));
   VkMemoryRequirements req;
   p_GetBufferMemoryRequirements(dev, staging, &req);
   struct memory staging_mem = allocate(req, 0);
   VK_OK(p_BindBufferMemory(dev, staging, staging_mem.handle, 0));
   for (uint64_t i = 0; i < staging_mem.size; i++) staging_mem.cpu[i] = (uint8_t)(i * 17 + (i >> 7) * 31 + 53);
   for (VkFormat f = VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK; f <= VK_FORMAT_EAC_R11G11_SNORM_BLOCK; f++)
      for (unsigned volume = 0; volume < 2; volume++)
         for (unsigned variant = 0; variant < 4; variant++)
            test_case(f, volume, variant, staging, staging_mem);
   for (unsigned volume = 0; volume < 2; volume++)
      test_case(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, volume, 0, staging, staging_mem);
   p_DestroyBuffer(dev, staging, NULL);
   release(&staging_mem);
   p_DestroyCommandPool(dev, pool, NULL);
   p_DestroyDevice(dev, NULL);
   PFN_vkDestroyInstance di = (PFN_vkDestroyInstance)vk_icdGetInstanceProcAddr(inst, "vkDestroyInstance");
   di(inst, NULL);
   printf("{\"test\":\"t_native_upload\",\"cases\":82,\"pass\":true,\"gpu_pixels_checked\":false}\n");
   return 0;
}
