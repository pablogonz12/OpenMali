/* SPDX-License-Identifier: MIT */
/* Standalone RGBA8 compute probe for combined and samplerless texelFetch.
 * Build with build-t_txf_pair.sh. Pass "llvmpipe" for the CPU
 * reference or the 10-character clean OpenMali build ID for hardware.
 * TXF_ICD must be the absolute path to the driver .so on the target.
 * Run both binding orders. There is no BC decode or presentation dependency. */
#define VK_NO_PROTOTYPES
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>
#include "txf_combined.h"
#include "txf_image.h"

#define CHECK(expr) do { VkResult r = (expr); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s returned %d at line %d\n", #expr, r, __LINE__); exit(1); } } while (0)

/* Use the Vulkan loader for the pinned software reference. The target
 * goes straight to the specified OpenMali ICD, including on Android. */
#define COMMANDS(X) \
   X(vkAllocateCommandBuffers) X(vkAllocateDescriptorSets) X(vkAllocateMemory) \
   X(vkBeginCommandBuffer) X(vkBindBufferMemory) X(vkBindImageMemory) \
   X(vkCmdBindDescriptorSets) X(vkCmdBindPipeline) X(vkCmdCopyBufferToImage) \
   X(vkCmdDispatch) X(vkCmdPipelineBarrier) X(vkCmdPushConstants) \
   X(vkCreateBuffer) X(vkCreateCommandPool) X(vkCreateComputePipelines) \
   X(vkCreateDescriptorPool) X(vkCreateDescriptorSetLayout) X(vkCreateDevice) \
   X(vkCreateImage) X(vkCreateImageView) X(vkCreatePipelineLayout) \
   X(vkCreateSampler) X(vkCreateShaderModule) X(vkDestroyBuffer) \
   X(vkDestroyCommandPool) X(vkDestroyDescriptorPool) X(vkDestroyDescriptorSetLayout) \
   X(vkDestroyDevice) X(vkDestroyImage) X(vkDestroyImageView) \
   X(vkDestroyInstance) X(vkDestroyPipeline) X(vkDestroyPipelineLayout) \
   X(vkDestroySampler) X(vkDestroyShaderModule) X(vkEndCommandBuffer) \
   X(vkEnumeratePhysicalDevices) X(vkFreeMemory) X(vkGetBufferMemoryRequirements) \
   X(vkGetDeviceQueue) X(vkGetImageMemoryRequirements) X(vkGetPhysicalDeviceMemoryProperties) \
   X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkMapMemory) \
   X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkUnmapMemory) \
   X(vkUpdateDescriptorSets)
#define DECLARE(name) static PFN_##name name;
COMMANDS(DECLARE)
#undef DECLARE

