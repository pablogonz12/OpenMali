/* SPDX-License-Identifier: MIT */
/* Standalone offscreen producer for partial renderArea LOAD/STORE.
 * One RGBA8 sample, 16 aligned 32px draws, two otherwise identical routes.
 * The CPU oracle includes every byte, not render bounds or a presentation proxy. */
#include <vulkan/vulkan.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 1152, HEIGHT = 448, STAMP = 32, PAD = 5, BYTES = WIDTH * HEIGHT * 4 };
static const uint32_t cols[] = {704, 736, 768, 800, 960, 992, 1024, 1056};
static const uint32_t rows[] = {352, 384};
static const uint8_t red[4] = {255, 0, 0, 255};

static void
die(const char *what)
{
   fprintf(stderr, "%s\n", what);
   exit(2);
}

#define VK_OK(call) do { \
   VkResult result = (call); \
   if (result != VK_SUCCESS) { \
      fprintf(stderr, "%s failed (%d)\n", #call, result); \
      exit(2); \
   } \
} while (0)

static uint8_t *
pixel(uint8_t *map, uint32_t x, uint32_t y)
{
   return map + ((size_t)y * WIDTH + x) * 4;
}

static void
seed_pixel(uint8_t out[4], uint32_t x, uint32_t y)
{
   out[0] = (uint8_t)(x + 17 * y + x / 256);
   out[1] = (uint8_t)(3 * x + y + y / 32);
   out[2] = (uint8_t)((x ^ (y * 13)) >> 1);
   out[3] = 127; /* Always distinct from the fragment shader's red. */
}

/* Deliberately independent of the recorder's scissor tables. */
static int
in_stamp(uint32_t x, uint32_t y)
{
   return y >= 352 && y < 416 &&
          ((x >= 704 && x < 832) || (x >= 960 && x < 1088));
}

static int
check_image(const char *route, const uint8_t *data, uint32_t *bad_x, uint32_t *bad_y)
{
   for (uint32_t y = 0; y < HEIGHT; ++y) {
      for (uint32_t x = 0; x < WIDTH; ++x) {
         uint8_t seed[4];
         seed_pixel(seed, x, y);
         const int inside = in_stamp(x, y);
         const uint8_t *want = inside ? red : seed;
         const uint8_t *got = data + ((size_t)y * WIDTH + x) * 4;
         if (memcmp(want, got, 4)) {
            fprintf(stderr, "%s: x=%u y=%u %s expected=%02x%02x%02x%02x got=%02x%02x%02x%02x\n",
                    route, x, y, inside ? "inside-stamp" : "outside-stamps",
                    (unsigned)want[0], (unsigned)want[1], (unsigned)want[2], (unsigned)want[3],
                    (unsigned)got[0], (unsigned)got[1], (unsigned)got[2], (unsigned)got[3]);
            if (bad_x) *bad_x = x;
            if (bad_y) *bad_y = y;
            return 0;
         }
      }
   }
   return 1;
}

static int
oracle_selftest(void)
{
   uint8_t *map = malloc(BYTES);
   if (!map) die("allocation failed");
   /* Build the synthetic readback from producer stamp geometry, not the oracle. */
   for (uint32_t y = 0; y < HEIGHT; ++y)
      for (uint32_t x = 0; x < WIDTH; ++x)
         seed_pixel(pixel(map, x, y), x, y);
   for (size_t j = 0; j < sizeof rows / sizeof *rows; ++j)
      for (size_t i = 0; i < sizeof cols / sizeof *cols; ++i)
         for (uint32_t y = rows[j]; y < rows[j] + STAMP; ++y)
            for (uint32_t x = cols[i]; x < cols[i] + STAMP; ++x)
               memcpy(pixel(map, x, y), red, 4);
   if (!check_image("cpu-control", map, NULL, NULL)) die("synthetic healthy readback rejected");
   pixel(map, 767, 351)[3] ^= 1;
   uint32_t x, y;
   if (check_image("expected-rejection: outside write", map, &x, &y) || x != 767 || y != 351)
      die("outside-stamp corruption was not identified");
   pixel(map, 767, 351)[3] ^= 1;
   for (y = 384; y < 416; ++y)
      for (x = 1024; x < 1056; ++x)
         seed_pixel(pixel(map, x, y), x, y);
   if (check_image("expected-rejection: stale rectangle", map, &x, &y) || x != 1024 || y != 384)
      die("stale rectangle was not identified");
   free(map);
   puts("PASS CPU-only oracle: healthy bytes, outside write and stale rectangle controls");
   return 0;
}

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties memories;
static const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
static const VkRect2D full = {{0, 0}, {WIDTH, HEIGHT}};

