/* SPDX-License-Identifier: MIT */
/* Standalone Vulkan 1.2 test. Build as in check-bc-raw-lavapipe.sh, then
 * select the intended ICD and pass a device name substring. An unsupported
 * format, driver mismatch or missing observation is a failure. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "t_bc_raw_spv.h"

#define CHECK(expr) do { VkResult r = (expr); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s returned %d at line %d\n", #expr, r, __LINE__); exit(1); } } while (0)

static VkPhysicalDevice gpu;
static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cmd;
static VkDescriptorSet set;
static VkSampler sampler;
static VkPipelineLayout layout;
static VkPipeline pipeline;
static VkBuffer buffer;
/* Bottom 128 bytes are the SSBO. A tightly packed transfer source follows. */
enum { STAGING = 128, BLOCKS = 6 };
static uint32_t *mapped;

static VkDeviceMemory
allocate(VkMemoryRequirements req, VkMemoryPropertyFlags flags)
{
   VkPhysicalDeviceMemoryProperties mem;
   vkGetPhysicalDeviceMemoryProperties(gpu, &mem);
   for (unsigned i = 0; i < mem.memoryTypeCount; ++i) {
      if (!(req.memoryTypeBits & (1u << i)) || (mem.memoryTypes[i].propertyFlags & flags) != flags)
         continue;
      VkDeviceMemory allocation;
      CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = i,
      }, NULL, &allocation));
      return allocation;
   }
   fprintf(stderr, "No suitable memory type\n");
   exit(1);
}

static void
test(VkFormat format, int raw_only)
{
   const unsigned words = (format <= VK_FORMAT_BC1_RGBA_SRGB_BLOCK ||
                           format == VK_FORMAT_BC4_UNORM_BLOCK || format == VK_FORMAT_BC4_SNORM_BLOCK) ? 2 : 4;
   const VkFormat raw = words == 2 ? VK_FORMAT_R32G32_UINT : VK_FORMAT_R32G32B32A32_UINT;
   const VkImageFormatListCreateInfo list = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = 1, .pViewFormats = &raw,
   };
   const VkImageCreateInfo ci = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = raw_only ? &list : NULL,
      .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT,
      .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {20, 12, 1}, .mipLevels = 2, .arrayLayers = 2,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
               (raw_only ? 0 : VK_IMAGE_USAGE_TRANSFER_SRC_BIT),
   };
   VkImageFormatProperties caps;
   CHECK(vkGetPhysicalDeviceImageFormatProperties(gpu, format, ci.imageType, ci.tiling, ci.usage, ci.flags, &caps));
   VkImage image;
   CHECK(vkCreateImage(dev, &ci, NULL, &image));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, image, &req);
   VkDeviceMemory mem = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   CHECK(vkBindImageMemory(dev, image, mem, 0));
   const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 1, 1};
   VkImageView view;
   CHECK(vkCreateImageView(dev, &(VkImageViewCreateInfo){
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = raw, .subresourceRange = range,
   }, NULL, &view));
   vkUpdateDescriptorSets(dev, 1, &(VkWriteDescriptorSet){
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .pImageInfo = &(VkDescriptorImageInfo){sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
   }, 0, NULL);

   /* Mip 1 is 10x6 texels, occupying 3x2 blocks. Write the entire mip, then
    * replace only the 2x2 corner. Keep the same view bound across updates. */
   uint32_t *src = mapped + STAGING / sizeof(uint32_t);
   for (unsigned i = 0; i < BLOCKS * words; ++i)
      src[i] = 0x87964e3bu ^ ((unsigned)format << 16) ^ (0x1234abdu * i);

   for (unsigned pass = 0; pass < 2; ++pass) {
      if (pass)
         for (unsigned i = 5 * words; i < 6 * words; ++i) src[i] ^= 0xffffffffu;
      memset(mapped, 0xcd, STAGING);
      CHECK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
      }));
      VkImageMemoryBarrier barrier = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .image = image, .subresourceRange = range,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .oldLayout = pass ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .srcAccessMask = pass ? VK_ACCESS_SHADER_READ_BIT : 0,
      };
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, NULL, 0, NULL, 1, &barrier);
      VkBufferImageCopy copy = {
         .bufferOffset = STAGING + (pass ? 5 * words * sizeof(uint32_t) : 0),
         .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 1},
         .imageOffset = pass ? (VkOffset3D){8, 4, 0} : (VkOffset3D){0},
         .imageExtent = pass ? (VkExtent3D){2, 2, 1} : (VkExtent3D){10, 6, 1},
      };
      vkCmdCopyBufferToImage(cmd, buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
      barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 0, NULL, 0, NULL, 1, &barrier);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
      vkCmdDispatch(cmd, 1, 1, 1);
      VkMemoryBarrier read = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &read, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(cmd));
      CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .commandBufferCount = 1, .pCommandBuffers = &cmd}, VK_NULL_HANDLE));
      CHECK(vkQueueWaitIdle(queue));
      if (mapped[24] != 3 || mapped[25] != 2) {
         fprintf(stderr, "format=%u pass=%u size=%ux%u expected=3x2\n", format, pass, mapped[24], mapped[25]);
         exit(1);
      }
      for (unsigned i = 0; i < BLOCKS * 4; ++i) {
         uint32_t want = i % 4 < words ? src[(i / 4) * words + i % 4] : (i % 4 == 3);
         if (mapped[i] != want) {
            fprintf(stderr, "format=%u pass=%u word=%u got=%08x expected=%08x\n", format, pass, i, mapped[i], want);
            exit(1);
         }
      }
   }
   vkDestroyImageView(dev, view, NULL);
   vkDestroyImage(dev, image, NULL);
   vkFreeMemory(dev, mem, NULL);
}

