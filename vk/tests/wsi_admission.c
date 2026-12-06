/* SPDX-License-Identifier: MIT
 * Independent software XCB feature gate; no pixel/damage assertions.
 * Outside contract: private X socket/namespace, package-owned CPU ICD and
 * timeout -k 2 20. No default display, Vulkan ICD, or settings fallbacks.
 */
#define VK_USE_PLATFORM_XCB_KHR
#include <vulkan/vulkan.h>
#include <xcb/xcb.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 1088, HEIGHT = 64, MAX_IMAGES = 32, MAX_PROBES = 16 };
static const uint64_t WAIT = 1000000000;
static const VkImageUsageFlags USAGE = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

#include "wsi_history_oracle.h"

static bool digits(const char *s)
{
    if (!s || *s++ != ':' || !*s) return false;
    size_t n = 0;
    for (; *s; ++s) if (*s < '0' || *s > '9' || ++n > 5) return false;
    return true;
}

static int status(const char *kind, const char *why, int rc)
{
    printf("%s %s\n", kind, why);
    return rc;
}

#define FAIL(s) do { rc = status("FAIL", s, 1); goto done; } while (0)
#define UNSUP(s) do { rc = status("UNSUPPORTED", s, 77); goto done; } while (0)
#define VK(call) do { VkResult vr_ = (call); if (vr_ != VK_SUCCESS) { \
    printf("FAIL %s result=%d\n", #call, (int)vr_); rc = 1; goto done; } } while (0)

static bool named(const VkExtensionProperties *props, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; ++i) if (!strcmp(props[i].extensionName, name)) return true;
    return false;
}

