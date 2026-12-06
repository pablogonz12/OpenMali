/* SPDX-License-Identifier: MIT
 * Standalone #414 oracle: graphics/compute set and dynamic-offset isolation.
 * Linux Vulkan loader, no surface, window, shader cache or external tools at runtime.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "probe_spv.h"

#define FUNCS(X)                                                                                             \
   X(CreateInstance)                                                                                         \
   X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceQueueFamilyProperties)      \
      X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceFormatProperties) X(CreateDevice)              \
         X(GetDeviceQueue) X(CreateBuffer) X(GetBufferMemoryRequirements) X(CreateImage)                     \
            X(GetImageMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) X(BindImageMemory)           \
               X(MapMemory) X(UnmapMemory) X(CreateImageView) X(CreateRenderPass) X(CreateFramebuffer)       \
                  X(CreateDescriptorSetLayout) X(CreateDescriptorPool) X(AllocateDescriptorSets)             \
                     X(UpdateDescriptorSets) X(CreatePipelineLayout) X(CreateShaderModule)                   \
                        X(CreateComputePipelines) X(CreateGraphicsPipelines) X(CreateCommandPool)            \
                           X(AllocateCommandBuffers) X(ResetCommandPool) X(CreateFence) X(ResetFences)       \
                              X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdBindDescriptorSets)             \
                                 X(CmdBindPipeline) X(CmdDispatch) X(CmdBeginRenderPass) X(CmdDraw)          \
                                    X(CmdEndRenderPass) X(CmdCopyImageToBuffer) X(CmdPipelineBarrier)        \
                                       X(QueueSubmit) X(WaitForFences) X(DestroyFence) X(DestroyCommandPool) \
                                          X(DestroyPipeline) X(DestroyShaderModule) X(DestroyPipelineLayout) \
                                             X(DestroyDescriptorPool) X(DestroyDescriptorSetLayout)          \
                                                X(DestroyFramebuffer) X(DestroyRenderPass)                   \
                                                   X(DestroyImageView) X(DestroyImage) X(DestroyBuffer)      \
                                                      X(FreeMemory) X(DestroyDevice) X(DestroyInstance)
#define DECLARE(n) static PFN_vk##n n;
FUNCS(DECLARE)

#define OK(x)                                                                                                \
   do {                                                                                                      \
      VkResult r_ = (x);                                                                                     \
      if (r_ != VK_SUCCESS) {                                                                                \
         fprintf(stderr, "infrastructure failure at line %d: %s (%d)\n", __LINE__, #x, r_);                  \
         return 2;                                                                                           \
      }                                                                                                      \
   } while (0)
#define VALID(x, s)                                                                                          \
   do {                                                                                                      \
      if (!(x)) {                                                                                            \
         fprintf(stderr, "infrastructure failure: %s\n", s);                                                 \
         return 2;                                                                                           \
      }                                                                                                      \
   } while (0)
enum { WIDTH = 4, HEIGHT = 4, PIXEL_BYTES = 4, IMAGE_BYTES = WIDTH * HEIGHT * PIXEL_BYTES };
static const uint32_t G[4] = {11, 29, 53, 71}, C[4] = {101, 131, 151, 211};
static const uint32_t G_ZERO[4] = {1, 2, 3, 4}, G_CROSS[4] = {5, 6, 7, 8};
static const uint32_t C_ZERO[4] = {91, 92, 93, 94}, C_CROSS[4] = {95, 96, 97, 98};
static const uint32_t GUARD_G[4] = {0xaa10a001, 0xaa10a002, 0xaa10a003, 0xaa10a004};
static const uint32_t GUARD_C[4] = {0xcc20b001, 0xcc20b002, 0xcc20b003, 0xcc20b004};

struct record {
   VkCommandBuffer cmd;
   VkPipelineLayout layout;
   VkPipeline gp, cp;
   VkDescriptorSet sets[2];
   uint32_t offsets[2];
   VkRenderPass pass;
   VkFramebuffer fb;
};

static void
bind_set(const struct record *r, unsigned set)
{
   VkPipelineBindPoint bp = set ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
   CmdBindDescriptorSets(r->cmd, bp, r->layout, 0, 1, &r->sets[set], 1, &r->offsets[set]);
}

static void
draw(const struct record *r)
{
   VkClearValue clear = {.color.uint32 = {222, 223, 224, 225}};
   VkRenderPassBeginInfo b = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                              .renderPass = r->pass,
                              .framebuffer = r->fb,
                              .renderArea = {.extent = {WIDTH, HEIGHT}},
                              .clearValueCount = 1,
                              .pClearValues = &clear};
   CmdBeginRenderPass(r->cmd, &b, VK_SUBPASS_CONTENTS_INLINE);
   CmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->gp);
   CmdDraw(r->cmd, 3, 1, 0, 0);
   CmdEndRenderPass(r->cmd);
}
static void
compute(const struct record *r)
{
   CmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->cp);
   CmdDispatch(r->cmd, 1, 1, 1);
}

static uint32_t
memtype(const VkPhysicalDeviceMemoryProperties *m, uint32_t valid, uint32_t flags)
{
   for (uint32_t t = 0; t < m->memoryTypeCount; t++)
      if ((valid & (1u << t)) && (m->memoryTypes[t].propertyFlags & flags) == flags)
         return t;
   return UINT32_MAX;
}

static VkPipelineShaderStageCreateInfo
stage(VkShaderStageFlagBits f, VkShaderModule sm)
{
   return (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                            .stage = f,
                                            .module = sm,
                                            .pName = "main"};
}

int
main(void)
{
   void *vk = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
   if (!vk) {
      fprintf(stderr, "loader: %s\n", dlerror());
      return 2;
   }
#define LOAD(n)                                                                                              \
   n = (PFN_vk##n)dlsym(vk, "vk" #n);                                                                        \
   VALID(n, "Vulkan loader missing vk" #n);
   FUNCS(LOAD)
   VkApplicationInfo ai = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                           .pApplicationName = "bindpoint-interleave",
                           .apiVersion = VK_API_VERSION_1_1};
   VkInstance inst;
   OK(CreateInstance(
      &(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai}, NULL,
      &inst));
   uint32_t count = 0;
   OK(EnumeratePhysicalDevices(inst, &count, NULL));
   VALID(count == 1, "select one Vulkan ICD/device");
   VkPhysicalDevice pd;
   OK(EnumeratePhysicalDevices(inst, &count, &pd));
   VkPhysicalDeviceProperties prop;
   GetPhysicalDeviceProperties(pd, &prop);
   printf("GPU: %s vendor=%04x device=%04x api=%u.%u\n", prop.deviceName, prop.vendorID, prop.deviceID,
          VK_VERSION_MAJOR(prop.apiVersion), VK_VERSION_MINOR(prop.apiVersion));
   VkFormatProperties fmt;
   GetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R8G8B8A8_UINT, &fmt);
   VALID((fmt.optimalTilingFeatures &
          (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)) ==
            (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT),
         "needs R8G8B8A8_UINT color attachment + transfer source");
   GetPhysicalDeviceQueueFamilyProperties(pd, &count, NULL);
   VALID(count > 0, "no queue families");
   VkQueueFamilyProperties *qs = calloc(count, sizeof(*qs));
   VALID(qs, "queue property allocation");
   GetPhysicalDeviceQueueFamilyProperties(pd, &count, qs);
   uint32_t qf = 0;
   const uint32_t qneed = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
   while (qf < count && (qs[qf].queueFlags & qneed) != qneed)
      qf++;
   free(qs);
   VALID(qf < count, "no graphics+compute queue");
   const float priority = 1.0f;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                 .queueFamilyIndex = qf,
                                 .queueCount = 1,
                                 .pQueuePriorities = &priority};
   VkDevice dev;
   OK(CreateDevice(pd,
                   &(VkDeviceCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                         .queueCreateInfoCount = 1,
                                         .pQueueCreateInfos = &qi},
                   NULL, &dev));
   VkQueue q;
   GetDeviceQueue(dev, qf, 0, &q);
   VkPhysicalDeviceMemoryProperties mp;
   GetPhysicalDeviceMemoryProperties(pd, &mp);

   VkDeviceSize step = IMAGE_BYTES;
   if (step < prop.limits.minUniformBufferOffsetAlignment)
      step = prop.limits.minUniformBufferOffsetAlignment;
   if (step < prop.limits.minStorageBufferOffsetAlignment)
      step = prop.limits.minStorageBufferOffsetAlignment;
   VALID(step <= UINT32_MAX / 2u, "dynamic offsets not representable");
   VALID(step % prop.limits.minUniformBufferOffsetAlignment == 0 &&
            step % prop.limits.minStorageBufferOffsetAlignment == 0,
         "alignment");
   VkBuffer buf;
   OK(CreateBuffer(dev,
                   &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                         .size = 9 * step,
                                         .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT},
                   NULL, &buf));
   VkMemoryRequirements req;
   GetBufferMemoryRequirements(dev, buf, &req);
   uint32_t bt = memtype(&mp, req.memoryTypeBits,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   VALID(bt != UINT32_MAX, "no coherent host memory");
   VkDeviceMemory bm;
   OK(AllocateMemory(dev,
                     &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                             .allocationSize = req.size,
                                             .memoryTypeIndex = bt},
                     NULL, &bm));
   OK(BindBufferMemory(dev, buf, bm, 0));
   void *mapped;
   OK(MapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, &mapped));
   uint8_t *base = mapped;
   const uint32_t *inputs[] = {G_ZERO, G, G_CROSS, C_ZERO, C_CROSS, C};
   for (unsigned i = 0; i < 6; i++)
      memcpy(base + i * step, inputs[i], sizeof G);

   VkImage img;
   OK(CreateImage(
      dev,
      &(VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                           .imageType = VK_IMAGE_TYPE_2D,
                           .format = VK_FORMAT_R8G8B8A8_UINT,
                           .extent = {WIDTH, HEIGHT, 1},
                           .mipLevels = 1,
                           .arrayLayers = 1,
                           .samples = VK_SAMPLE_COUNT_1_BIT,
                           .tiling = VK_IMAGE_TILING_OPTIMAL,
                           .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED},
      NULL, &img));
   GetImageMemoryRequirements(dev, img, &req);
   uint32_t it = memtype(&mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   if (it == UINT32_MAX)
      it = memtype(&mp, req.memoryTypeBits, 0);
   VALID(it != UINT32_MAX, "image memory type");
   VkDeviceMemory im;
   OK(AllocateMemory(dev,
                     &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                             .allocationSize = req.size,
                                             .memoryTypeIndex = it},
                     NULL, &im));
   OK(BindImageMemory(dev, img, im, 0));
   VkImageView view;
   OK(CreateImageView(dev,
                      &(VkImageViewCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                               .image = img,
                                               .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                               .format = VK_FORMAT_R8G8B8A8_UINT,
                                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                      NULL, &view));

   struct record r = {.offsets = {(uint32_t)step, (uint32_t)(2 * step)}};
   VkAttachmentDescription ad = {.format = VK_FORMAT_R8G8B8A8_UINT,
                                 .samples = VK_SAMPLE_COUNT_1_BIT,
                                 .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                                 .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                 .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                 .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                 .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                 .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
   VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                               .colorAttachmentCount = 1,
                               .pColorAttachments = &ar};
   VkSubpassDependency dep = {.srcSubpass = 0,
                              .dstSubpass = VK_SUBPASS_EXTERNAL,
                              .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                              .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
                              .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
   OK(CreateRenderPass(dev,
                       &(VkRenderPassCreateInfo){.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                                 .attachmentCount = 1,
                                                 .pAttachments = &ad,
                                                 .subpassCount = 1,
                                                 .pSubpasses = &sub,
                                                 .dependencyCount = 1,
                                                 .pDependencies = &dep},
                       NULL, &r.pass));
   OK(CreateFramebuffer(dev,
                        &(VkFramebufferCreateInfo){.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                   .renderPass = r.pass,
                                                   .attachmentCount = 1,
                                                   .pAttachments = &view,
                                                   .width = WIDTH,
                                                   .height = HEIGHT,
                                                   .layers = 1},
                        NULL, &r.fb));

   const VkDescriptorSetLayoutBinding bindings[] = {
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
       VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, NULL},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
   };
   VkDescriptorSetLayout sl;
   OK(CreateDescriptorSetLayout(
      dev,
      &(VkDescriptorSetLayoutCreateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                         .bindingCount = 2,
                                         .pBindings = bindings},
      NULL, &sl));
   const VkDescriptorPoolSize ps[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
   VkDescriptorPool pool;
   OK(CreateDescriptorPool(
      dev,
      &(VkDescriptorPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                    .maxSets = 2,
                                    .poolSizeCount = 2,
                                    .pPoolSizes = ps},
      NULL, &pool));
   const VkDescriptorSetLayout layouts[] = {sl, sl};
   OK(AllocateDescriptorSets(
      dev,
      &(VkDescriptorSetAllocateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                     .descriptorPool = pool,
                                     .descriptorSetCount = 2,
                                     .pSetLayouts = layouts},
      r.sets));
   for (unsigned i = 0; i < 2; i++) {
      const VkDescriptorBufferInfo u = {buf, i * 3 * step, 16}, out = {buf, (6 + i) * step, 16};
      const VkWriteDescriptorSet w[] = {
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
          .dstSet = r.sets[i],
          .dstBinding = 0,
          .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
          .pBufferInfo = &u},
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
          .dstSet = r.sets[i],
          .dstBinding = 1,
          .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
          .pBufferInfo = &out},
      };
      UpdateDescriptorSets(dev, 2, w, 0, NULL);
   }
   OK(CreatePipelineLayout(
      dev,
      &(VkPipelineLayoutCreateInfo){
         .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &sl},
      NULL, &r.layout));
   const uint32_t *codes[] = {probe_vert, probe_frag, probe_comp};
   const size_t sizes[] = {sizeof(probe_vert), sizeof(probe_frag), sizeof(probe_comp)};
   VkShaderModule ms[3];
   for (unsigned i = 0; i < 3; i++)
      OK(CreateShaderModule(dev,
                            &(VkShaderModuleCreateInfo){.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                                        .codeSize = sizes[i],
                                                        .pCode = codes[i]},
                            NULL, &ms[i]));
   OK(CreateComputePipelines(
      dev, VK_NULL_HANDLE, 1,
      &(VkComputePipelineCreateInfo){.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                     .layout = r.layout,
                                     .stage = stage(VK_SHADER_STAGE_COMPUTE_BIT, ms[2])},
      NULL, &r.cp));
   const VkPipelineShaderStageCreateInfo st[] = {stage(VK_SHADER_STAGE_VERTEX_BIT, ms[0]),
                                                 stage(VK_SHADER_STAGE_FRAGMENT_BIT, ms[1])};
   VkPipelineVertexInputStateCreateInfo vi = {.sType =
                                                 VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   VkPipelineInputAssemblyStateCreateInfo ia = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkViewport vp = {0, 0, WIDTH, HEIGHT, 0, 1};
   VkRect2D sc = {.extent = {WIDTH, HEIGHT}};
   VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                           .viewportCount = 1,
                                           .pViewports = &vp,
                                           .scissorCount = 1,
                                           .pScissors = &sc};
   VkPipelineRasterizationStateCreateInfo rs = {.sType =
                                                   VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                .polygonMode = VK_POLYGON_MODE_FILL,
                                                .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
                                                .lineWidth = 1};
   VkPipelineMultisampleStateCreateInfo multi = {.sType =
                                                    VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                 .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   VkPipelineColorBlendAttachmentState ac = {.colorWriteMask =
                                                VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
   VkPipelineColorBlendStateCreateInfo cb = {.sType =
                                                VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                             .attachmentCount = 1,
                                             .pAttachments = &ac};
   OK(CreateGraphicsPipelines(
      dev, VK_NULL_HANDLE, 1,
      &(VkGraphicsPipelineCreateInfo){.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                      .stageCount = 2,
                                      .pStages = st,
                                      .pVertexInputState = &vi,
                                      .pInputAssemblyState = &ia,
                                      .pViewportState = &vs,
                                      .pRasterizationState = &rs,
                                      .pMultisampleState = &multi,
                                      .pColorBlendState = &cb,
                                      .layout = r.layout,
                                      .renderPass = r.pass,
                                      .subpass = 0},
      NULL, &r.gp));
   for (unsigned i = 0; i < 3; i++)
      DestroyShaderModule(dev, ms[i], NULL);

   VkCommandPool cmds;
   OK(CreateCommandPool(
      dev,
      &(VkCommandPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qf},
      NULL, &cmds));
   OK(AllocateCommandBuffers(
      dev,
      &(VkCommandBufferAllocateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                     .commandPool = cmds,
                                     .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                     .commandBufferCount = 1},
      &r.cmd));
   VkFence fence;
   OK(CreateFence(dev, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, NULL, &fence));
   const char *names[] = {"control-g-then-c", "control-c-then-g", "interleave-g-then-c",
                          "interleave-c-then-g"};
   int failures = 0;
   for (unsigned c = 0; c < 4; c++) {
      const unsigned reverse = c & 1u;
      if (c) {
         OK(ResetCommandPool(dev, cmds, 0));
         OK(ResetFences(dev, 1, &fence));
      }
      memcpy(base + 6 * step, GUARD_G, sizeof GUARD_G);
      memcpy(base + 7 * step, GUARD_C, sizeof GUARD_C);
      memset(base + 8 * step, 0xcd, IMAGE_BYTES);
      OK(BeginCommandBuffer(
         r.cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}));
      bind_set(&r, reverse);
      if (c < 2) {
         /* Controls always bind immediately before their consuming command. */
         if (reverse)
            compute(&r);
         else
            draw(&r);
         bind_set(&r, 1 - reverse);
         if (reverse)
            draw(&r);
         else
            compute(&r);
      } else {
         /* On broken implementations the later bind corrupts the other one. */
         bind_set(&r, 1 - reverse);
         if (reverse) {
            draw(&r);
            compute(&r);
         } else {
            compute(&r);
            draw(&r);
         }
      }
      VkBufferImageCopy copy = {.bufferOffset = 8 * step,
                                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {WIDTH, HEIGHT, 1}};
      CmdCopyImageToBuffer(r.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
      VkMemoryBarrier m = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      CmdPipelineBarrier(r.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &m, 0, NULL, 0, NULL);
      OK(EndCommandBuffer(r.cmd));
      OK(QueueSubmit(q, 1,
                     &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                     .commandBufferCount = 1,
                                     .pCommandBuffers = &r.cmd},
                     fence));
      OK(WaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull));
      uint32_t got_g[4], got_c[4];
      memcpy(got_g, base + 6 * step, sizeof got_g);
      memcpy(got_c, base + 7 * step, sizeof got_c);
      unsigned wrong_pixels = 0;
      const uint8_t *pixels = base + 8 * step;
      const uint8_t expected[4] = {(uint8_t)G[0], (uint8_t)G[1], (uint8_t)G[2], (uint8_t)G[3]};
      for (unsigned i = 0; i < WIDTH * HEIGHT; i++)
         wrong_pixels += memcmp(pixels + i * PIXEL_BYTES, expected, PIXEL_BYTES) != 0;
      int pass = !wrong_pixels && !memcmp(got_g, GUARD_G, sizeof got_g) && !memcmp(got_c, C, sizeof got_c);
      printf("%s %s rgba=%02x,%02x,%02x,%02x wrong_pixels=%u G=%08x,%08x,%08x,%08x C=%08x,%08x,%08x,%08x\n",
             pass ? "PASS" : "FAIL", names[c], pixels[0], pixels[1], pixels[2], pixels[3], wrong_pixels,
             got_g[0], got_g[1], got_g[2], got_g[3], got_c[0], got_c[1], got_c[2], got_c[3]);
      failures += !pass;
   }
   DestroyFence(dev, fence, NULL);
   DestroyCommandPool(dev, cmds, NULL);
   DestroyPipeline(dev, r.gp, NULL);
   DestroyPipeline(dev, r.cp, NULL);
   DestroyPipelineLayout(dev, r.layout, NULL);
   DestroyDescriptorPool(dev, pool, NULL);
   DestroyDescriptorSetLayout(dev, sl, NULL);
   DestroyFramebuffer(dev, r.fb, NULL);
   DestroyRenderPass(dev, r.pass, NULL);
   DestroyImageView(dev, view, NULL);
   DestroyImage(dev, img, NULL);
   FreeMemory(dev, im, NULL);
   UnmapMemory(dev, bm);
   DestroyBuffer(dev, buf, NULL);
   FreeMemory(dev, bm, NULL);
   DestroyDevice(dev, NULL);
   DestroyInstance(inst, NULL);
   dlclose(vk);
   return failures ? 1 : 0;
}