int
main(int argc, char **argv)
{
   if (argc != 2 || !*argv[1]) { fprintf(stderr, "Usage: t_bc_raw DEVICE_SUBSTRING\n"); return 2; }
   VkInstance instance;
   CHECK(vkCreateInstance(&(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &(VkApplicationInfo){.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2},
   }, NULL, &instance));
   uint32_t count = 16;
   VkPhysicalDevice devices[16];
   CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
   for (unsigned i = 0; i < count; ++i) {
      VkPhysicalDeviceProperties props;
      vkGetPhysicalDeviceProperties(devices[i], &props);
      if (!strstr(props.deviceName, argv[1])) continue;
      if (gpu || props.apiVersion < VK_API_VERSION_1_2) { fprintf(stderr, "Ambiguous device or Vulkan <1.2\n"); return 1; }
      gpu = devices[i];
      printf("t_bc_raw: %s driver=%u\n", props.deviceName, props.driverVersion);
   }
   if (!gpu) { fprintf(stderr, "No matching Vulkan device\n"); return 1; }
   VkQueueFamilyProperties queues[16];
   count = 16;
   vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, queues);
   uint32_t family = 0;
   while (family < count && !(queues[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++family;
   if (family == count) { fprintf(stderr, "No compute queue\n"); return 1; }
   float priority = 1;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
   CHECK(vkCreateDevice(gpu, &(VkDeviceCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
      .pEnabledFeatures = &(VkPhysicalDeviceFeatures){.textureCompressionBC = VK_TRUE},
   }, NULL, &dev));
   vkGetDeviceQueue(dev, family, 0, &queue);
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family}, NULL, &pool));
   CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1}, &cmd));

   VkDescriptorSetLayoutBinding bindings[] = {
      {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
   };
   VkDescriptorSetLayout dsl;
   CHECK(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings,
   }, NULL, &dsl));
   CHECK(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &dsl}, NULL, &layout));
   VkShaderModule shader;
   CHECK(vkCreateShaderModule(dev, &(VkShaderModuleCreateInfo){.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = sizeof raw_spv, .pCode = raw_spv}, NULL, &shader));
   CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = shader, .pName = "main"},
   }, NULL, &pipeline));
   VkDescriptorPool dp;
   CHECK(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2,
      .pPoolSizes = (VkDescriptorPoolSize[]){{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}},
   }, NULL, &dp));
   CHECK(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl}, &set));
   CHECK(vkCreateSampler(dev, &(VkSamplerCreateInfo){.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
      .borderColor = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK}, NULL, &sampler));
   CHECK(vkCreateBuffer(dev, &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2 * STAGING,
      .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT}, NULL, &buffer));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, buffer, &req);
   VkDeviceMemory mem = allocate(req, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
   CHECK(vkBindBufferMemory(dev, buffer, mem, 0));
   void *ptr;
   CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &ptr));
   mapped = ptr;
   vkUpdateDescriptorSets(dev, 1, &(VkWriteDescriptorSet){
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &(VkDescriptorBufferInfo){buffer, 0, STAGING},
   }, 0, NULL);

   for (int raw_only = 0; raw_only < 2; ++raw_only) {
      printf("t_bc_raw: %s\n", raw_only ? "raw-only list" : "unrestricted with transfer source");
      for (VkFormat f = VK_FORMAT_BC1_RGB_UNORM_BLOCK; f <= VK_FORMAT_BC7_SRGB_BLOCK; ++f)
         test(f, raw_only);
   }

   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroySampler(dev, sampler, NULL);
   vkDestroyPipeline(dev, pipeline, NULL);
   vkDestroyShaderModule(dev, shader, NULL);
   vkDestroyPipelineLayout(dev, layout, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   vkUnmapMemory(dev, mem);
   vkDestroyBuffer(dev, buffer, NULL);
   vkFreeMemory(dev, mem, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(instance, NULL);
   puts("t_bc_raw: PASS 16 formats, 2 modes, 64 dispatches, 384 blocks");
   return 0;
}