static PFN_vkGetInstanceProcAddr
open_driver(int reference)
{
   const char *path = reference ? "libvulkan.so.1" : getenv("TXF_ICD");
   if (!reference && (!path || path[0] != '/')) {
      fprintf(stderr, "Set TXF_ICD to the absolute path of the intended ICD\n");
      exit(2);
   }
   void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
   if (!lib) { fprintf(stderr, "dlopen failed: %s\n", dlerror()); exit(1); }
   if (!reference) {
      VkResult (VKAPI_PTR *negotiate)(uint32_t *) =
         (VkResult (VKAPI_PTR *)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
      uint32_t version = 5;
      if (negotiate) CHECK(negotiate(&version));
   }
   PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(
      lib, reference ? "vkGetInstanceProcAddr" : "vk_icdGetInstanceProcAddr");
   if (!get) { fprintf(stderr, "Missing Vulkan entry point\n"); exit(1); }
   return get;
}

static VkPhysicalDevice gpu;
static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cmd;
static VkDescriptorSet set;
static VkSampler sampler;
static VkPipelineLayout layout;
static VkPipeline pipeline;
static VkBuffer buffer;
/* Six output words per texel followed by a disjoint transfer source. */
enum { N = 16 * 16 + 8 * 8, STAGING = N * 6 * 4 };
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

static uint32_t
pattern(unsigned i)
{
   /* Nonzero, distinct across mips and different from the unwritten sentinel. */
   return 0x80000000u | ((i * 0x010203u) & 0x00ffffffu);
}

static int
probe(unsigned combined)
{
   uint32_t *src = mapped + STAGING / 4;
   memset(mapped, 0xee, STAGING);
   for (unsigned i = 0; i < N; i++) src[i] = pattern(i);

   const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 2, 0, 1};
   VkImage image;
   CHECK(vkCreateImage(dev, &(VkImageCreateInfo){
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {16, 16, 1}, .mipLevels = 2,
      .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
   }, NULL, &image));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, image, &req);
   VkDeviceMemory mem = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   CHECK(vkBindImageMemory(dev, image, mem, 0));
   /* Tag binding 1 with opaque alpha. A fetch from the wrong descriptor
    * must fail even when both bindings refer to the same image and mip. */
   VkImageView views[2];
   for (unsigned i = 0; i < 2; i++) {
      CHECK(vkCreateImageView(dev, &(VkImageViewCreateInfo){
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
         .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = range,
         .components.a = i ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_IDENTITY,
      }, NULL, &views[i]));
   }
   const VkDescriptorImageInfo with_sampler = {sampler, views[combined], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
   const VkDescriptorImageInfo without_sampler = {VK_NULL_HANDLE, views[1 - combined], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
   vkUpdateDescriptorSets(dev, 2, (VkWriteDescriptorSet[]){
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = combined,
       .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &with_sampler},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1 - combined,
       .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &without_sampler},
   }, 0, NULL);

   CHECK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}));
   VkImageMemoryBarrier barrier = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image, .subresourceRange = range,
   };
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, NULL, 0, NULL, 1, &barrier);
   const VkBufferImageCopy copy[] = {
      {.bufferOffset = STAGING, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {16,16,1}},
      {.bufferOffset = STAGING + 256 * 4, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, 1}, .imageExtent = {8,8,1}},
   };
   vkCmdCopyBufferToImage(cmd, buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, copy);
   barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
   barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        0, 0, NULL, 0, NULL, 1, &barrier);
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
   for (uint32_t level = 0; level < 2; level++) {
      vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof level, &level);
      vkCmdDispatch(cmd, 2u >> level, 2u >> level, 1);
   }
   const VkMemoryBarrier read = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                        0, 1, &read, 0, NULL, 0, NULL);
   CHECK(vkEndCommandBuffer(cmd));
   CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1, .pCommandBuffers = &cmd}, VK_NULL_HANDLE));
   CHECK(vkQueueWaitIdle(queue));

   const char *names[] = {"combined-const", "image-const", "combined-dynamic",
                          "image-dynamic", "textureLod", "ssbo"};
   unsigned bad[2][6] = {{0}};
   int failed = 0;
   for (unsigned i = 0; i < N; i++) {
      const unsigned level = i >= 256;
      /* The second dispatch's fixed LOD reads the upper left 8x8 of mip zero. */
      const unsigned top = level ? ((i - 256) / 8) * 16 + (i - 256) % 8 : i;
      for (unsigned j = 0; j < 6; j++) {
         const unsigned binding = j == 1 || j == 3 ? 1 - combined : combined;
         uint32_t want = j == 5 ? (0x5a000000u + i) : pattern(j < 2 ? top : i);
         if (j != 5 && binding == 1) want |= 0xff000000u;
         const uint32_t got = mapped[6 * i + j];
         if (got == want) continue;
         if (!bad[level][j]++)
            fprintf(stderr, "%s level=%u index=%u got=%08x want=%08x\n", names[j], level, i, got, want);
         failed = 1;
      }
   }
   for (unsigned level = 0; level < 2; level++)
      for (unsigned j = 0; j < 6; j++)
         printf("combined-binding=%u level=%u %s bad=%u/%u\n", combined, level, names[j], bad[level][j],
                level ? 64u : 256u);
   for (unsigned i = 0; i < 2; i++) vkDestroyImageView(dev, views[i], NULL);
   vkDestroyImage(dev, image, NULL);
   vkFreeMemory(dev, mem, NULL);
   return failed;
}

