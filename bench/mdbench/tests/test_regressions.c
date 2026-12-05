// SPDX-License-Identifier: MIT
/* Host-only command arguments, failure propagation and timestamp arithmetic. No ICD or device is opened. */
#define main mdbench_application_main
#include "../src/mdbench.c"
#undef main
#include <assert.h>
#include <sys/wait.h>

static VkRenderPass created_for[16];
static unsigned pipeline_count;
static int reject_particles;
static unsigned readback_step;
static VkImage copied_from;
static VkBuffer copied_to;

static void VKAPI_PTR fake_copy(VkCommandBuffer cb, VkImage img, VkImageLayout layout,
                                VkBuffer buffer, uint32_t count, const VkBufferImageCopy *regions)
{
   assert(readback_step++ == 0 && count == 1 && layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   assert(regions->imageExtent.width == TW && regions->imageExtent.height == TH);
   copied_from = img; copied_to = buffer;
}

static void VKAPI_PTR fake_host_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                                        VkDependencyFlags flags, uint32_t nm, const VkMemoryBarrier *m,
                                        uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im)
{
   assert(readback_step++ == 1 && src == VK_PIPELINE_STAGE_TRANSFER_BIT && dst == VK_PIPELINE_STAGE_HOST_BIT);
   assert(!flags && !nm && nb == 1 && !ni && b->sType == VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
   assert(b->srcAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT && b->dstAccessMask == VK_ACCESS_HOST_READ_BIT);
   assert(b->srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED && b->dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
   assert(b->buffer == copied_to && b->offset == 0 && b->size == VK_WHOLE_SIZE);
}

static VkResult VKAPI_PTR fake_shader(VkDevice d, const VkShaderModuleCreateInfo *ci,
                                      const VkAllocationCallbacks *a, VkShaderModule *out)
{
   *out = (VkShaderModule)(uintptr_t)1;
   return VK_SUCCESS;
}

static void VKAPI_PTR fake_destroy_shader(VkDevice d, VkShaderModule s, const VkAllocationCallbacks *a) {}

static VkResult VKAPI_PTR fake_pipeline(VkDevice d, VkPipelineCache cache, uint32_t count,
                                        const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                        VkPipeline *out)
{
   assert(count == 1 && pipeline_count < 16);
   created_for[pipeline_count++] = ci->renderPass;
   if (reject_particles && ci->pVertexInputState->vertexBindingDescriptionCount &&
       ci->pVertexInputState->pVertexBindingDescriptions[0].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   *out = (VkPipeline)(uintptr_t)pipeline_count;
   return VK_SUCCESS;
}

static void test_pipeline_passes(void)
{
   CreateShaderModule = fake_shader;
   DestroyShaderModule = fake_destroy_shader;
   CreateGraphicsPipelines = fake_pipeline;
   rp = (VkRenderPass)(uintptr_t)1;
   rp_scene = (VkRenderPass)(uintptr_t)2;
   rp_shadow = (VkRenderPass)(uintptr_t)3;
   O.scene = SC_MEGA;
   O.mega_skip = 0;
   create_graphics_pipelines();
   assert(pipeline_count == 12);
   for (unsigned i = 0; i < 10; i++) assert(created_for[i] == rp_scene);
   assert(created_for[10] == rp_shadow && created_for[11] == rp);
   pipeline_count = 0;
   O.scene = SC_CUBE;
   create_graphics_pipelines();
   assert(pipeline_count == 10);
   for (unsigned i = 0; i < pipeline_count; i++) assert(created_for[i] == rp);
}

static void test_particle_failures(void)
{
   /* scene, skip mask, groups (-1 = default), expected exit */
   const int cases[][4] = {{SC_MEGA, 0, -1, 1}, {SC_MEGA, 2, -1, 0}, {SC_MEGA, 4, -1, 1},
                           {SC_MEGA, 0, 0, 0}, {SC_COMPUTE, 0, -1, 1}, {SC_COMPUTE, 0, 0, 0},
                           {SC_MIXED, 0, -1, 1}, {SC_MIXED, 0, 0, 0},
                           {SC_CUBE, 0, -1, 0}, {SC_CUBE, 0, 1, 1}};
   for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
      pid_t child = fork();
      assert(child >= 0);
      if (!child) {
         assert(freopen("/dev/null", "w", stdout));
         assert(freopen("/dev/null", "w", stderr));
         O.scene = cases[i][0]; O.mega_skip = cases[i][1]; O.groups = cases[i][2];
         pipeline_count = 0; reject_particles = 1;
         create_graphics_pipelines();
         _exit(0);
      }
      int status;
      assert(waitpid(child, &status, 0) == child);
      assert(WIFEXITED(status) && WEXITSTATUS(status) == cases[i][3]);
   }
}

static void test_timestamp_intervals(void)
{
   r_reserve();
   const uint64_t wrap = 1ull << 36;
   vmask = wrap - 1;
   ts_period_ms = 0.25;
   uint64_t ts[TS_PER_FRAME] = {wrap - 10, 20, 4, 12, wrap - 4};
   record_timestamps(0, ts, 1);
   assert(R.gpu[0] == 7.5 && R.tsh[0] == 2.0 && R.tsc[0] == 2.0 && R.tpo[0] == 2.0);
   ts[0] = wrap - 100;  /* More compute changes total time, never the shadow interval. */
   record_timestamps(0, ts, 1);
   assert(R.gpu[0] == 30.0 && R.tsh[0] == 2.0);
   vmask = UINT64_MAX;
   assert(timestamp_ms(UINT64_MAX - 2, 3) == 1.5);
   assert(timestamp_ms(100, 120) == 5.0);
   R.tsh[0] = R.tsc[0] = R.tpo[0] = NAN;
   record_timestamps(0, (uint64_t[TS_PER_FRAME]){100, 120}, 0);
   assert(R.gpu[0] == 5.0 && isnan(R.tsh[0]) && isnan(R.tsc[0]) && isnan(R.tpo[0]));
}

static void test_readback_selection(void)
{
   tcolor[0].img = (VkImage)(uintptr_t)1;
   scene_img[0].img = (VkImage)(uintptr_t)2;
   O.scene = SC_MEGA; g_headless = 1; O.mega_skip = 4;
   assert(readback_image(0) == scene_img[0].img);
   O.mega_skip = 0;
   assert(readback_image(0) == tcolor[0].img);
   O.mega_skip = 4; g_headless = 0;
   assert(readback_image(0) == tcolor[0].img);
   g_headless = 1; O.scene = SC_CUBE;
   assert(readback_image(0) == tcolor[0].img);
}

static void test_readback_visibility(void)
{
   CmdCopyImageToBuffer = fake_copy;
   CmdPipelineBarrier = fake_host_barrier;
   O.scene = SC_MEGA; g_headless = 1;
   for (unsigned i = 0; i < 2; i++) {
      O.mega_skip = i ? 4 : 0;
      VkBuffer buffer = (VkBuffer)(uintptr_t)(i + 3);
      readback_step = 0;
      copy_readback((VkCommandBuffer)(uintptr_t)5, 0, buffer);
      assert(readback_step == 2 && copied_to == buffer);
      assert(copied_from == (i ? scene_img[0].img : tcolor[0].img));
   }
}

int main(void)
{
   test_pipeline_passes();
   test_particle_failures();
   test_timestamp_intervals();
   test_readback_selection();
   test_readback_visibility();
   puts("mdbench host regressions: OK");
   return 0;
}
