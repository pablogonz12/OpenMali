/* SPDX-License-Identifier: MIT
 * Standalone Vulkan 1.1 sparse UBO consecutive-update readback. Loader via dlopen.
 * No driver sources, game, device settings, persistent caches or surface.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <stddef.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <dlfcn.h>
#include "sparse_ubo_spv.h"
#define VK_INSTANCE_FNS(X) \
   X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceQueueFamilyProperties) \
   X(GetPhysicalDeviceMemoryProperties) X(CreateDevice) X(DestroyInstance)
#define VK_DEVICE_FNS(X) \
   X(GetDeviceQueue) X(CreateBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) X(MapMemory) \
   X(UnmapMemory) X(CreateDescriptorSetLayout) X(CreateDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
   X(CreateDescriptorUpdateTemplate) X(UpdateDescriptorSetWithTemplate) X(CreatePipelineLayout) X(CreateShaderModule) \
   X(CreateComputePipelines) X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(CmdBindPipeline) \
   X(CmdBindDescriptorSets) X(CmdDispatch) X(CmdPipelineBarrier) X(EndCommandBuffer) X(CreateFence) X(QueueSubmit) \
   X(WaitForFences) X(DestroyFence) X(DestroyCommandPool) X(DestroyPipeline) X(DestroyPipelineLayout) X(DestroyShaderModule) \
   X(DestroyDescriptorUpdateTemplate) X(DestroyDescriptorPool) X(DestroyDescriptorSetLayout) X(DestroyBuffer) X(FreeMemory) X(DestroyDevice)
#define DECL(X) static PFN_vk##X X;
VK_INSTANCE_FNS(DECL)
VK_DEVICE_FNS(DECL)
#undef DECL
#define CALL(X)                                                                                              \
   do {                                                                                                      \
      VkResult r_ = (X);                                                                                     \
      if (r_ != VK_SUCCESS) {                                                                                \
         fprintf(stderr, "FAIL line %d: %s (%d)\n", __LINE__, #X, r_);                                       \
         return 2;                                                                                           \
      }                                                                                                      \
   } while (0)
/* Update-template payload deliberately uses both nonzero offset and padded stride. */
struct template_slot {
   VkDescriptorBufferInfo val;
   uint64_t pad[2];
};
struct template_payload {
   uint64_t header;
   struct template_slot slots[3];
};
static VkWriteDescriptorSet
buffer_write(VkDescriptorSet s, uint32_t binding, uint32_t count, VkDescriptorType type,
             const VkDescriptorBufferInfo *info)
{
   return (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                 .dstSet = s,
                                 .dstBinding = binding,
                                 .descriptorCount = count,
                                 .descriptorType = type,
                                 .pBufferInfo = info};
}
int
main(void)
{
   void *vk = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
   if (!vk) {
      fprintf(stderr, "loader: %s\n", dlerror());
      return 2;
   }
   PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk, "vkGetInstanceProcAddr");
   PFN_vkCreateInstance CreateInstance = gipa ? (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance") : NULL;
   if (!CreateInstance) {
      fputs("missing global vkCreateInstance via vkGetInstanceProcAddr\n", stderr);
      return 2;
   }
   VkApplicationInfo ai = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                           .pApplicationName = "sparse-ubo-readback",
                           .apiVersion = VK_API_VERSION_1_1};
   VkInstance inst;
   CALL(CreateInstance(
      &(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai}, NULL,
      &inst));