int
main(int argc, char **argv)
{
   if (argc != 3 || !*argv[1] || (strcmp(argv[2], "combined-first") && strcmp(argv[2], "image-first"))) {
      fprintf(stderr, "Usage: t_txf_pair llvmpipe|OPENMALI_SHA10 combined-first|image-first\n");
      return 2;
   }
   const int reference = !strcmp(argv[1], "llvmpipe");
   if (!reference && (strlen(argv[1]) != 10 || strspn(argv[1], "0123456789abcdef") != 10)) {
      fprintf(stderr, "Expected llvmpipe or a clean ten-digit OpenMali build ID\n");
      return 2;
   }
   const unsigned combined = !strcmp(argv[2], "image-first");
   PFN_vkGetInstanceProcAddr get = open_driver(reference);
   PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
   if (!vkCreateInstance) { fprintf(stderr, "Missing vkCreateInstance\n"); return 1; }
   VkInstance instance;
   CHECK(vkCreateInstance(&(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &(VkApplicationInfo){.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2},
   }, NULL, &instance));
#define LOAD(name) \
   name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "Missing %s\n", #name); return 1; }
   COMMANDS(LOAD)
#undef LOAD
   uint32_t count = 16;
   VkPhysicalDevice devices[16];
   CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
   for (unsigned i = 0; i < count; ++i) {
      VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
      VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
      vkGetPhysicalDeviceProperties2(devices[i], &p);
      const char *name = p.properties.deviceName;
      if (p.properties.apiVersion < VK_API_VERSION_1_2) continue;
      if (reference) {
         if (p.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU || strcmp(driver.driverName, "llvmpipe")) continue;
      } else {
         char prefix[32];
         snprintf(prefix, sizeof prefix, "mali-open %s ", argv[1]);
         if (strcmp(driver.driverName, "mali-own") || strstr(name, "fake backend") ||
             strncmp(driver.driverInfo, prefix, strlen(prefix))) continue;
      }
      if (gpu) { fprintf(stderr, "Ambiguous device\n"); return 1; }
      gpu = devices[i];
      printf("t_txf_pair: %s %s driver=%s info=%s\n", reference ? "reference" : "target",
             name, driver.driverName, driver.driverInfo);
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
   }, NULL, &dev));
   vkGetDeviceQueue(dev, family, 0, &queue);
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family}, NULL, &pool));
   CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1}, &cmd));

   VkDescriptorSetLayoutBinding bindings[] = {
      {combined, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
      {1 - combined, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
   };
   VkDescriptorSetLayout dsl;
   CHECK(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bindings,
   }, NULL, &dsl));
   CHECK(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1,
      .pPushConstantRanges = &(VkPushConstantRange){VK_SHADER_STAGE_COMPUTE_BIT, 0, 4}}, NULL, &layout));
   VkShaderModule shader;
   CHECK(vkCreateShaderModule(dev, &(VkShaderModuleCreateInfo){.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = combined ? sizeof txf_image : sizeof txf_combined, .pCode = combined ? txf_image : txf_combined}, NULL, &shader));
   CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = shader, .pName = "main"},
   }, NULL, &pipeline));
   VkDescriptorPool dp;
   CHECK(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 3,
      .pPoolSizes = (VkDescriptorPoolSize[]){{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}},
   }, NULL, &dp));
   CHECK(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl}, &set));
   CHECK(vkCreateSampler(dev, &(VkSamplerCreateInfo){.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
      .maxLod = 1.0f}, NULL, &sampler));
   CHECK(vkCreateBuffer(dev, &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = STAGING + N * 4,
      .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT}, NULL, &buffer));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, buffer, &req);
   VkDeviceMemory mem = allocate(req, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
   CHECK(vkBindBufferMemory(dev, buffer, mem, 0));
   void *ptr;
   CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &ptr));
   mapped = ptr;
   vkUpdateDescriptorSets(dev, 1, &(VkWriteDescriptorSet){
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &(VkDescriptorBufferInfo){buffer, 0, STAGING},
   }, 0, NULL);

   int failed = probe(combined);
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
   printf("t_txf_pair: %s %s 320 texels 1920 checks\n", failed ? "FAIL" : "PASS", argv[2]);
   return failed;
}