int main(int argc, char **argv)
{
    const char *display = getenv("DISPLAY");
    const char *icd = getenv("VK_DRIVER_FILES"), *legacy = getenv("VK_ICD_FILENAMES");
    const bool pixels = argc == 4 && (!strcmp(argv[3], "--history-pixels") ||
                                      !strcmp(argv[3], "--history-negative"));
    const bool negative = pixels && !strcmp(argv[3], "--history-negative");
    if ((!pixels && argc != 3) || strcmp(argv[1], "--private-display") || !digits(display) ||
        strcmp(argv[2], display))
        return status("REFUSED", "EXPLICIT_PRIVATE_XCB_REQUIRED", 2);
    if (!icd || *icd != '/' || strchr(icd, ':') || !legacy || strcmp(icd, legacy))
        return status("REFUSED", "SINGLE_EXPLICIT_ICD_REQUIRED", 2);

    VkInstance in = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence acquire = VK_NULL_HANDLE, submitted = VK_NULL_HANDLE, released = VK_NULL_HANDLE;
    bool visit_incomplete = false;
    VkSemaphore done_sem[MAX_IMAGES] = {0};
    VkImage image[MAX_IMAGES] = {0};
    struct HistoryIo history = {0};
    int image_scene[MAX_IMAGES], scene = 0;
    for (uint32_t i = 0; i < MAX_IMAGES; ++i) image_scene[i] = -1;
    const VkImageUsageFlags use = USAGE | (pixels ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0);
    bool initialized[MAX_IMAGES] = {0};
    uint32_t last_present[MAX_IMAGES] = {0};
    xcb_connection_t *xc = NULL;
    xcb_window_t window = 0;
    int rc = 1, screen = 0;
    uint32_t n = 0;
    VkExtensionProperties exts[256];

    uint32_t loader = 0;
    VK(vkEnumerateInstanceVersion(&loader));
    if (loader < VK_API_VERSION_1_2) UNSUP("VK12_DRIVER_ID_UNAVAILABLE");
    VK(vkEnumerateInstanceExtensionProperties(NULL, &n, NULL));
    if (n > 256) FAIL("INSTANCE_EXTENSION_LIMIT");
    VK(vkEnumerateInstanceExtensionProperties(NULL, &n, exts));
    const char *inst_ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME,
        VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME};
    if (!named(exts, n, inst_ext[0]) || !named(exts, n, inst_ext[1])) UNSUP("XCB_EXTENSIONS");
    if (!named(exts, n, inst_ext[2]) || !named(exts, n, inst_ext[3])) UNSUP("PRESENT_FENCE_INSTANCE_EXTENSIONS");
    VkApplicationInfo ai = {.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion=VK_API_VERSION_1_2};
    VkInstanceCreateInfo ii = {.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo=&ai,
        .enabledExtensionCount=4, .ppEnabledExtensionNames=inst_ext};
    VK(vkCreateInstance(&ii, NULL, &in));
    VK(vkEnumeratePhysicalDevices(in, &n, NULL));
    if (!n) UNSUP("NO_VULKAN_DEVICE");
    if (n != 1) FAIL("EXPECTED_EXACTLY_ONE_DEVICE");
    VkPhysicalDevice gpu;
    VK(vkEnumeratePhysicalDevices(in, &n, &gpu));
    if (n != 1) FAIL("DEVICE_ENUMERATION_CHANGED");
    VkPhysicalDeviceDriverProperties dp = {.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 pp = {.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext=&dp};
    vkGetPhysicalDeviceProperties2(gpu, &pp);
    printf("device_type=%u driver_id=%u\n", (unsigned)pp.properties.deviceType, (unsigned)dp.driverID);
    if (pp.properties.apiVersion < VK_API_VERSION_1_2 ||
        pp.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU || dp.driverID != VK_DRIVER_ID_MESA_LLVMPIPE)
        FAIL("NOT_CPU_LLVMPIPE");

    xc = xcb_connect(display, &screen);
    if (!xc || xcb_connection_has_error(xc)) FAIL("PRIVATE_XCB_CONNECT");
    xcb_screen_iterator_t si = xcb_setup_roots_iterator(xcb_get_setup(xc));
    for (int i = 0; i < screen && si.rem; ++i) xcb_screen_next(&si);
    if (!si.rem) FAIL("XCB_SCREEN");
    xcb_screen_t *xs = si.data;
    window = xcb_generate_id(xc);
    xcb_generic_error_t *xe = xcb_request_check(xc, xcb_create_window_checked(xc,
        XCB_COPY_FROM_PARENT, window, xs->root, 0, 0, WIDTH, HEIGHT, 0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT, xs->root_visual, 0, NULL));
    if (xe) { free(xe); window = 0; FAIL("XCB_CREATE_WINDOW"); }
    xe = xcb_request_check(xc, xcb_map_window_checked(xc, window));
    if (xe) { free(xe); FAIL("XCB_MAP_WINDOW"); }
    VkXcbSurfaceCreateInfoKHR xi = {.sType=VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
        .connection=xc, .window=window};
    VK(vkCreateXcbSurfaceKHR(in, &xi, NULL, &surface));

    VkQueueFamilyProperties qp[64];
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, NULL);
    if (n > 64) FAIL("QUEUE_FAMILY_LIMIT");
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, qp);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < n; ++i) {
        VkBool32 support;
        VK(vkGetPhysicalDeviceSurfaceSupportKHR(gpu, i, surface, &support));
        if (support && qp[i].queueCount && (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            family = i;
            break;
        }
    }
    if (family == UINT32_MAX) UNSUP("GRAPHICS_PRESENT_QUEUE");
    VK(vkEnumerateDeviceExtensionProperties(gpu, NULL, &n, NULL));
    if (n > 256) FAIL("DEVICE_EXTENSION_LIMIT");
    VK(vkEnumerateDeviceExtensionProperties(gpu, NULL, &n, exts));
    if (!named(exts, n, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) UNSUP("SWAPCHAIN_EXTENSION");
    if (!named(exts, n, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) UNSUP("PRESENT_FENCE_DEVICE_EXTENSION");
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT m1 = {
        .sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 f2 = {.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext=&m1};
    vkGetPhysicalDeviceFeatures2(gpu, &f2);
    if (!m1.swapchainMaintenance1) UNSUP("PRESENT_FENCE_FEATURE");
    printf("incremental_present_advertised=%u (not exercised)\n",
           (unsigned)named(exts, n, VK_KHR_INCREMENTAL_PRESENT_EXTENSION_NAME));

    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps));
    printf("supportedUsageFlags=0x%x requiredUsageFlags=0x%x minImages=%u maxImages=%u\n",
           caps.supportedUsageFlags, use, caps.minImageCount, caps.maxImageCount);
    if ((caps.supportedUsageFlags & USAGE) != USAGE) UNSUP("COLOR_ATTACHMENT_OR_TRANSFER_SRC");
    if (pixels && (caps.supportedUsageFlags & use) != use) UNSUP("HISTORY_TRANSFER_DST_USAGE");
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) extent = (VkExtent2D){WIDTH, HEIGHT};
    if (extent.width != WIDTH || extent.height != HEIGHT ||
        WIDTH < caps.minImageExtent.width || WIDTH > caps.maxImageExtent.width ||
        HEIGHT < caps.minImageExtent.height || HEIGHT > caps.maxImageExtent.height ||
        !(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) UNSUP("TEST_GEOMETRY");
    if (caps.minImageCount >= MAX_IMAGES || (caps.maxImageCount && caps.maxImageCount < 2)) UNSUP("MULTI_IMAGE_COUNT");

    VkSurfaceFormatKHR formats[64], format = {0};
    VK(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, NULL));
    if (!n) UNSUP("SURFACE_FORMATS");
    if (n > 64) FAIL("FORMAT_LIMIT");
    VK(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, formats));
    for (uint32_t i = 0; i < n; ++i) {
        VkFormat f = formats[i].format;
        if (f != VK_FORMAT_B8G8R8A8_UNORM && f != VK_FORMAT_R8G8B8A8_UNORM) continue;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(gpu, f, &fp);
        VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                     (pixels ? VK_FORMAT_FEATURE_TRANSFER_DST_BIT : 0);
        if ((fp.optimalTilingFeatures & needed) == needed) { format = formats[i]; break; }
    }
    if (format.format == VK_FORMAT_UNDEFINED) UNSUP("RGBA8_TRANSFER_FORMAT");

    const float priority = 1.f;
    VkDeviceQueueCreateInfo qi = {.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex=family, .queueCount=1, .pQueuePriorities=&priority};
    const char *swapext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME};
    VkDeviceCreateInfo di = {.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext=&m1, .queueCreateInfoCount=1, .pQueueCreateInfos=&qi, .enabledExtensionCount=2, .ppEnabledExtensionNames=swapext};
    VK(vkCreateDevice(gpu, &di, NULL, &dev));
    VkQueue q;
    vkGetDeviceQueue(dev, family, 0, &q);
    uint32_t request = caps.minImageCount + 1;
    if (caps.maxImageCount && request > caps.maxImageCount) request = caps.maxImageCount;
    if (request < 2) UNSUP("MULTI_IMAGE_COUNT");
    VkSwapchainCreateInfoKHR ci = {.sType=VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface=surface, .minImageCount=request, .imageFormat=format.format, .imageColorSpace=format.colorSpace,
        .imageExtent=extent, .imageArrayLayers=1, .imageUsage=use, .imageSharingMode=VK_SHARING_MODE_EXCLUSIVE,
        .preTransform=caps.currentTransform, .compositeAlpha=VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode=VK_PRESENT_MODE_FIFO_KHR, .clipped=VK_TRUE};
    VK(vkCreateSwapchainKHR(dev, &ci, NULL, &chain));
    VK(vkGetSwapchainImagesKHR(dev, chain, &n, NULL));
    if (n < request || n > MAX_IMAGES) FAIL("ACTUAL_IMAGE_COUNT");
    VK(vkGetSwapchainImagesKHR(dev, chain, &n, image));
    printf("actual_images=%u\n", n);
    if (pixels) {
        VkResult hr = history_io_init(gpu, dev, &history);
        if (hr == VK_ERROR_FEATURE_NOT_PRESENT) UNSUP("HISTORY_COHERENT_READBACK");
        if (hr != VK_SUCCESS) FAIL("HISTORY_READBACK_ALLOCATION");
    }

    VkSemaphoreCreateInfo si2 = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < n; ++i) VK(vkCreateSemaphore(dev, &si2, NULL, &done_sem[i]));
    VkFenceCreateInfo fi = {.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(dev, &fi, NULL, &acquire));
    VK(vkCreateFence(dev, &fi, NULL, &submitted));
    VK(vkCreateFence(dev, &fi, NULL, &released));
    VkCommandPoolCreateInfo pi = {.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex=family};
    VK(vkCreateCommandPool(dev, &pi, NULL, &pool));
    VkCommandBufferAllocateInfo bi = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool=pool, .level=VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount=1};
    VkCommandBuffer cb;
    VK(vkAllocateCommandBuffers(dev, &bi, &cb));

    uint32_t prev = UINT32_MAX, reuse = 0;
    for (uint32_t seq = 1; seq <= MAX_PROBES && !reuse; ++seq) {
        uint32_t i = UINT32_MAX;
        /* Only one app-acquired image at a time; no promise of index order. */
        VkResult ar = vkAcquireNextImageKHR(dev, chain, WAIT, VK_NULL_HANDLE, acquire, &i);
        if (ar == VK_TIMEOUT || ar == VK_NOT_READY) FAIL("ACQUIRE_NOT_READY");
        visit_incomplete = (ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR);
        if (ar != VK_SUCCESS || i >= n) FAIL("ACQUIRE_OR_GENERATION_CHANGED");
        VK(vkWaitForFences(dev, 1, &acquire, VK_TRUE, WAIT));
        VK(vkResetFences(dev, 1, &acquire));
        VK(vkResetCommandPool(dev, pool, 0));
        VkCommandBufferBeginInfo begin = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK(vkBeginCommandBuffer(cb, &begin));
        int next_scene = scene;
        bool decisive = false;
        if (pixels) {
            /* A then any distinct B; only prior A scene 0 can prove repair.
             * Other index orders keep probing without assuming reuse. */
            if (scene == 0 && prev != UINT32_MAX && prev != i) next_scene = 1;
            else if (scene == 1 && prev != i && image_scene[i] == 0) {
                next_scene = 2;
                decisive = true;
            }
            history_record(cb, image[i], history.buf, image_scene[i], next_scene, negative && decisive);
        } else if (!initialized[i]) {
            /* The initial content is intentionally undefined; this is not a pixel test. */
            VkImageMemoryBarrier bar = {.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .oldLayout=VK_IMAGE_LAYOUT_UNDEFINED, .newLayout=VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
                .image=image[i], .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                0, 0, NULL, 0, NULL, 1, &bar);
        }
        VK(vkEndCommandBuffer(cb));
        VkSubmitInfo sub = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount=1, .pCommandBuffers=&cb,
            .signalSemaphoreCount=1, .pSignalSemaphores=&done_sem[i]};
        VK(vkQueueSubmit(q, 1, &sub, submitted));
        if (pixels) {
            VK(vkWaitForFences(dev, 1, &submitted, VK_TRUE, WAIT));
            if (decisive) {
                printf("history_reacquired_scene0 seq=%u image=%u previous_use_seq=%u previous_image=%u checked_bytes=%u\n",
                       seq, i, last_present[i], prev, (unsigned)HISTORY_BYTES);
            }
            if (!history_check(&history, next_scene)) FAIL("HISTORY_PRE_PRESENT_BYTES");
            /* Negative control must fail on scene 2; never present it. */
            if (negative && decisive) FAIL("HISTORY_NEGATIVE_UNEXPECTED_MATCH");
        }
        VkResult each = VK_NOT_READY;
        VkSwapchainPresentFenceInfoEXT present_fence = {
            .sType=VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT, .swapchainCount=1, .pFences=&released};
        VkPresentInfoKHR p = {.sType=VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .pNext=&present_fence,
            .waitSemaphoreCount=1, .pWaitSemaphores=&done_sem[i], .swapchainCount=1,
            .pSwapchains=&chain, .pImageIndices=&i, .pResults=&each};
        VK(vkQueuePresentKHR(q, &p));
        if (each != VK_SUCCESS) FAIL("PRESENT_GENERATION_CHANGED");
        if (!pixels) VK(vkWaitForFences(dev, 1, &submitted, VK_TRUE, WAIT));
        VK(vkWaitForFences(dev, 1, &released, VK_TRUE, WAIT));
        VK(vkResetFences(dev, 1, &submitted));
        VK(vkResetFences(dev, 1, &released));
        visit_incomplete = false;
        printf("present_queued_seq=%u image=%u previous_use_seq=%u\n", seq, i, last_present[i]);
        if (pixels) {
            if (decisive) {
                printf("history_repaired_image=%u scene=%d checked_bytes=%u\n",
                       i, next_scene, (unsigned)HISTORY_BYTES);
                reuse = seq;
            }
            scene = image_scene[i] = next_scene;
        } else if (last_present[i] && prev != i) reuse = seq;
        initialized[i] = true;
        last_present[i] = seq;
        prev = i;
    }
    if (!reuse && pixels) UNSUP("NO_REACQUIRED_OLDER_HISTORY_IMAGE");
    if (!reuse) UNSUP("NO_DISTINCT_INTERVENING_PRESENT_BEFORE_REACQUIRE");
    rc = 0;