#define LOAD_PROC(X, PROC) \
   X = (PFN_vk##X)(PROC); \
   if (!X) { \
      fprintf(stderr, "missing dispatched vk%s\n", #X); \
      return 2; \
   }
#define LOAD_INSTANCE(X) LOAD_PROC(X, gipa(inst, "vk" #X))
   VK_INSTANCE_FNS(LOAD_INSTANCE)
#undef LOAD_INSTANCE
   /* The CTS shim's exported GDPA is a stub. Resolve the real command through
    * the created instance, then resolve device commands through that GDPA. */
   PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");
   if (!gdpa) {
      fputs("missing instance vkGetDeviceProcAddr\n", stderr);
      return 2;
   }
   uint32_t n = 0;
   CALL(EnumeratePhysicalDevices(inst, &n, NULL));
   if (n != 1) {
      fprintf(stderr, "expected exactly one GPU, got %u\n", n);
      return 2;
   }
   VkPhysicalDevice gpu;
   CALL(EnumeratePhysicalDevices(inst, &n, &gpu));
   VkPhysicalDeviceProperties prop;
   GetPhysicalDeviceProperties(gpu, &prop);
   printf("GPU: %s vendor=%04x device=%04x api=%u.%u\n", prop.deviceName, prop.vendorID, prop.deviceID,
          VK_VERSION_MAJOR(prop.apiVersion), VK_VERSION_MINOR(prop.apiVersion));
   if (prop.apiVersion < VK_API_VERSION_1_1)
      return 2;
   GetPhysicalDeviceQueueFamilyProperties(gpu, &n, NULL);
   VkQueueFamilyProperties *families = calloc(n, sizeof(*families));
   if (!families)
      return 2;
   GetPhysicalDeviceQueueFamilyProperties(gpu, &n, families);
   uint32_t qf = 0;
   while (qf < n && !(families[qf].queueFlags & VK_QUEUE_COMPUTE_BIT))
      qf++;
   free(families);
   if (qf == n)
      return 2;
   float pri = 1.0f;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                 .queueFamilyIndex = qf,
                                 .queueCount = 1,
                                 .pQueuePriorities = &pri};
   VkDevice dev;
   CALL(CreateDevice(gpu,
                     &(VkDeviceCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                           .queueCreateInfoCount = 1,
                                           .pQueueCreateInfos = &qi},
                     NULL, &dev));
#define LOAD_DEVICE(X) LOAD_PROC(X, gdpa(dev, "vk" #X))
   VK_DEVICE_FNS(LOAD_DEVICE)
#undef LOAD_DEVICE
#undef LOAD_PROC
   VkQueue queue;
   GetDeviceQueue(dev, qf, 0, &queue);
   VkDeviceSize step = 16;
   if (step < prop.limits.minUniformBufferOffsetAlignment)
      step = prop.limits.minUniformBufferOffsetAlignment;
   if (step < prop.limits.minStorageBufferOffsetAlignment)
      step = prop.limits.minStorageBufferOffsetAlignment;
   enum { NUM_CASES = 6 };
   VkBuffer buf;
   VkDeviceMemory mem;
   VkDeviceSize size = (6 + NUM_CASES) * step;
   CALL(CreateBuffer(
      dev,
      &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                            .size = size,
                            .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT},
      NULL, &buf));
   VkMemoryRequirements req;
   GetBufferMemoryRequirements(dev, buf, &req);
   VkPhysicalDeviceMemoryProperties mp;
   GetPhysicalDeviceMemoryProperties(gpu, &mp);
   uint32_t mt = 0;
   const uint32_t flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   for (; mt < mp.memoryTypeCount; mt++)
      if ((req.memoryTypeBits & (1u << mt)) && (mp.memoryTypes[mt].propertyFlags & flags) == flags)
         break;
   if (mt == mp.memoryTypeCount) {
      fprintf(stderr, "no coherent mapped memory\n");
      return 2;
   }
   CALL(AllocateMemory(dev,
                       &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                               .allocationSize = req.size,
                                               .memoryTypeIndex = mt},
                       NULL, &mem));
   CALL(BindBufferMemory(dev, buf, mem, 0));
   void *mapped;
   CALL(MapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &mapped));
   uint8_t *base = mapped;
   memset(base, 0xa5, size);
   const uint32_t values[] = {0x11111111u, 0x22222222u, 0x33333333u, 0x99663311u, 0xa51c72efu, 0x1b83d059u};
   for (unsigned i = 0; i < 6; i++)
      memcpy(base + i * step, &values[i], 4);
   /* Bindings 1, 2 and 4 are absent. The output SSBO at 7 is not part of the UBO span. */
   const uint32_t bnum[] = {0, 3, 5, 7};
   VkDescriptorSetLayoutBinding bindings[4] = {0};
   for (unsigned i = 0; i < 4; i++) {
      bindings[i].binding = bnum[i];
      bindings[i].descriptorType =
         i < 3 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      bindings[i].descriptorCount = 1;
      bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
   }
   VkDescriptorSetLayout sl;
   CALL(CreateDescriptorSetLayout(
      dev,
      &(VkDescriptorSetLayoutCreateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                         .bindingCount = 4,
                                         .pBindings = bindings},
      NULL, &sl));
   const VkDescriptorPoolSize ps[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3 * NUM_CASES},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NUM_CASES}};
   VkDescriptorPool pool;
   CALL(CreateDescriptorPool(
      dev,
      &(VkDescriptorPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                    .maxSets = NUM_CASES,
                                    .poolSizeCount = 2,
                                    .pPoolSizes = ps},
      NULL, &pool));
   VkDescriptorSetLayout layouts[NUM_CASES];
   for (int i = 0; i < NUM_CASES; i++)
      layouts[i] = sl;
   VkDescriptorSet sets[NUM_CASES];
   CALL(AllocateDescriptorSets(
      dev,
      &(VkDescriptorSetAllocateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                     .descriptorPool = pool,
                                     .descriptorSetCount = NUM_CASES,
                                     .pSetLayouts = layouts},
      sets));
   VkDescriptorUpdateTemplateEntry te = {.dstBinding = 0,
                                         .descriptorCount = 3,
                                         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                         .offset = offsetof(struct template_payload, slots[0].val),
                                         .stride = sizeof(struct template_slot)};
   VkDescriptorUpdateTemplate tpl;
   CALL(CreateDescriptorUpdateTemplate(dev,
                                       &(VkDescriptorUpdateTemplateCreateInfo){
                                          .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
                                          .descriptorUpdateEntryCount = 1,
                                          .pDescriptorUpdateEntries = &te,
                                          .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
                                          .descriptorSetLayout = sl},
                                       NULL, &tpl));
   VkDescriptorBufferInfo guest[3] = {0}, guards[3] = {0};
   struct template_payload payload = {0};
   for (unsigned i = 0; i < 3; i++) {
      guards[i] = (VkDescriptorBufferInfo){buf, i * step, 16};
      guest[i] = (VkDescriptorBufferInfo){buf, (i + 3) * step, 16};
      payload.slots[i].val = guest[i];
   }
   /* Populate every descriptor before exercising the test update: a truncated
    * update leaves valid guards in the untouched UBOs rather than a null slot. */
   for (unsigned i = 0; i < NUM_CASES; i++) {
      VkDescriptorBufferInfo out = {buf, (6 + i) * step, 16};
      VkWriteDescriptorSet w[4];
      for (unsigned j = 0; j < 3; j++)
         w[j] = buffer_write(sets[i], bnum[j], 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &guards[j]);
      w[3] = buffer_write(sets[i], 7, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &out);
      UpdateDescriptorSets(dev, 4, w, 0, NULL);
      /* Separate calls also model first-only/two-only partial updates for comparison. */
      if (i == 1 || i == 4 || i == 5) {
         unsigned count = i == 1 ? 3 : (i == 4 ? 1 : 2);
         for (unsigned j = 0; j < count; j++)
            w[j] = buffer_write(sets[i], bnum[j], 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &guest[j]);
         UpdateDescriptorSets(dev, count, w, 0, NULL);
      }
      if (i == 2) {
         w[0] = buffer_write(sets[i], 0, 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, guest);
         UpdateDescriptorSets(dev, 1, w, 0, NULL);
      }
      if (i == 3)
         UpdateDescriptorSetWithTemplate(dev, sets[i], tpl, &payload);
   }
   VkPipelineLayout pl;
   CALL(CreatePipelineLayout(
      dev,
      &(VkPipelineLayoutCreateInfo){
         .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &sl},
      NULL, &pl));
   VkShaderModule sm;
   CALL(CreateShaderModule(dev,
                           &(VkShaderModuleCreateInfo){.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                                       .codeSize = sizeof(shader),
                                                       .pCode = shader},
                           NULL, &sm));
   VkPipeline pipe;
   CALL(CreateComputePipelines(
      dev, VK_NULL_HANDLE, 1,
      &(VkComputePipelineCreateInfo){.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                     .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                               .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                               .module = sm,
                                               .pName = "main"},
                                     .layout = pl},
      NULL, &pipe));
   VkCommandPool cp;
   CALL(CreateCommandPool(
      dev,
      &(VkCommandPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qf},
      NULL, &cp));
   VkCommandBuffer cb;
   CALL(AllocateCommandBuffers(
      dev,
      &(VkCommandBufferAllocateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                     .commandPool = cp,
                                     .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                     .commandBufferCount = 1},
      &cb));
   CALL(BeginCommandBuffer(
      cb, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}));
   CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   for (unsigned i = 0; i < NUM_CASES; i++) {
      CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &sets[i], 0, NULL);
      CmdDispatch(cb, 1, 1, 1);
   }
   VkMemoryBarrier bar = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                          .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
   CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &bar, 0,
                      NULL, 0, NULL);
   CALL(EndCommandBuffer(cb));
   VkFence f;
   CALL(CreateFence(dev, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, NULL, &f));
   CALL(QueueSubmit(queue, 1,
                    &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                    .commandBufferCount = 1,
                                    .pCommandBuffers = &cb},
                    f)); /* A fence timeout is infrastructure failure, not a result. */
   CALL(WaitForFences(dev, 1, &f, VK_TRUE, 10000000000ull));
   const char *names[] = {"initial-guards",        "separate-writes",    "ordinary-across-holes",
                          "template-across-holes", "first-only-control", "two-only-control"};
   const unsigned counts[] = {0, 3, 3, 3, 1, 2};
   int bad = 0;
   /* The fourth word is a shader-written proof that the dispatch completed. */
   for (unsigned i = 0; i < NUM_CASES; i++) {
      uint32_t got[4];
      memcpy(got, base + (6 + i) * step, 16);
      int ok = got[3] == 0xdead45a7u;
      for (unsigned j = 0; j < 3; j++)
         ok &= got[j] == values[(j < counts[i] ? 3 : 0) + j];
      printf("%s %s %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n", ok ? "PASS" : "FAIL",
             names[i], got[0], got[1], got[2], got[3]);
      bad += !ok;
   }
   DestroyFence(dev, f, NULL);
   DestroyCommandPool(dev, cp, NULL);
   DestroyPipeline(dev, pipe, NULL);
   DestroyShaderModule(dev, sm, NULL);
   DestroyPipelineLayout(dev, pl, NULL);
   DestroyDescriptorUpdateTemplate(dev, tpl, NULL);
   DestroyDescriptorPool(dev, pool, NULL);
   DestroyDescriptorSetLayout(dev, sl, NULL);
   UnmapMemory(dev, mem);
   DestroyBuffer(dev, buf, NULL);
   FreeMemory(dev, mem, NULL);
   DestroyDevice(dev, NULL);
   DestroyInstance(inst, NULL);
   dlclose(vk);
   return bad ? 1 : 0;
}