struct buffer {
   VkBuffer buffer;
   VkDeviceMemory memory;
   uint8_t *map;
};
struct target {
   VkImage image;
   VkDeviceMemory memory;
   VkImageView view;
   VkFramebuffer fb;
};

static VkDeviceMemory
memory(VkMemoryRequirements req, VkMemoryPropertyFlags flags)
{
   uint32_t i = 0;
   while (i < memories.memoryTypeCount &&
          (!(req.memoryTypeBits & (1u << i)) ||
           (memories.memoryTypes[i].propertyFlags & flags) != flags))
      ++i;
   if (i == memories.memoryTypeCount) die("no requested memory type");
   const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                    .allocationSize = req.size, .memoryTypeIndex = i};
   VkDeviceMemory mem;
   VK_OK(vkAllocateMemory(dev, &info, NULL, &mem));
   return mem;
}

static struct buffer
make_buffer(VkDeviceSize size, VkBufferUsageFlags usage)
{
   struct buffer b;
   const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
   VK_OK(vkCreateBuffer(dev, &info, NULL, &b.buffer));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, b.buffer, &req);
   b.memory = memory(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   VK_OK(vkBindBufferMemory(dev, b.buffer, b.memory, 0));
   void *map;
   VK_OK(vkMapMemory(dev, b.memory, 0, size, 0, &map));
   b.map = map;
   return b;
}

static void
free_buffer(struct buffer b)
{
   vkUnmapMemory(dev, b.memory);
   vkDestroyBuffer(dev, b.buffer, NULL);
   vkFreeMemory(dev, b.memory, NULL);
}

static struct target
make_target(VkRenderPass pass)
{
   struct target t;
   const VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {WIDTH, HEIGHT, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
   VK_OK(vkCreateImage(dev, &info, NULL, &t.image));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, t.image, &req);
   t.memory = memory(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   VK_OK(vkBindImageMemory(dev, t.image, t.memory, 0));
   const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t.image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = range};
   VK_OK(vkCreateImageView(dev, &view, NULL, &t.view));
   const VkFramebufferCreateInfo fb = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass,
      .attachmentCount = 1, .pAttachments = &t.view, .width = WIDTH, .height = HEIGHT, .layers = 1};
   VK_OK(vkCreateFramebuffer(dev, &fb, NULL, &t.fb));
   return t;
}

static void
free_target(struct target t)
{
   vkDestroyFramebuffer(dev, t.fb, NULL);
   vkDestroyImageView(dev, t.view, NULL);
   vkDestroyImage(dev, t.image, NULL);
   vkFreeMemory(dev, t.memory, NULL);
}

static VkShaderModule
shader(const char *dir, const char *name)
{
   char path[PATH_MAX];
   int n = snprintf(path, sizeof path, "%s/%s", dir, name);
   if (n < 0 || (size_t)n >= sizeof(path)) die("shader path too long");
   FILE *f = fopen(path, "rb");
   if (!f || fseek(f, 0, SEEK_END)) die("cannot open shader");
   long size = ftell(f);
   if (size <= 0 || size > 65536 || size % 4 || fseek(f, 0, SEEK_SET)) die("invalid shader length");
   uint32_t *code = malloc((size_t)size);
   if (!code || fread(code, 1, (size_t)size, f) != (size_t)size) die("incomplete shader");
   fclose(f);
   const VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                         .codeSize = (size_t)size, .pCode = code};
   VkShaderModule m;
   VK_OK(vkCreateShaderModule(dev, &info, NULL, &m));
   free(code);
   return m;
}

static VkRenderPass
make_pass(void)
{
   const VkAttachmentDescription ad = {.format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    .colorAttachmentCount = 1, .pColorAttachments = &ref};
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &ad, .subpassCount = 1, .pSubpasses = &sub};
   VkRenderPass pass;
   VK_OK(vkCreateRenderPass(dev, &info, NULL, &pass));
   return pass;
}