done:
    /* Do not destroy potentially in-use resources on a failed visit. The
     * isolated fixture process exit and outer timeout own error reclamation.
     * Every successfully visited image waited a present resource fence;
     * vkDeviceWaitIdle alone is not a present resource proof. */
    if (visit_incomplete) {
        fflush(stdout);
        _Exit(1);
    }
    if (dev) {
        history_io_finish(dev, &history);
        if (released) vkDestroyFence(dev, released, NULL);
        for (uint32_t i = 0; i < MAX_IMAGES; ++i) if (done_sem[i]) vkDestroySemaphore(dev, done_sem[i], NULL);
        if (submitted) vkDestroyFence(dev, submitted, NULL);
        if (acquire) vkDestroyFence(dev, acquire, NULL);
        if (pool) vkDestroyCommandPool(dev, pool, NULL);
        if (chain) vkDestroySwapchainKHR(dev, chain, NULL);
        vkDestroyDevice(dev, NULL);
    }
    if (surface) vkDestroySurfaceKHR(in, surface, NULL);
    if (in) vkDestroyInstance(in, NULL);
    if (xc) { if (window) xcb_destroy_window(xc, window); xcb_disconnect(xc); }
    if (rc) return rc;
    if (pixels) return status("PRE_PRESENT_PIXELS_READY", "SOFTWARE_HISTORY_BYTES_ONLY", 0);
    return status("FEATURE_READY", "ACTUAL_REACQUIRE_ONLY_NO_PIXEL_EVIDENCE", 0);
}
