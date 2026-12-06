/* SPDX-License-Identifier: MIT
 * Integrated only by the independent software-XCB wsi_admission fixture.
 * Phase 0: patterned A; phase 1: change E across x=1024 on B; phase 2:
 * upon reacquiring A, repair E and draw F. This does not test LOAD_OP or
 * the consumer. Grayscale RGB makes RGBA/BGRA storage order immaterial.
 */
struct HistoryRect { uint32_t x, y, w, h; uint8_t gray; };
static const struct HistoryRect history_e = {1009,18,32,19,201};
static const struct HistoryRect history_f = {152,28,41,16,219};
enum {
    HISTORY_BYTES = 4 * WIDTH * HEIGHT,
    HISTORY_E_OFFSET = HISTORY_BYTES,
    HISTORY_F_OFFSET = HISTORY_E_OFFSET + 4 * 32 * 19,
    HISTORY_OUT = HISTORY_F_OFFSET + 4 * 41 * 16,
};
struct HistoryIo { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; };

static void history_gray(uint8_t *p, uint8_t v)
{
    p[0] = p[1] = p[2] = v;
    p[3] = 255;
}

static VkResult history_io_init(VkPhysicalDevice gpu, VkDevice dev, struct HistoryIo *io)
{
    VkBufferCreateInfo b = {.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size=HISTORY_OUT+HISTORY_BYTES,
        .usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode=VK_SHARING_MODE_EXCLUSIVE};
    VkResult r = vkCreateBuffer(dev, &b, NULL, &io->buf);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties props;
    vkGetBufferMemoryRequirements(dev, io->buf, &req);
    vkGetPhysicalDeviceMemoryProperties(gpu, &props);
    const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t mt = UINT32_MAX;
    for (uint32_t t = 0; t < props.memoryTypeCount; ++t)
        if ((req.memoryTypeBits & (1u << t)) && (props.memoryTypes[t].propertyFlags & coherent) == coherent) {
            mt = t;
            break;
        }
    if (mt == UINT32_MAX) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkMemoryAllocateInfo a = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=req.size, .memoryTypeIndex=mt};
    r = vkAllocateMemory(dev, &a, NULL, &io->mem);
    if (r != VK_SUCCESS) return r;
    r = vkBindBufferMemory(dev, io->buf, io->mem, 0);
    if (r != VK_SUCCESS) return r;
    void *p = NULL;
    r = vkMapMemory(dev, io->mem, 0, VK_WHOLE_SIZE, 0, &p);
    if (r != VK_SUCCESS) return r;
    io->map = p;
    /* Generate the base differently from the per-coordinate readback oracle. */
    for (uint32_t y = 0; y < HEIGHT; ++y)
        for (uint32_t x = 0; x < WIDTH; ++x)
            history_gray(io->map + 4*(y*WIDTH+x), (uint8_t)((x%64) ^ ((7*y)%64)));
    for (uint32_t i = 0; i < history_e.w*history_e.h; ++i)
        history_gray(io->map + HISTORY_E_OFFSET + 4*i, history_e.gray);
    for (uint32_t i = 0; i < history_f.w*history_f.h; ++i)
        history_gray(io->map + HISTORY_F_OFFSET + 4*i, history_f.gray);
    return VK_SUCCESS;
}

static void history_io_finish(VkDevice dev, struct HistoryIo *io)
{
    if (io->map) vkUnmapMemory(dev, io->mem);
    if (io->buf) vkDestroyBuffer(dev, io->buf, NULL);
    if (io->mem) vkFreeMemory(dev, io->mem, NULL);
}

static VkBufferImageCopy history_copy(VkDeviceSize offset, struct HistoryRect rect)
{
    return (VkBufferImageCopy){.bufferOffset=offset,
        .imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
        .imageOffset={(int32_t)rect.x,(int32_t)rect.y,0}, .imageExtent={rect.w,rect.h,1}};
}

static void history_barrier(VkCommandBuffer cb, VkImage image,
    VkImageLayout old_layout, VkImageLayout new_layout, VkPipelineStageFlags src,
    VkPipelineStageFlags dst, VkAccessFlags old_access, VkAccessFlags new_access)
{
    const VkImageMemoryBarrier bar = {.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .oldLayout=old_layout, .newLayout=new_layout, .srcAccessMask=old_access, .dstAccessMask=new_access,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .image=image, .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    vkCmdPipelineBarrier(cb, src, dst, 0, 0, NULL, 0, NULL, 1, &bar);
}

/* Caller waited the acquire fence. previous==-1 is the only full seed.
 * On the deciding scene==2 previous==0, record only two disjoint rectangles.
 */
static void history_record(VkCommandBuffer cb, VkImage img, VkBuffer buf,
                           int previous, int scene, bool omit_history)
{
    const VkImageLayout dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkPipelineStageFlags transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkAccessFlags read = VK_ACCESS_TRANSFER_READ_BIT, write = VK_ACCESS_TRANSFER_WRITE_BIT;
    history_barrier(cb, img, previous < 0 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        dst, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, transfer, 0, write);
    if (previous < 0) {
        const VkBufferImageCopy base = history_copy(0, (struct HistoryRect){0,0,WIDTH,HEIGHT,0});
        vkCmdCopyBufferToImage(cb, buf, img, dst, 1, &base);
        if (scene >= 1) history_barrier(cb, img, dst, dst, transfer, transfer, write, write);
    }
    VkBufferImageCopy regions[2];
    uint32_t n = 0;
    if (scene >= 1 && previous < 1 && !omit_history) regions[n++] = history_copy(HISTORY_E_OFFSET, history_e);
    if (scene >= 2 && previous < 2) regions[n++] = history_copy(HISTORY_F_OFFSET, history_f);
    if (n) vkCmdCopyBufferToImage(cb, buf, img, dst, n, regions);
    history_barrier(cb, img, dst, src, transfer, transfer, write, read);
    const VkBufferImageCopy whole = history_copy(HISTORY_OUT, (struct HistoryRect){0,0,WIDTH,HEIGHT,0});
    vkCmdCopyImageToBuffer(cb, img, src, buf, 1, &whole);
    const VkBufferMemoryBarrier host = {.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=write, .dstAccessMask=VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=buf, .offset=HISTORY_OUT, .size=HISTORY_BYTES};
    vkCmdPipelineBarrier(cb, transfer, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &host, 0, NULL);
    history_barrier(cb, img, src, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, transfer,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, read, 0);
}

/* Independent full redraw; does not consult the record plan or HistoryRect. */
static bool history_check(const struct HistoryIo *io, int scene)
{
    const uint8_t *got = io->map + HISTORY_OUT;
    for (uint32_t y = 0; y < HEIGHT; ++y) {
        for (uint32_t x = 0; x < WIDTH; ++x) {
            uint8_t want = (uint8_t)((x ^ (7*y)) & 63);
            if (scene >= 2 && x >= 152 && x < 193 && y >= 28 && y < 44) want = 219;
            else if (scene >= 1 && x >= 1009 && x < 1041 && y >= 18 && y < 37) want = 201;
            for (uint32_t c = 0; c < 4; ++c) {
                uint8_t v = c == 3 ? 255 : want;
                if (*got != v) {
                    printf("PIXEL_MISMATCH scene=%d x=%u y=%u channel=%u expected=%u actual=%u\n",
                        scene, x, y, c, (unsigned)v, (unsigned)*got);
                    return false;
                }
                ++got;
            }
        }
    }
    return true;
}