static VkPipeline
make_pipeline(VkRenderPass pass, VkPipelineLayout layout, const char *dir)
{
   const VkShaderModule vs = shader(dir, "quad.vert.spv"), fs = shader(dir, "solid.frag.spv");
   const VkPipelineShaderStageCreateInfo stages[] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
       .module = vs, .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
       .module = fs, .pName = "main"},
   };
   const VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   const VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                       .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   const VkViewport viewport = {0, 0, WIDTH, HEIGHT, 0.0f, 1.0f};
   const VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
       .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &full};
   const VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
       .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
   const VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   const VkPipelineColorBlendAttachmentState rgba = {.colorWriteMask = 15};
   const VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                      .attachmentCount = 1, .pAttachments = &rgba};
   const VkDynamicState scissor = VK_DYNAMIC_STATE_SCISSOR;
   const VkPipelineDynamicStateCreateInfo dyn = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                .dynamicStateCount = 1, .pDynamicStates = &scissor};
   const VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
       .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
       .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
       .pColorBlendState = &blend, .pDynamicState = &dyn, .layout = layout, .renderPass = pass};
   VkPipeline pipeline;
   VK_OK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &info, NULL, &pipeline));
   vkDestroyShaderModule(dev, fs, NULL);
   vkDestroyShaderModule(dev, vs, NULL);
   return pipeline;
}

static void
transition(VkCommandBuffer cb, VkImage image, VkImageLayout old, VkImageLayout next,
           VkPipelineStageFlags src, VkPipelineStageFlags dst, VkAccessFlags before, VkAccessFlags after)
{
   const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = before, .dstAccessMask = after, .oldLayout = old, .newLayout = next,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image, .subresourceRange = range};
   vkCmdPipelineBarrier(cb, src, dst, 0, 0, NULL, 0, NULL, 1, &barrier);
}

static void
record(VkCommandBuffer cb, struct target t, VkRenderPass pass, VkPipeline pipe, VkPipelineLayout layout,
       VkBuffer initial, VkBuffer readback, int partial, VkDeviceSize out_offset)
{
   const VkImageLayout color = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   const VkPipelineStageFlags output = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
   const VkAccessFlags write = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
   const VkAccessFlags load_store = write | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
   const VkPipelineStageFlags transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
   VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .imageExtent = {WIDTH, HEIGHT, 1}};
   transition(cb, t.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, transfer, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
   vkCmdCopyBufferToImage(cb, initial, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
   transition(cb, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, color,
              transfer, output, VK_ACCESS_TRANSFER_WRITE_BIT, load_store);
   for (size_t j = 0; j < sizeof rows / sizeof *rows; ++j) {
      for (size_t i = 0; i < sizeof cols / sizeof *cols; ++i) {
         const int32_t x = (int32_t)cols[i], y = (int32_t)rows[j];
         const VkRect2D sc = {{x, y}, {STAMP, STAMP}};
         /* Keep a LOAD-preserved border inside the partial area, while
          * feeding identical scissor, geometry and shader to both routes. */
         const VkRect2D region = {{x - PAD, y - PAD}, {STAMP + 2 * PAD, STAMP + 2 * PAD}};
         const VkRenderPassBeginInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                             .renderPass = pass, .framebuffer = t.fb,
                                             .renderArea = partial ? region : full};
         const float pc[4] = {1, 1, 0, 0};
         vkCmdBeginRenderPass(cb, &info, VK_SUBPASS_CONTENTS_INLINE);
         vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
         vkCmdSetScissor(cb, 0, 1, &sc);
         vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), pc);
         vkCmdDraw(cb, 6, 1, 0, 0);
         vkCmdEndRenderPass(cb);
         transition(cb, t.image, color, color, output, output, write, load_store);
      }
   }
   transition(cb, t.image, color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              output, transfer, write, VK_ACCESS_TRANSFER_READ_BIT);
   copy.bufferOffset = out_offset;
   vkCmdCopyImageToBuffer(cb, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
}

