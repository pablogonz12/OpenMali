/* SPDX-License-Identifier: MIT
 * Hardware CRC differential: run three times against the same ICD with
 * MALI_CRC unset, MALI_CRC=1, and MALI_CRC=1 MALI_PRELOAD_INTERSECT=1.
 * Compare every stdout hash; stderr deliberately remains unredirected. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hw_crc_diff_spv.h"

#define W 1000
#define H 600
#define BYTES (W * H * 4)
#define FNS(X) \
 X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceQueueFamilyProperties) \
 X(GetPhysicalDeviceMemoryProperties) X(CreateDevice) X(GetDeviceProcAddr) \
 X(DestroyDevice) X(GetDeviceQueue) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
 X(CreateImageView) X(DestroyImageView) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
 X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) \
 X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer) X(QueueSubmit) X(QueueWaitIdle) \
 X(CmdPipelineBarrier) X(CmdClearColorImage) X(CmdCopyImage) X(CmdBlitImage) X(CmdFillBuffer) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) \
 X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateShaderModule) X(DestroyShaderModule) \
 X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateGraphicsPipelines) X(DestroyPipeline) \
 X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdSetViewport) X(CmdSetScissor) X(CmdPushConstants) X(CmdDraw) \
 X(CmdClearAttachments) X(CmdExecuteCommands)
#define DECL(n) static PFN_vk##n p##n;
FNS(DECL)
#undef DECL
static VkInstance inst;
static VkDevice dev;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties mp;
static VkImage images[3];
static VkImageView views[3];
static VkDeviceMemory image_mem[3], upload_mem, readback_mem;
static VkBuffer upload, readback;
static VkBuffer alias_buffer;
static VkDeviceSize alias_size;
static void *upmap, *rdmap;
static VkCommandPool pool;
static VkCommandBuffer cmd, reused;
static VkRenderPass rp[6];
static VkFramebuffer fb[6];
static VkPipeline pipeline[6];
static VkPipelineLayout layout;
static unsigned step, errors, groups;
static const char *group = "setup";
static bool host_target;

static void
vk_error(const char *expression, VkResult result)
{
   size_t n = strcspn(expression, "(");
   if (expression[0] == 'p') {
      expression++;
      n--;
   }
   fprintf(stderr, "ERROR step %02u vk%.*s %d\n", step + 1, (int)n, expression, (int)result);
   errors++;
   exit(0);
}

#define OK(expr) do { VkResult r_ = (expr); if (r_ != VK_SUCCESS) vk_error(#expr, r_); } while (0)

static void
summary(void)
{
   printf("crc_diff done steps=%u errors=%u groups=%u\n", step, errors, groups);
}

static uint32_t
memtype(uint32_t bits, VkMemoryPropertyFlags flags)
{
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags) return i;
   fprintf(stderr, "ERROR step %02u memory_type %d\n", step + 1, VK_ERROR_FEATURE_NOT_PRESENT);
   errors++;
   exit(0);
}

static VkDeviceMemory
alloc_mem(VkMemoryRequirements req, VkMemoryPropertyFlags flags)
{
   VkMemoryAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                             .allocationSize = req.size, .memoryTypeIndex = memtype(req.memoryTypeBits, flags)};
   VkDeviceMemory m;
   OK(pAllocateMemory(dev, &a, NULL, &m));
   return m;
}

static void
make_image(unsigned i)
{
   VkImageCreateInfo c = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {W,H,1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = i == 2 ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
   if (i == 2) c.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   OK(pCreateImage(dev, &c, NULL, &images[i]));
   VkMemoryRequirements req;
   pGetImageMemoryRequirements(dev, images[i], &req);
   if (i == 0) {
      VkBufferCreateInfo bc = {.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=BYTES,
                               .usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT};
      OK(pCreateBuffer(dev,&bc,NULL,&alias_buffer));
      VkMemoryRequirements br;
      pGetBufferMemoryRequirements(dev,alias_buffer,&br);
      req.memoryTypeBits &= br.memoryTypeBits;
      if (req.size < br.size) req.size = br.size;
      alias_size = BYTES;
   }
   image_mem[i] = alloc_mem(req, i == 0 && host_target ?
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0);
   OK(pBindImageMemory(dev, images[i], image_mem[i], 0));
   VkImageViewCreateInfo v = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = images[i],
      .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   OK(pCreateImageView(dev, &v, NULL, &views[i]));
}

static void
make_buffer(VkBuffer *b, VkBufferUsageFlags usage, void **map, VkDeviceMemory *memory)
{
   VkBufferCreateInfo c = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BYTES, .usage = usage};
   OK(pCreateBuffer(dev, &c, NULL, b));
   VkMemoryRequirements req;
   pGetBufferMemoryRequirements(dev, *b, &req);
   VkDeviceMemory m = alloc_mem(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   *memory = m;
   OK(pBindBufferMemory(dev, *b, m, 0));
   OK(pMapMemory(dev, m, 0, BYTES, 0, map));
}

static void
begin(VkCommandBuffer c, VkCommandBufferUsageFlags flags)
{
   VkCommandBufferBeginInfo b = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = flags};
   OK(pBeginCommandBuffer(c, &b));
}

static void
submit(VkCommandBuffer c)
{
   VkSubmitInfo s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c};
   OK(pQueueSubmit(queue, 1, &s, VK_NULL_HANDLE));
   OK(pQueueWaitIdle(queue));
}

static void
barrier(VkCommandBuffer c, VkImage image, VkImageLayout old, VkImageLayout newlayout)
{
   VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = old, .newLayout = newlayout, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
   pCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       0, 0, NULL, 0, NULL, 1, &b);
}

static VkShaderModule
shader(const uint32_t *p, size_t n)
{
   VkShaderModuleCreateInfo c = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n, .pCode = p};
   VkShaderModule s; OK(pCreateShaderModule(dev, &c, NULL, &s)); return s;
}

static void
make_framebuffer(unsigned i)
{
   VkImageView attachments[2] = {views[0],views[1]};
   if (i>=4) { attachments[0]=views[2]; attachments[1]=views[0]; }
   VkFramebufferCreateInfo fc = {.sType=VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,.renderPass=rp[i],
      .attachmentCount=i>=3 ? 2 : 1,.pAttachments=attachments,.width=W,.height=H,.layers=1};
   OK(pCreateFramebuffer(dev,&fc,NULL,&fb[i]));
}

static void
make_pipelines(void)
{
   VkPushConstantRange range = {VK_SHADER_STAGE_VERTEX_BIT, 0, 32};
   VkPipelineLayoutCreateInfo lc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
   OK(pCreatePipelineLayout(dev, &lc, NULL, &layout));
   VkShaderModule vs = shader(crc_vert, sizeof crc_vert), fs = shader(crc_frag, sizeof crc_frag);
   VkPipelineShaderStageCreateInfo stages[2] = {
      {.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_VERTEX_BIT,.module=vs,.pName="main"},
      {.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_FRAGMENT_BIT,.module=fs,.pName="main"}};
   VkPipelineVertexInputStateCreateInfo vi = {.sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   VkPipelineInputAssemblyStateCreateInfo ia = {.sType=VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                .topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkPipelineViewportStateCreateInfo vp = {.sType=VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,.viewportCount=1,.scissorCount=1};
   VkPipelineRasterizationStateCreateInfo rs = {.sType=VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode=VK_POLYGON_MODE_FILL,.cullMode=VK_CULL_MODE_NONE,.frontFace=VK_FRONT_FACE_COUNTER_CLOCKWISE,.lineWidth=1};
   VkPipelineMultisampleStateCreateInfo ms = {.sType=VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT};
   VkPipelineColorBlendAttachmentState ba[2] = {{.colorWriteMask=15},{.colorWriteMask=15}};
   VkPipelineColorBlendStateCreateInfo bs = {.sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,.attachmentCount=1,.pAttachments=ba};
   VkDynamicState ds[] = {VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo dyn = {.sType=VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,.dynamicStateCount=2,.pDynamicStates=ds};
   for (unsigned i=0; i<6; i++) {
      VkAttachmentDescription a[2] = {{.format=VK_FORMAT_R8G8B8A8_UNORM,.samples=VK_SAMPLE_COUNT_1_BIT,
         .loadOp=i==0 ? VK_ATTACHMENT_LOAD_OP_CLEAR : i==1 ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .storeOp=VK_ATTACHMENT_STORE_OP_STORE,.stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE,.initialLayout=VK_IMAGE_LAYOUT_GENERAL,.finalLayout=VK_IMAGE_LAYOUT_GENERAL}};
      VkAttachmentReference refs[2] = {{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},{1,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
      unsigned count = i>=3 ? 2 : 1;
      if (i>=3) {
         a[1] = a[0];
         a[0].loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;
         a[1].loadOp=i==3 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
         if (i>=4) {
            a[0].samples=VK_SAMPLE_COUNT_4_BIT;
            a[0].storeOp=i==5 ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
         }
      }
      VkSubpassDescription sub = {.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS,
         .colorAttachmentCount=i==3 ? 2 : 1,.pColorAttachments=refs,
         .pResolveAttachments=i>=4 ? &refs[1] : NULL};
      VkRenderPassCreateInfo rc = {.sType=VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,.attachmentCount=count,.pAttachments=a,.subpassCount=1,.pSubpasses=&sub};
      OK(pCreateRenderPass(dev,&rc,NULL,&rp[i]));
      make_framebuffer(i);
      ms.rasterizationSamples=i>=4 ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT;
      bs.attachmentCount=i==3 ? 2 : 1;
      VkGraphicsPipelineCreateInfo pc = {.sType=VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,.stageCount=2,.pStages=stages,
         .pVertexInputState=&vi,.pInputAssemblyState=&ia,.pViewportState=&vp,.pRasterizationState=&rs,
         .pMultisampleState=&ms,.pColorBlendState=&bs,.pDynamicState=&dyn,.layout=layout,.renderPass=rp[i]};
      OK(pCreateGraphicsPipelines(dev,VK_NULL_HANDLE,1,&pc,NULL,&pipeline[i]));
   }
   pDestroyShaderModule(dev,vs,NULL);
   pDestroyShaderModule(dev,fs,NULL);
}

/* Meta writes and MRT/resolve permanently retire a snapshot. Start each
 * appended scenario on a fresh eligible target rather than testing a dead
 * snapshot left by an earlier case. */