static VkPhysicalDevice
select_gpu(VkInstance instance, const char *wanted)
{
   uint32_t count = 0;
   VK_OK(vkEnumeratePhysicalDevices(instance, &count, NULL));
   if (!count) die("no Vulkan device");
   VkPhysicalDevice *devices = calloc(count, sizeof(*devices));
   if (!devices) die("device allocation failed");
   VK_OK(vkEnumeratePhysicalDevices(instance, &count, devices));
   VkPhysicalDevice physical = VK_NULL_HANDLE;
   for (uint32_t i = 0; i < count; ++i) {
      VkPhysicalDeviceProperties props;
      vkGetPhysicalDeviceProperties(devices[i], &props);
      if (strstr(props.deviceName, wanted)) {
         if (physical) die("ambiguous device selector");
         if (strstr(props.deviceName, "fake backend")) die("fake driver cannot produce pixels");
         fprintf(stderr, "Vulkan device: %s\n", props.deviceName);
         physical = devices[i];
      }
   }
   free(devices);
   if (!physical) die("expected Vulkan device missing");
   return physical;
}

int
main(int argc, char **argv)
{
   if (argc == 2 && !strcmp(argv[1], "--oracle-selftest")) return oracle_selftest();
   if (argc != 5 || strcmp(argv[1], "--expect-device") || !argv[2][0] || strcmp(argv[3], "--spv-dir"))
      die("usage: t_color_partial_pixels --oracle-selftest | --expect-device TEXT --spv-dir DIR");
   const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_0};
   const VkInstanceCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   VK_OK(vkCreateInstance(&ii, NULL, &instance));
   const VkPhysicalDevice physical = select_gpu(instance, argv[2]);
   vkGetPhysicalDeviceMemoryProperties(physical, &memories);
   uint32_t count = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
   VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
   if (!families) die("queue allocation failed");
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
   uint32_t family = 0;
   while (family < count && (!(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !families[family].queueCount))
      ++family;
   free(families);
   if (family == count) die("no graphics queue");
   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family,
                                      .queueCount = 1, .pQueuePriorities = &prio};
   const VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                 .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi};
   VK_OK(vkCreateDevice(physical, &di, NULL, &dev));
   VkQueue queue;
   vkGetDeviceQueue(dev, family, 0, &queue);
   const VkRenderPass pass = make_pass();
   const VkPushConstantRange pc = {.stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .size = 16};
   const VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                          .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
   VkPipelineLayout layout;
   VK_OK(vkCreatePipelineLayout(dev, &li, NULL, &layout));
   const VkPipeline pipe = make_pipeline(pass, layout, argv[4]);
   struct target targets[2] = {make_target(pass), make_target(pass)};
   struct buffer seed = make_buffer(BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   struct buffer out = make_buffer(2 * BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   for (uint32_t y = 0; y < HEIGHT; ++y)
      for (uint32_t x = 0; x < WIDTH; ++x)
         seed_pixel(pixel(seed.map, x, y), x, y);
   memset(out.map, 0, 2 * BYTES);

   const VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
   VkCommandPool pool;
   VK_OK(vkCreateCommandPool(dev, &pi, NULL, &pool));
   const VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cb;
   VK_OK(vkAllocateCommandBuffers(dev, &ai, &cb));
   const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                          .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   VK_OK(vkBeginCommandBuffer(cb, &begin));
   for (int i = 0; i < 2; ++i)
      record(cb, targets[i], pass, pipe, layout, seed.buffer, out.buffer, i, i * (VkDeviceSize)BYTES);
   const VkBufferMemoryBarrier visible = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .buffer = out.buffer, .size = VK_WHOLE_SIZE};
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                        0, 0, NULL, 1, &visible, 0, NULL);
   VK_OK(vkEndCommandBuffer(cb));
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
   const VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   VK_OK(vkCreateFence(dev, &fi, NULL, &fence));
   VK_OK(vkQueueSubmit(queue, 1, &submit, fence));
   VK_OK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull));
   const int full_ok = check_image("full", out.map, NULL, NULL);
   const int partial_ok = check_image("partial", out.map + BYTES, NULL, NULL);
   const int ok = full_ok && partial_ok;
   if (ok) printf("PASS routes=2 draws_per_route=16 width=%d height=%d checked_bytes=%d\n", WIDTH, HEIGHT, 2 * BYTES);
   vkDestroyFence(dev, fence, NULL);
   vkDestroyCommandPool(dev, pool, NULL);
   free_buffer(out);
   free_buffer(seed);
   for (int i = 0; i < 2; ++i) free_target(targets[i]);
   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyPipelineLayout(dev, layout, NULL);
   vkDestroyRenderPass(dev, pass, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(instance, NULL);
   return ok ? 0 : 1;
}