static void
fresh_target(void)
{
   for (unsigned i=0;i<6;i++) pDestroyFramebuffer(dev,fb[i],NULL);
   pDestroyImageView(dev,views[0],NULL);
   pDestroyImage(dev,images[0],NULL);
   pDestroyBuffer(dev,alias_buffer,NULL);
   pFreeMemory(dev,image_mem[0],NULL);
   make_image(0);
   for (unsigned i=0;i<6;i++) make_framebuffer(i);
   OK(pResetCommandBuffer(cmd,0)); begin(cmd,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
   barrier(cmd,images[0],VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL);
   barrier(cmd,images[1],VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   VkClearColorValue source = {.float32={0.875f,0.125f,0.75f,1}};
   VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
   pCmdClearColorImage(cmd,images[1],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&source,1,&all);
   barrier(cmd,images[1],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
   OK(pEndCommandBuffer(cmd)); submit(cmd);
}

static const VkClearColorValue colors[] = {
   {.float32={0.125f,0.25f,0.5f,1}}, {.float32={0.5f,0.125f,0.25f,1}},
   {.float32={0.25f,0.5f,0.125f,1}}, {.float32={0.75f,0.25f,0.125f,1}}
};
static const VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
static const VkBufferImageCopy bic = {.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={W,H,1}};

static void
render(VkCommandBuffer c, unsigned mode, unsigned clear, int variant, int partial)
{
   VkClearValue cv[2] = {{.color=colors[clear]},{.color=colors[clear]}};
   VkRect2D area = partial ? (VkRect2D){{25,25},{950,550}} : (VkRect2D){{0,0},{W,H}};
   VkRenderPassBeginInfo b = {.sType=VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,.renderPass=rp[mode],
      .framebuffer=fb[mode],.renderArea=area,.clearValueCount=mode>=3 ? 2 : 1,.pClearValues=cv};
   pCmdBeginRenderPass(c,&b,VK_SUBPASS_CONTENTS_INLINE);
   if (variant >= 0) {
      pCmdBindPipeline(c,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline[mode]);
      VkViewport v = {0,0,W,H,0,1}; pCmdSetViewport(c,0,1,&v);
      unsigned count = variant >= 2 ? 1 : 60;
      for (unsigned i=0;i<count;i++) {
         unsigned x=i%10, y=i/10;
         VkRect2D r=variant==2 ? (VkRect2D){{30,30},{900,540}} :
                    variant==3 ? (VkRect2D){{100,100},{20,20}} :
                    (VkRect2D){{(int)(x*100),(int)(y*100)},{100,100}};
         float pc[8]={0,0,1,1, ((x*3+y*5+1)%11)/10.0f,
                      ((x*7+y*2+2)%13)/12.0f, ((x*5+y*3+3)%9)/8.0f,1};
         if (variant>=2) { pc[4]=1; pc[5]=0; pc[6]=1; }
         pCmdSetScissor(c,0,1,&r);
         pCmdPushConstants(c,layout,VK_SHADER_STAGE_VERTEX_BIT,0,sizeof pc,pc);
         pCmdDraw(c,3,1,0,0);
      }
      if (variant==1) {
         VkRect2D r={{720,450},{20,20}};
         float pc[8]={0,0,1,1,1,0,1,1};
         pCmdSetScissor(c,0,1,&r);
         pCmdPushConstants(c,layout,VK_SHADER_STAGE_VERTEX_BIT,0,sizeof pc,pc);
         pCmdDraw(c,3,1,0,0);
      }
   }
   pCmdEndRenderPass(c);
}

static void
read_hash(const char *name)
{
   OK(pResetCommandBuffer(cmd,0)); begin(cmd,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
   barrier(cmd,images[0],VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   pCmdCopyImageToBuffer(cmd,images[0],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback,1,&bic);
   barrier(cmd,images[0],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
   VkMemoryBarrier m = {.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
   pCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&m,0,NULL,0,NULL);
   OK(pEndCommandBuffer(cmd)); submit(cmd);
   uint64_t h=UINT64_C(14695981039346656037);
   for (size_t i=0;i<BYTES;i++) { h^=((uint8_t *)rdmap)[i]; h*=UINT64_C(1099511628211); }
   printf("step %03u %s.%s fnv1a64=%016llx\n",++step,group,name,(unsigned long long)h); fflush(stdout);
}

static void
pass(const char *name, unsigned mode, unsigned clear, int variant, int partial)
{
   OK(pResetCommandBuffer(cmd,0)); begin(cmd,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
   render(cmd,mode,clear,variant,partial);
   OK(pEndCommandBuffer(cmd)); submit(cmd); read_hash(name);
}

static void
transfer(const char *name, unsigned kind)
{
   OK(pResetCommandBuffer(cmd,0)); begin(cmd,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
   if (kind==0 || kind==3) {
      barrier(cmd,images[1],VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      barrier(cmd,images[0],VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkImageCopy r = {.srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
                       .dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.extent={W,H,1}};
      if (kind==0)
         pCmdCopyImage(cmd,images[1],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,images[0],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&r);
      else {
         VkImageBlit blit = {.srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
                             .dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
                             .srcOffsets={{0,0,0},{W,H,1}},.dstOffsets={{0,0,0},{W,H,1}}};
         pCmdBlitImage(cmd,images[1],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,images[0],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&blit,VK_FILTER_NEAREST);
      }
      barrier(cmd,images[1],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
   } else {
      barrier(cmd,images[0],VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      if (kind==1) pCmdClearColorImage(cmd,images[0],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&colors[2],1,&whole);
      else pCmdCopyBufferToImage(cmd,upload,images[0],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&bic);
   }
   barrier(cmd,images[0],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
   OK(pEndCommandBuffer(cmd)); submit(cmd); read_hash(name);
}

enum hazard {
   PARTIAL, LOAD, COPY, UPLOAD, CLEAR_IMAGE, BLIT, MSAA, INLINE_MSAA, MRT,
   FILL_ALIAS, CPU_ALIAS, CLEAR_ONLY, DONTCARE, CLEAR_ATTACHMENTS, REUSE,
   SECONDARY, DISCARD
};

static void
run_hazard(enum hazard h)
{
   if (h==PARTIAL) { pass("hazard",0,1,2,1); return; }
   if (h==LOAD) { pass("hazard",1,0,2,0); return; }
   if (h==COPY || h==UPLOAD || h==CLEAR_IMAGE || h==BLIT) {
      transfer("hazard",h==COPY ? 0 : h==UPLOAD ? 2 : h==CLEAR_IMAGE ? 1 : 3); return;
   }
   if (h==MSAA || h==INLINE_MSAA || h==MRT) {
      pass("hazard",h==MRT ? 3 : h==MSAA ? 4 : 5,1,2,0); return;
   }
   if (h==CLEAR_ONLY) { pass("hazard",0,1,-1,0); return; }
   if (h==REUSE) {
      OK(pResetCommandBuffer(reused,0)); begin(reused,0);
      render(reused,0,1,2,0); OK(pEndCommandBuffer(reused));
      submit(reused); read_hash("hazard_first");
      submit(reused); read_hash("hazard_second");
      return;
   }
   if (h==CPU_ALIAS || h==FILL_ALIAS) {
      OK(pBindBufferMemory(dev,alias_buffer,image_mem[0],0));
      if (h==CPU_ALIAS) {
         void *p; OK(pMapMemory(dev,image_mem[0],0,alias_size,0,&p));
         memset(p,0x9b,(size_t)alias_size); pUnmapMemory(dev,image_mem[0]);
      }
   }
   OK(pResetCommandBuffer(cmd,0)); begin(cmd,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
   if (h==FILL_ALIAS || h==CPU_ALIAS) {
      if (h==FILL_ALIAS) pCmdFillBuffer(cmd,alias_buffer,0,alias_size,0x3f82a511);
      VkMemoryBarrier b = {.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask=h==FILL_ALIAS ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_HOST_WRITE_BIT,
         .dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
      pCmdPipelineBarrier(cmd,h==FILL_ALIAS ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_HOST_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,0,1,&b,0,NULL,0,NULL);
      /* Aliased image contents are undefined; only hash after a full redraw. */
      render(cmd,0,0,0,0);
   } else if (h==DONTCARE) {
      /* Unwritten pixels are undefined until restored; never hash them. */
      render(cmd,2,0,3,0);
      /* Vulkan 1.0 equivalent of a synchronization2 colour-write ->
       * colour-read/write image barrier; this test requests API 1.0. */
      VkImageMemoryBarrier b = {.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .oldLayout=VK_IMAGE_LAYOUT_GENERAL, .newLayout=VK_IMAGE_LAYOUT_GENERAL,
         .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
         .image=images[0], .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
      pCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,0,0,NULL,0,NULL,1,&b);
      render(cmd,0,0,0,0);
   } else if (h==DISCARD) {
      barrier(cmd,images[0],VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      barrier(cmd,images[0],VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
      render(cmd,0,0,0,0);
   } else if (h==CLEAR_ATTACHMENTS) {
      VkClearValue cv={.color=colors[1]};
      VkRenderPassBeginInfo bi={.sType=VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,.renderPass=rp[0],.framebuffer=fb[0],
         .renderArea={{0,0},{W,H}},.clearValueCount=1,.pClearValues=&cv};
      pCmdBeginRenderPass(cmd,&bi,VK_SUBPASS_CONTENTS_INLINE);
      VkClearAttachment a={.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT,.colorAttachment=0,.clearValue={.color=colors[3]}};
      VkClearRect r={.rect={{20,20},{960,560}},.baseArrayLayer=0,.layerCount=1};
      pCmdClearAttachments(cmd,1,&a,1,&r); pCmdEndRenderPass(cmd);
   } else if (h==SECONDARY) {
      VkCommandBuffer sec;
      VkCommandBufferAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
         .commandPool=pool,.level=VK_COMMAND_BUFFER_LEVEL_SECONDARY,.commandBufferCount=1};
      OK(pAllocateCommandBuffers(dev,&ai,&sec));
      VkCommandBufferInheritanceInfo inheritance={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
      VkCommandBufferBeginInfo bi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
         .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,.pInheritanceInfo=&inheritance};
      OK(pBeginCommandBuffer(sec,&bi));
      VkImageCopy r={.srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
                     .dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.extent={W,H,1}};
      pCmdCopyImage(sec,images[1],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,images[0],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&r);
      OK(pEndCommandBuffer(sec));
      barrier(cmd,images[1],VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      barrier(cmd,images[0],VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      pCmdExecuteCommands(cmd,1,&sec);
      barrier(cmd,images[0],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
      barrier(cmd,images[1],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
   }
   OK(pEndCommandBuffer(cmd)); submit(cmd); read_hash("hazard");
}

static void
hazard_group(const char *name, enum hazard h)
{
   group=name; groups++; host_target=h==CPU_ALIAS; fresh_target();
   pass("before1",0,0,0,0); pass("before2",0,0,0,0); pass("before3",0,0,0,0);
   run_hazard(h);
   pass("after1",0,0,0,0); pass("after2",0,0,0,0);
   pass("change",0,0,1,0); pass("back",0,0,0,0);
}

int
main(void)
{
   atexit(summary);
   void *lib=dlopen("libvulkan.so.1",RTLD_NOW|RTLD_LOCAL);
   if (!lib) { fprintf(stderr,"ERROR step 01 dlopen %d (%s)\n",VK_ERROR_INITIALIZATION_FAILED,dlerror()); errors++; return 0; }
   PFN_vkGetInstanceProcAddr gipa=(PFN_vkGetInstanceProcAddr)dlsym(lib,"vkGetInstanceProcAddr");
   if (!gipa) { fprintf(stderr,"ERROR step 01 vkGetInstanceProcAddr %d\n",VK_ERROR_INITIALIZATION_FAILED); errors++; return 0; }
   PFN_vkCreateInstance CreateInstance=(PFN_vkCreateInstance)gipa(NULL,"vkCreateInstance");
   if (!CreateInstance) { fprintf(stderr,"ERROR step 01 vkCreateInstance %d\n",VK_ERROR_INITIALIZATION_FAILED); errors++; return 0; }
   VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.pApplicationName="crc_diff",.apiVersion=VK_API_VERSION_1_0};
   VkInstanceCreateInfo ic={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
   OK(CreateInstance(&ic,NULL,&inst));
#define LOAD(n) p##n=(PFN_vk##n)gipa(inst,"vk" #n);
   LOAD(DestroyInstance) LOAD(EnumeratePhysicalDevices) LOAD(GetPhysicalDeviceQueueFamilyProperties)
   LOAD(GetPhysicalDeviceMemoryProperties) LOAD(CreateDevice) LOAD(GetDeviceProcAddr)
#undef LOAD
   uint32_t np=0; OK(pEnumeratePhysicalDevices(inst,&np,NULL));
   if (!np) { fprintf(stderr,"ERROR step 01 vkEnumeratePhysicalDevices %d\n",VK_ERROR_INITIALIZATION_FAILED); errors++; return 0; }
   VkPhysicalDevice *ps=calloc(np,sizeof *ps); OK(pEnumeratePhysicalDevices(inst,&np,ps));
   VkPhysicalDevice pd=ps[0]; free(ps);
   uint32_t nq=0; pGetPhysicalDeviceQueueFamilyProperties(pd,&nq,NULL);
   VkQueueFamilyProperties *qs=calloc(nq,sizeof *qs); pGetPhysicalDeviceQueueFamilyProperties(pd,&nq,qs);
   uint32_t q=0; while(q<nq && !(qs[q].queueFlags&VK_QUEUE_GRAPHICS_BIT)) q++; free(qs);
   if(q==nq) { fprintf(stderr,"ERROR step 01 graphics_queue %d\n",VK_ERROR_INITIALIZATION_FAILED); errors++; return 0; }
   float priority=1; VkDeviceQueueCreateInfo qc={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueFamilyIndex=q,.queueCount=1,.pQueuePriorities=&priority};
   VkDeviceCreateInfo dc={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.queueCreateInfoCount=1,.pQueueCreateInfos=&qc};
   OK(pCreateDevice(pd,&dc,NULL,&dev)); pGetPhysicalDeviceMemoryProperties(pd,&mp);
#define LOAD(n) if (!p##n) p##n=(PFN_vk##n)pGetDeviceProcAddr(dev,"vk" #n);
   FNS(LOAD)
#undef LOAD
   pGetDeviceQueue(dev,q,0,&queue);
   make_image(0); make_image(1); make_image(2);
   make_buffer(&upload,VK_BUFFER_USAGE_TRANSFER_SRC_BIT,&upmap,&upload_mem);
   make_buffer(&readback,VK_BUFFER_USAGE_TRANSFER_DST_BIT,&rdmap,&readback_mem);
   for (unsigned y=0;y<H;y++) for(unsigned x=0;x<W;x++) {
      uint8_t *p=(uint8_t *)upmap+4*(y*W+x);
      p[0]=(uint8_t)(x/8); p[1]=(uint8_t)(y/4); p[2]=0x57; p[3]=255;
   }
   VkCommandPoolCreateInfo pc={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,.queueFamilyIndex=q};
   OK(pCreateCommandPool(dev,&pc,NULL,&pool));
   VkCommandBufferAllocateInfo ca={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};
   OK(pAllocateCommandBuffers(dev,&ca,&cmd)); OK(pAllocateCommandBuffers(dev,&ca,&reused));
   make_pipelines();
   begin(cmd,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
   for(unsigned i=0;i<3;i++) barrier(cmd,images[i],VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL);
   barrier(cmd,images[1],VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   pCmdClearColorImage(cmd,images[1],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&colors[3],1,&whole);
   barrier(cmd,images[1],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL);
   OK(pEndCommandBuffer(cmd)); submit(cmd);
   group="control"; groups++; fresh_target();
   for (unsigned i=0;i<6;i++) pass("same",0,0,0,0);
   pass("change",0,0,1,0); pass("back",0,0,0,0);
   group="long"; groups++; fresh_target();
   for (unsigned i=0;i<200;i++) pass("same",0,0,0,0);
   pass("change",0,0,1,0); pass("back",0,0,0,0);
   hazard_group("partial",PARTIAL);
   hazard_group("load",LOAD);
   hazard_group("copy_image",COPY);
   hazard_group("upload",UPLOAD);
   hazard_group("clear_image",CLEAR_IMAGE);
   hazard_group("blit",BLIT);
   hazard_group("msaa",MSAA);
   hazard_group("inline_msaa",INLINE_MSAA);
   hazard_group("mrt",MRT);
   hazard_group("alias_fill",FILL_ALIAS);
   hazard_group("alias_cpu",CPU_ALIAS);
   hazard_group("clear_only",CLEAR_ONLY);
   hazard_group("dontcare",DONTCARE);
   hazard_group("clear_attachments",CLEAR_ATTACHMENTS);
   hazard_group("reused",REUSE);
   hazard_group("secondary",SECONDARY);
   hazard_group("discard",DISCARD);
   pDestroyCommandPool(dev,pool,NULL);
   for (unsigned i=0;i<6;i++) {
      pDestroyPipeline(dev,pipeline[i],NULL);
      pDestroyFramebuffer(dev,fb[i],NULL);
      pDestroyRenderPass(dev,rp[i],NULL);
   }
   pDestroyPipelineLayout(dev,layout,NULL);
   pUnmapMemory(dev,upload_mem); pUnmapMemory(dev,readback_mem);
   pDestroyBuffer(dev,upload,NULL); pDestroyBuffer(dev,readback,NULL);
   pDestroyBuffer(dev,alias_buffer,NULL);
   pFreeMemory(dev,upload_mem,NULL); pFreeMemory(dev,readback_mem,NULL);
   for (unsigned i=0;i<3;i++) {
      pDestroyImageView(dev,views[i],NULL); pDestroyImage(dev,images[i],NULL);
      pFreeMemory(dev,image_mem[i],NULL);
   }
   pDestroyDevice(dev,NULL); pDestroyInstance(inst,NULL); dlclose(lib);
   return 0;
}
