/* End-to-End Stereo Immersive VR Benchmark & Conformance Harness for Steam Frame.
 *
 * Loads libXrApiLayer_SF_vr_upscale.so via xrNegotiateLoaderApiLayerInterface over a
 * real Adreno 750 Turnip VkDevice and exercises the complete stereo OpenXR frame loop:
 *   864x864 Left/Right Eye VkImages -> Adreno pack_eye_s2d4_u8 -> sf_vr_cdspd (Hexagon v75)
 *   -> Adreno unpack_eye_foveated_u8 -> 1728x1728 Compositor VkImages -> xrEndFrame.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "../include/openxr_min.h"
#include "../include/sf_vr_shared_gaze.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <unordered_map>
#include <unistd.h>
#include <vector>
#include <time.h>

namespace {

static double nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

static uint32_t findMemType(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp = {};
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if (bits & (1u << i)) return i;
    }
    return 0;
}

// --- Minimal Real-Vulkan-Backed Mock OpenXR Runtime (stands in for vrclient.so) ---

struct MockRuntimeSwapchain {
    uint32_t                    width = 0;
    uint32_t                    height = 0;
    uint32_t                    arraySize = 1;
    uint64_t                    usageFlags = 0;
    VkFormat                    format = VK_FORMAT_R8G8B8A8_UNORM;
    VkDevice                    dev = VK_NULL_HANDLE;
    std::vector<VkImage>        images;
    std::vector<VkDeviceMemory> mems;
    std::vector<bool>           imgInitialized;
    uint32_t                    acqIdx = 0;
};

struct MockRuntimeState {
    uint32_t        recEyeW = 1728;
    uint32_t        recEyeH = 1728;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice         dev = VK_NULL_HANDLE;
    VkQueue          queue = VK_NULL_HANDLE;
    uint32_t         qf = 0;
    uint64_t         nextId = 0x77000001ULL;
    bool             sawFbFovExt = false;
    bool             sawMetaEyeExt = false;
    bool             eyeTrackValid = true;
    float            gazeX = 0.35f;
    float            gazeY = 0.20f;
    uint32_t         eyeTrackQueries = 0;
    int32_t          lastSubmittedX[2] = {0, 0};
    int32_t          lastSubmittedY[2] = {0, 0};
    uint32_t         lastSubmittedW[2] = {0, 0};
    uint32_t         lastSubmittedH[2] = {0, 0};
    XrSwapchain      lastSubmittedSc[2] = {nullptr, nullptr};
    XrSwapchain      lastQuadSc = nullptr;
    std::unordered_map<uint64_t, MockRuntimeSwapchain> swapchains;
};

static MockRuntimeState gRt;

static XrResult XRAPI_CALL rt_xrDestroyInstance(XrInstance) { return XR_SUCCESS; }

static XrResult XRAPI_CALL rt_xrEnumerateViewConfigurationViews(
    XrInstance, XrSystemId, XrViewConfigurationType viewType,
    uint32_t capIn, uint32_t* countOut, XrViewConfigurationView* views
) {
    if (viewType != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return XR_ERROR_VALIDATION_FAILURE;
    *countOut = 2;
    if (capIn == 0) return XR_SUCCESS;
    if (capIn < 2) return XR_ERROR_SIZE_INSUFFICIENT;
    for (int i = 0; i < 2; i++) {
        views[i].recommendedImageRectWidth = gRt.recEyeW;
        views[i].maxImageRectWidth = 4096;
        views[i].recommendedImageRectHeight = gRt.recEyeH;
        views[i].maxImageRectHeight = 4096;
        views[i].recommendedSwapchainSampleCount = 1;
        views[i].maxSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrGetVulkanDeviceExtensionsKHR(
    XrInstance, XrSystemId, uint32_t capIn, uint32_t* countOut, char* buf
) {
    const char* base = "";
    uint32_t len = 1;
    *countOut = len;
    if (capIn == 0) return XR_SUCCESS;
    if (capIn < len) return XR_ERROR_SIZE_INSUFFICIENT;
    buf[0] = '\0';
    (void)base;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrCreateVulkanDeviceKHR(
    XrInstance, const XrVulkanDeviceCreateInfoKHR* ci, VkDevice* vkDev, VkResult* vkRes
) {
    gRt.phys = ci->vulkanPhysicalDevice;
    VkResult r = vkCreateDevice(ci->vulkanPhysicalDevice, ci->vulkanCreateInfo, ci->vulkanAllocator, vkDev);
    *vkRes = r;
    if (r == VK_SUCCESS) gRt.dev = *vkDev;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrCreateSession(XrInstance, const XrSessionCreateInfo* sci, XrSession* session) {
    if (sci) {
        const auto* next = reinterpret_cast<const XrBaseInStructure*>(sci->next);
        while (next) {
            if (next->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) {
                const auto* vb = reinterpret_cast<const XrGraphicsBindingVulkanKHR*>(next);
                gRt.phys = vb->physicalDevice;
                gRt.dev = vb->device;
                gRt.qf = vb->queueFamilyIndex;
                vkGetDeviceQueue(gRt.dev, vb->queueFamilyIndex, vb->queueIndex, &gRt.queue);
                break;
            }
            next = next->next;
        }
    }
    *session = reinterpret_cast<XrSession>(0x66000001ULL);
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrDestroySession(XrSession) { return XR_SUCCESS; }

static XrResult XRAPI_CALL rt_xrCreateSwapchain(
    XrSession, const XrSwapchainCreateInfo* ci, XrSwapchain* swapchain
) {
    MockRuntimeSwapchain msc;
    msc.width = ci->width;
    msc.height = ci->height;
    msc.arraySize = ci->arraySize;
    msc.usageFlags = ci->usageFlags;
    msc.format = static_cast<VkFormat>(ci->format);
    msc.dev = gRt.dev;

    for (int i = 0; i < 2; i++) {
        VkImageCreateInfo ici = {};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = msc.format;
        ici.extent = {msc.width, msc.height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = msc.arraySize;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage img = VK_NULL_HANDLE;
        if (vkCreateImage(gRt.dev, &ici, nullptr, &img) != VK_SUCCESS) return XR_ERROR_RUNTIME_FAILURE;

        VkMemoryRequirements reqs = {};
        vkGetImageMemoryRequirements(gRt.dev, img, &reqs);
        uint32_t mt = findMemType(gRt.phys, reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, reqs.size, mt};
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (vkAllocateMemory(gRt.dev, &mai, nullptr, &mem) != VK_SUCCESS) return XR_ERROR_OUT_OF_MEMORY;
        if (vkBindImageMemory(gRt.dev, img, mem, 0) != VK_SUCCESS) return XR_ERROR_RUNTIME_FAILURE;

        msc.images.push_back(img);
        msc.mems.push_back(mem);
        msc.imgInitialized.push_back(false);
    }

    uint64_t id = gRt.nextId++;
    gRt.swapchains[id] = std::move(msc);
    *swapchain = reinterpret_cast<XrSwapchain>(id);
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrDestroySwapchain(XrSwapchain sc) {
    auto it = gRt.swapchains.find(reinterpret_cast<uint64_t>(sc));
    if (it == gRt.swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    vkDeviceWaitIdle(it->second.dev);
    for (VkImage img : it->second.images) vkDestroyImage(it->second.dev, img, nullptr);
    for (VkDeviceMemory m : it->second.mems) vkFreeMemory(it->second.dev, m, nullptr);
    gRt.swapchains.erase(it);
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrEnumerateSwapchainImages(
    XrSwapchain sc, uint32_t capIn, uint32_t* countOut, XrSwapchainImageBaseHeader* images
) {
    auto it = gRt.swapchains.find(reinterpret_cast<uint64_t>(sc));
    if (it == gRt.swapchains.end()) return XR_ERROR_HANDLE_INVALID;
    uint32_t n = static_cast<uint32_t>(it->second.images.size());
    *countOut = n;
    if (capIn == 0) return XR_SUCCESS;
    auto* vkImgs = reinterpret_cast<XrSwapchainImageVulkanKHR*>(images);
    for (uint32_t i = 0; i < n; i++) vkImgs[i].image = it->second.images[i];
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrAcquireSwapchainImage(XrSwapchain sc, const XrSwapchainImageAcquireInfo*, uint32_t* idx) {
    auto it = gRt.swapchains.find(reinterpret_cast<uint64_t>(sc));
    if (it == gRt.swapchains.end() || !idx || it->second.images.empty()) return XR_ERROR_HANDLE_INVALID;
    auto& msc = it->second;
    uint32_t cur = msc.acqIdx;
    *idx = cur;
    msc.acqIdx = (cur + 1u) % static_cast<uint32_t>(msc.images.size());
    if (!msc.imgInitialized[cur] && msc.dev != VK_NULL_HANDLE && gRt.queue != VK_NULL_HANDLE &&
        (msc.usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT)) {
        VkCommandPool cp = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, gRt.qf};
        if (vkCreateCommandPool(msc.dev, &cpci, nullptr, &cp) != VK_SUCCESS) return XR_ERROR_RUNTIME_FAILURE;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if (vkAllocateCommandBuffers(msc.dev, &cbai, &cb) != VK_SUCCESS) {
            vkDestroyCommandPool(msc.dev, cp, nullptr);
            return XR_ERROR_RUNTIME_FAILURE;
        }
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        if (vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) {
            vkDestroyCommandPool(msc.dev, cp, nullptr);
            return XR_ERROR_RUNTIME_FAILURE;
        }
        VkImageMemoryBarrier bar = {};
        bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bar.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.image = msc.images[cur];
        bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, msc.arraySize};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &bar);
        if (vkEndCommandBuffer(cb) != VK_SUCCESS) {
            vkDestroyCommandPool(msc.dev, cp, nullptr);
            return XR_ERROR_RUNTIME_FAILURE;
        }
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
        if (vkQueueSubmit(gRt.queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS ||
            vkQueueWaitIdle(gRt.queue) != VK_SUCCESS) {
            vkDestroyCommandPool(msc.dev, cp, nullptr);
            return XR_ERROR_RUNTIME_FAILURE;
        }
        vkDestroyCommandPool(msc.dev, cp, nullptr);
        msc.imgInitialized[cur] = true;
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrWaitSwapchainImage(XrSwapchain, const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
static XrResult XRAPI_CALL rt_xrReleaseSwapchainImage(XrSwapchain, const XrSwapchainImageReleaseInfo*) { return XR_SUCCESS; }

static XrResult XRAPI_CALL rt_xrGetFoveationEyeTrackedStateMETA(
    XrSession, XrFoveationEyeTrackedStateMETA* state
) {
    if (!state || state->type != XR_TYPE_FOVEATION_EYE_TRACKED_STATE_META) return XR_ERROR_VALIDATION_FAILURE;
    gRt.eyeTrackQueries++;
    state->foveationCenter[0] = {gRt.gazeX, -gRt.gazeY};
    state->foveationCenter[1] = {gRt.gazeX, -gRt.gazeY};
    state->flags = gRt.eyeTrackValid ? XR_FOVEATION_EYE_TRACKED_STATE_VALID_BIT_META : 0ULL;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrEndFrame(XrSession, const XrFrameEndInfo* fei) {
    if (!fei) return XR_ERROR_VALIDATION_FAILURE;
    for (uint32_t li = 0; li < fei->layerCount; li++) {
        const XrCompositionLayerBaseHeader* hdr = fei->layers[li];
        if (!hdr) continue;
        if (hdr->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(hdr);
            for (uint32_t i = 0; i < std::min<uint32_t>(2, proj->viewCount); i++) {
                uint64_t h = reinterpret_cast<uint64_t>(proj->views[i].subImage.swapchain);
                if (gRt.swapchains.find(h) == gRt.swapchains.end()) return XR_ERROR_HANDLE_INVALID;
                gRt.lastSubmittedX[i] = proj->views[i].subImage.imageRect.offset.x;
                gRt.lastSubmittedY[i] = proj->views[i].subImage.imageRect.offset.y;
                gRt.lastSubmittedW[i] = static_cast<uint32_t>(proj->views[i].subImage.imageRect.extent.width);
                gRt.lastSubmittedH[i] = static_cast<uint32_t>(proj->views[i].subImage.imageRect.extent.height);
                gRt.lastSubmittedSc[i] = proj->views[i].subImage.swapchain;
            }
        } else if (hdr->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            const auto* quad = reinterpret_cast<const XrCompositionLayerQuad*>(hdr);
            uint64_t h = reinterpret_cast<uint64_t>(quad->subImage.swapchain);
            // CRITICAL: Any synthetic/unregistered swapchain handle passed in a Quad layer MUST fail!
            if (gRt.swapchains.find(h) == gRt.swapchains.end()) return XR_ERROR_HANDLE_INVALID;
            gRt.lastQuadSc = quad->subImage.swapchain;
        }
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL rt_xrGetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
    #define MAP_FN(n) if (std::strcmp(name, #n) == 0) { *fn = reinterpret_cast<PFN_xrVoidFunction>(rt_##n); return XR_SUCCESS; }
    MAP_FN(xrDestroyInstance)
    MAP_FN(xrEnumerateViewConfigurationViews)
    MAP_FN(xrGetVulkanDeviceExtensionsKHR)
    MAP_FN(xrCreateVulkanDeviceKHR)
    MAP_FN(xrCreateSession)
    MAP_FN(xrDestroySession)
    MAP_FN(xrCreateSwapchain)
    MAP_FN(xrDestroySwapchain)
    MAP_FN(xrEnumerateSwapchainImages)
    MAP_FN(xrAcquireSwapchainImage)
    MAP_FN(xrWaitSwapchainImage)
    MAP_FN(xrReleaseSwapchainImage)
    MAP_FN(xrEndFrame)
    MAP_FN(xrGetFoveationEyeTrackedStateMETA)
    #undef MAP_FN
    *fn = nullptr;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

static XrResult XRAPI_CALL rt_CreateApiLayerInstance(
    const XrInstanceCreateInfo* ci, const XrApiLayerCreateInfo*, XrInstance* instance
) {
    if (ci && ci->enabledExtensionNames) {
        for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
            if (!ci->enabledExtensionNames[i]) continue;
            if (std::strcmp(ci->enabledExtensionNames[i], "XR_FB_foveation") == 0) gRt.sawFbFovExt = true;
            if (std::strcmp(ci->enabledExtensionNames[i], "XR_META_foveation_eye_tracked") == 0) gRt.sawMetaEyeExt = true;
        }
    }
    *instance = reinterpret_cast<XrInstance>(0x55000001ULL);
    return XR_SUCCESS;
}

static void uploadTestPattern(
    VkPhysicalDevice phys, VkDevice dev, VkQueue q, uint32_t qf,
    VkImage dstImg, uint32_t w, uint32_t h, uint32_t arrayLayer, int eye
) {
    VkDeviceSize sz = static_cast<VkDeviceSize>(w) * h * 4;
    VkBuffer stageBuf = VK_NULL_HANDLE;
    VkDeviceMemory stageMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    vkCreateBuffer(dev, &bci, nullptr, &stageBuf);
    VkMemoryRequirements reqs = {};
    vkGetBufferMemoryRequirements(dev, stageBuf, &reqs);
    uint32_t mt = findMemType(phys, reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, reqs.size, mt};
    vkAllocateMemory(dev, &mai, nullptr, &stageMem);
    vkBindBufferMemory(dev, stageBuf, stageMem, 0);

    uint8_t* ptr = nullptr;
    vkMapMemory(dev, stageMem, 0, sz, 0, reinterpret_cast<void**>(&ptr));
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            size_t o = (static_cast<size_t>(y) * w + x) * 4;
            ptr[o + 0] = static_cast<uint8_t>((x * 2 + y + eye * 17) & 0xFF);
            ptr[o + 1] = static_cast<uint8_t>((x + y * 3 + 40) & 0xFF);
            ptr[o + 2] = static_cast<uint8_t>((255 - (x & 0xFF)) & 0xFF);
            ptr[o + 3] = 255;
        }
    }
    vkUnmapMemory(dev, stageMem);

    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, qf};
    vkCreateCommandPool(dev, &cpci, nullptr, &cp);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(cb, &bi);
    VkImageMemoryBarrier pre = {};
    pre.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    pre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.image = dstImg;
    pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &pre);

    VkBufferImageCopy reg = {};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, arrayLayer, 1};
    reg.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cb, stageBuf, dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

    VkImageMemoryBarrier post = pre;
    post.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    post.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    post.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    post.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &post);
    vkEndCommandBuffer(cb);

    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
    vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(q);

    vkDestroyCommandPool(dev, cp, nullptr);
    vkDestroyBuffer(dev, stageBuf, nullptr);
    vkFreeMemory(dev, stageMem, nullptr);
}

static void downloadImageRgba(
    VkPhysicalDevice phys, VkDevice dev, VkQueue q, uint32_t qf,
    VkImage srcImg, uint32_t w, uint32_t h, uint32_t arrayLayer, const char* dumpPath
) {
    VkDeviceSize sz = static_cast<VkDeviceSize>(w) * h * 4;
    VkBuffer stageBuf = VK_NULL_HANDLE;
    VkDeviceMemory stageMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    vkCreateBuffer(dev, &bci, nullptr, &stageBuf);
    VkMemoryRequirements reqs = {};
    vkGetBufferMemoryRequirements(dev, stageBuf, &reqs);
    uint32_t mt = findMemType(phys, reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, reqs.size, mt};
    vkAllocateMemory(dev, &mai, nullptr, &stageMem);
    vkBindBufferMemory(dev, stageBuf, stageMem, 0);

    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, qf};
    vkCreateCommandPool(dev, &cpci, nullptr, &cp);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(cb, &bi);
    VkImageMemoryBarrier pre = {};
    pre.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    pre.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    pre.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    pre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.image = srcImg;
    pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &pre);

    VkBufferImageCopy reg = {};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, arrayLayer, 1};
    reg.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cb, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stageBuf, 1, &reg);
    vkEndCommandBuffer(cb);

    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
    vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(q);

    void* ptr = nullptr;
    vkMapMemory(dev, stageMem, 0, sz, 0, &ptr);
    FILE* f = std::fopen(dumpPath, "wb");
    if (f) {
        std::fwrite(ptr, 1, static_cast<size_t>(sz), f);
        std::fclose(f);
    }
    vkUnmapMemory(dev, stageMem);

    vkDestroyCommandPool(dev, cp, nullptr);
    vkDestroyBuffer(dev, stageBuf, nullptr);
    vkFreeMemory(dev, stageMem, nullptr);
}

} // namespace

int main(int argc, char** argv) {
    const char* layerSo = nullptr;
    const char* dumpRgba = nullptr;
    const char* dumpRightRgba = nullptr;
    bool multiview = false;
    bool runConformance = false;
    int warmup = 2;
    int repeats = 15;

    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--layer") == 0 && i + 1 < argc) layerSo = argv[++i];
        else if (std::strcmp(argv[i], "--dump-rgba") == 0 && i + 1 < argc) dumpRgba = argv[++i];
        else if (std::strcmp(argv[i], "--dump-right-rgba") == 0 && i + 1 < argc) dumpRightRgba = argv[++i];
        else if (std::strcmp(argv[i], "--multiview") == 0) multiview = true;
        else if (std::strcmp(argv[i], "--conformance") == 0) runConformance = true;
        else if (std::strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) warmup = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--repeats") == 0 && i + 1 < argc) repeats = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--eye-size") == 0 && i + 1 < argc) {
            gRt.recEyeW = gRt.recEyeH = static_cast<uint32_t>(std::atoi(argv[++i]));
        }
    }
    if (!layerSo) {
        std::fprintf(stderr, "Usage: %s --layer /path/to/libXrApiLayer_SF_vr_upscale.so [--eye-size 1728] [--warmup 2] [--repeats 15] [--dump-rgba out.rgba]\n", argv[0]);
        return 2;
    }

    void* dl = dlopen(layerSo, RTLD_NOW | RTLD_LOCAL);
    if (!dl) {
        std::fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }
    auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderApiLayerInterface>(
        dlsym(dl, "xrNegotiateLoaderApiLayerInterface"));
    auto getStats = reinterpret_cast<void (*)(SfVrLayerStats*, int)>(
        dlsym(dl, "sf_vr_layer_get_stats"));
    auto getLastGpuMs = reinterpret_cast<double (*)(void)>(
        dlsym(dl, "sf_vr_layer_get_last_gpu_ms"));
    if (!negotiate || !getStats) {
        std::fprintf(stderr, "missing OpenXR layer symbols\n");
        return 1;
    }

    XrNegotiateLoaderInfo loaderInfo = {
        XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, 1, sizeof(XrNegotiateLoaderInfo),
        1, 1, XR_MAKE_VERSION(1, 0, 0), XR_MAKE_VERSION(1, 1, 0)
    };
    XrNegotiateApiLayerRequest layerReq = {
        XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST, 1, sizeof(XrNegotiateApiLayerRequest),
        0, 0, nullptr, nullptr
    };
    if (negotiate(&loaderInfo, "XR_APILAYER_SF_vr_upscale", &layerReq) != XR_SUCCESS) {
        std::fprintf(stderr, "xrNegotiateLoaderApiLayerInterface failed\n");
        return 1;
    }

    XrApiLayerNextInfo nextInfo = {};
    nextInfo.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
    nextInfo.structVersion = 1;
    nextInfo.structSize = sizeof(nextInfo);
    std::strncpy(nextInfo.layerName, "XR_APILAYER_SF_vr_upscale", sizeof(nextInfo.layerName) - 1);
    nextInfo.nextGetInstanceProcAddr = rt_xrGetInstanceProcAddr;
    nextInfo.nextCreateApiLayerInstance = rt_CreateApiLayerInstance;

    XrApiLayerCreateInfo layerCi = {};
    layerCi.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
    layerCi.structVersion = 1;
    layerCi.structSize = sizeof(layerCi);
    layerCi.nextInfo = &nextInfo;

    XrInstanceCreateInfo ici = {XR_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, {"sf-vr-bench", 1, "sf", 1, XR_CURRENT_API_VERSION}, 0, nullptr, 0, nullptr};
    XrInstance xrInst = nullptr;
    if (layerReq.createApiLayerInstance(&ici, &layerCi, &xrInst) != XR_SUCCESS) {
        std::fprintf(stderr, "createApiLayerInstance failed\n");
        return 1;
    }

    auto resolve = [&](const char* name) -> PFN_xrVoidFunction {
        PFN_xrVoidFunction fn = nullptr;
        layerReq.getInstanceProcAddr(xrInst, name, &fn);
        return fn;
    };
    auto pfnEnumViews = reinterpret_cast<PFN_xrEnumerateViewConfigurationViews>(resolve("xrEnumerateViewConfigurationViews"));
    auto pfnCreateVkDev = reinterpret_cast<PFN_xrCreateVulkanDeviceKHR>(resolve("xrCreateVulkanDeviceKHR"));
    auto pfnCreateSession = reinterpret_cast<PFN_xrCreateSession>(resolve("xrCreateSession"));
    auto pfnDestroySession = reinterpret_cast<PFN_xrDestroySession>(resolve("xrDestroySession"));
    auto pfnCreateSc = reinterpret_cast<PFN_xrCreateSwapchain>(resolve("xrCreateSwapchain"));
    auto pfnDestroySc = reinterpret_cast<PFN_xrDestroySwapchain>(resolve("xrDestroySwapchain"));
    auto pfnEnumScImgs = reinterpret_cast<PFN_xrEnumerateSwapchainImages>(resolve("xrEnumerateSwapchainImages"));
    auto pfnAcqSc = reinterpret_cast<PFN_xrAcquireSwapchainImage>(resolve("xrAcquireSwapchainImage"));
    auto pfnWaitSc = reinterpret_cast<PFN_xrWaitSwapchainImage>(resolve("xrWaitSwapchainImage"));
    auto pfnRelSc = reinterpret_cast<PFN_xrReleaseSwapchainImage>(resolve("xrReleaseSwapchainImage"));
    auto pfnEndFrame = reinterpret_cast<PFN_xrEndFrame>(resolve("xrEndFrame"));
    auto pfnDestroyInst = reinterpret_cast<PFN_xrDestroyInstance>(resolve("xrDestroyInstance"));

    // 1. Check view downscaling (1728x1728 -> 864x864)
    uint32_t vCount = 0;
    XrViewConfigurationView views[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    pfnEnumViews(xrInst, 1, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &vCount, views);
    uint32_t appW = views[0].recommendedImageRectWidth;
    uint32_t appH = views[0].recommendedImageRectHeight;

    // 2. Create real Turnip Vulkan instance + device via layer's xrCreateVulkanDeviceKHR
    const char* instExts[] = {"VK_KHR_external_memory_capabilities"};
    VkApplicationInfo vkApp = {VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "sf-vr-bench", 1, "sf", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo vkIci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &vkApp, 0, nullptr, 1, instExts};
    VkInstance vkInst = VK_NULL_HANDLE;
    if (vkCreateInstance(&vkIci, nullptr, &vkInst) != VK_SUCCESS) return 1;

    uint32_t gpuCount = 0;
    vkEnumeratePhysicalDevices(vkInst, &gpuCount, nullptr);
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vkEnumeratePhysicalDevices(vkInst, &gpuCount, gpus.data());
    VkPhysicalDevice vkPhys = gpus[0];

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 0, nullptr, nullptr};
    XrVulkanDeviceCreateInfoKHR xrVkDci = {
        XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR, nullptr, 1, 0, vkGetInstanceProcAddr, vkPhys, &dci, nullptr
    };
    VkDevice vkDev = VK_NULL_HANDLE;
    VkResult vkRes = VK_ERROR_INITIALIZATION_FAILED;
    pfnCreateVkDev(xrInst, &xrVkDci, &vkDev, &vkRes);
    if (vkRes != VK_SUCCESS) return 1;
    VkQueue vkQ = VK_NULL_HANDLE;
    vkGetDeviceQueue(vkDev, 0, 0, &vkQ);

    // 3. Create OpenXR session + stereo Left/Right eye swapchains
    XrGraphicsBindingVulkanKHR bindVk = {XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR, nullptr, vkInst, vkPhys, vkDev, 0, 0};
    XrSessionCreateInfo sci = {XR_TYPE_SESSION_CREATE_INFO, &bindVk, 0, 1};
    XrSession xrSess = nullptr;
    pfnCreateSession(xrInst, &sci, &xrSess);

    XrSwapchain eyeSc[2] = {nullptr, nullptr};
    if (multiview) {
        XrSwapchainCreateInfo swci = {
            XR_TYPE_SWAPCHAIN_CREATE_INFO, nullptr, 0,
            XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT,
            VK_FORMAT_R8G8B8A8_SRGB, 1, appW, appH, 1, 2, 1
        };
        pfnCreateSc(xrSess, &swci, &eyeSc[0]);
        eyeSc[1] = eyeSc[0];
        uint32_t ic = 0;
        pfnEnumScImgs(eyeSc[0], 0, &ic, nullptr);
        std::vector<XrSwapchainImageVulkanKHR> imgs(ic, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE});
        pfnEnumScImgs(eyeSc[0], ic, &ic, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
        for (uint32_t k = 0; k < ic; k++) {
            uint32_t ai = 0;
            XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
            XrSwapchainImageWaitInfo wt = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
            XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};
            pfnAcqSc(eyeSc[0], &acq, &ai);
            pfnWaitSc(eyeSc[0], &wt);
            uploadTestPattern(vkPhys, vkDev, vkQ, 0, imgs[ai].image, appW, appH, 0, 0);
            uploadTestPattern(vkPhys, vkDev, vkQ, 0, imgs[ai].image, appW, appH, 1, 1);
            pfnRelSc(eyeSc[0], &rel);
        }
    } else {
        for (int e = 0; e < 2; e++) {
            XrSwapchainCreateInfo swci = {
                XR_TYPE_SWAPCHAIN_CREATE_INFO, nullptr, 0,
                XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT,
                VK_FORMAT_R8G8B8A8_UNORM, 1, appW, appH, 1, 1, 1
            };
            pfnCreateSc(xrSess, &swci, &eyeSc[e]);
            uint32_t ic = 0;
            pfnEnumScImgs(eyeSc[e], 0, &ic, nullptr);
            std::vector<XrSwapchainImageVulkanKHR> imgs(ic, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE});
            pfnEnumScImgs(eyeSc[e], ic, &ic, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
            for (uint32_t k = 0; k < ic; k++) {
                uint32_t ai = 0;
                XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
                XrSwapchainImageWaitInfo wt = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
                XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};
                pfnAcqSc(eyeSc[e], &acq, &ai);
                pfnWaitSc(eyeSc[e], &wt);
                uploadTestPattern(vkPhys, vkDev, vkQ, 0, imgs[ai].image, appW, appH, 0, e);
                pfnRelSc(eyeSc[e], &rel);
            }
        }
    }

    // 4. Stereo xrEndFrame timing loop
    std::vector<double> stereoEndMs, packMs, cdspMs, unpackMs, gpuHwMs;
    SfVrLayerStats dummyStats = {};
    for (int f = 0; f < warmup + repeats; f++) {
        if (f == warmup) getStats(&dummyStats, 1);

        int numSc = multiview ? 1 : 2;
        for (int e = 0; e < numSc; e++) {
            uint32_t idx = 0;
            XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
            XrSwapchainImageWaitInfo wt = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
            XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};
            pfnAcqSc(eyeSc[e], &acq, &idx);
            pfnWaitSc(eyeSc[e], &wt);
            pfnRelSc(eyeSc[e], &rel);
        }

        XrCompositionLayerProjectionView pViews[2] = {};
        for (int e = 0; e < 2; e++) {
            pViews[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            pViews[e].pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
            pViews[e].fov = {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
            pViews[e].subImage = {
                eyeSc[e],
                {{0, 0}, {static_cast<int32_t>(appW), static_cast<int32_t>(appH)}},
                multiview ? static_cast<uint32_t>(e) : 0u
            };
        }
        XrCompositionLayerProjection projLayer = {
            XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, 0, nullptr, 2, pViews
        };
        const XrCompositionLayerBaseHeader* layers[] = {
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projLayer)
        };
        XrFrameEndInfo fei = {XR_TYPE_FRAME_END_INFO, nullptr, static_cast<XrTime>(f + 1) * 8333333LL, 1, 1, layers};

        double t0 = nowMs();
        pfnEndFrame(xrSess, &fei);
        double elapsed = nowMs() - t0;

        if (f >= warmup) {
            SfVrLayerStats st = {};
            getStats(&st, 0);
            stereoEndMs.push_back(elapsed);
            packMs.push_back(st.last_pack_ms);
            cdspMs.push_back(st.last_cdsp_ms);
            unpackMs.push_back(st.last_unpack_ms);
            if (getLastGpuMs) {
                double gms = getLastGpuMs();
                if (gms > 0.0) gpuHwMs.push_back(gms);
            }
        }
    }

    SfVrLayerStats finalStats = {};
    getStats(&finalStats, 0);

    if (dumpRgba && gRt.lastSubmittedSc[0]) {
        auto& msc = gRt.swapchains[reinterpret_cast<uint64_t>(gRt.lastSubmittedSc[0])];
        uint32_t lastCompIdx = (msc.acqIdx + static_cast<uint32_t>(msc.images.size()) - 1) % static_cast<uint32_t>(msc.images.size());
        downloadImageRgba(vkPhys, vkDev, vkQ, 0, msc.images[lastCompIdx], msc.width, msc.height, 0, dumpRgba);
    }
    if (dumpRightRgba && gRt.lastSubmittedSc[1]) {
        auto& msc = gRt.swapchains[reinterpret_cast<uint64_t>(gRt.lastSubmittedSc[1])];
        uint32_t lastCompIdx = (msc.acqIdx + static_cast<uint32_t>(msc.images.size()) - 1) % static_cast<uint32_t>(msc.images.size());
        downloadImageRgba(vkPhys, vkDev, vkQ, 0, msc.images[lastCompIdx], msc.width, msc.height, multiview ? 1u : 0u, dumpRightRgba);
    }

    auto med = [](std::vector<double> v) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    auto p95 = [](std::vector<double> v) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, static_cast<size_t>(v.size() * 0.95))];
    };

    std::printf(
        "{\n"
        "  \"recommended_app_eye\": [%u, %u],\n"
        "  \"submitted_compositor_eye\": [%u, %u],\n"
        "  \"measured_stereo_frames\": %llu,\n"
        "  \"npu_eyes\": %llu,\n"
        "  \"fallback_eyes\": %llu,\n"
        "  \"stereo_gpu_pack_ms_median\": %.3f,\n"
        "  \"stereo_cdsp_ipc_npu_ms_median\": %.3f,\n"
        "  \"stereo_gpu_unpack_ms_median\": %.3f,\n"
        "  \"stereo_gpu_hw_timestamp_ms_median\": %.3f,\n"
        "  \"stereo_endframe_ms_median\": %.3f,\n"
        "  \"stereo_endframe_ms_p95\": %.3f\n"
        "}\n",
        appW, appH,
        gRt.lastSubmittedW[0], gRt.lastSubmittedH[0],
        static_cast<unsigned long long>(finalStats.frames),
        static_cast<unsigned long long>(finalStats.npu_eyes),
        static_cast<unsigned long long>(finalStats.fallback_eyes),
        med(packMs), med(cdspMs), med(unpackMs), med(gpuHwMs), med(stereoEndMs), p95(stereoEndMs)
    );

    if (multiview) {
        pfnDestroySc(eyeSc[0]);
    } else {
        for (int e = 0; e < 2; e++) pfnDestroySc(eyeSc[e]);
    }

    if (runConformance) {
        #define CONF_CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "CONFORMANCE FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } } while (0)
        // A. Verify XR_FB_foveation + XR_META_foveation_eye_tracked were injected in xrCreateApiLayerInstance
        CONF_CHECK(gRt.sawFbFovExt && gRt.sawMetaEyeExt);

        // B. Live INI hot-reload -> mode=sgsr1, hud=1, eyetrack=1 + XrCompositionLayerQuad UI overlay
        const char* lf = getenv("SF_VR_LIVE_FILE");
        if (lf && lf[0]) {
            FILE* f = std::fopen(lf, "wb");
            CONF_CHECK(f != nullptr);
            std::fprintf(f, "mode=sgsr1\ncompare=fgpu\nroi=616\nhud=1\nfxaa=1\neyetrack=1\nsharpness=0.45\n");
            std::fclose(f);
            timespec ts = {0, 270000000L};
            nanosleep(&ts, nullptr);

            XrSwapchain projSc = nullptr, quadSc = nullptr;
            XrSwapchainCreateInfo projCi = {
                XR_TYPE_SWAPCHAIN_CREATE_INFO, nullptr, 0,
                XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT,
                VK_FORMAT_R8G8B8A8_SRGB, 1, appW, appH, 1, 2, 1
            };
            XrSwapchainCreateInfo quadCi = {
                XR_TYPE_SWAPCHAIN_CREATE_INFO, nullptr, 0,
                XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT,
                VK_FORMAT_R8G8B8A8_SRGB, 1, 512, 512, 1, 1, 1
            };
            CONF_CHECK(pfnCreateSc(xrSess, &projCi, &projSc) == XR_SUCCESS);
            CONF_CHECK(pfnCreateSc(xrSess, &quadCi, &quadSc) == XR_SUCCESS);

            uint32_t ic = 0;
            pfnEnumScImgs(projSc, 0, &ic, nullptr);
            std::vector<XrSwapchainImageVulkanKHR> pImgs(ic, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE});
            pfnEnumScImgs(projSc, ic, &ic, reinterpret_cast<XrSwapchainImageBaseHeader*>(pImgs.data()));

            uint32_t acqIdx = 0;
            XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
            XrSwapchainImageWaitInfo wt = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
            XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};

            // Exercise first-frame no-draw Acquire -> Wait -> Release -> EndFrame before any app GPU upload!
            CONF_CHECK(pfnAcqSc(projSc, &acq, &acqIdx) == XR_SUCCESS);
            CONF_CHECK(pfnWaitSc(projSc, &wt) == XR_SUCCESS);
            CONF_CHECK(pfnRelSc(projSc, &rel) == XR_SUCCESS);

            for (uint32_t k = 0; k < ic; k++) {
                CONF_CHECK(pfnAcqSc(projSc, &acq, &acqIdx) == XR_SUCCESS);
                CONF_CHECK(pfnWaitSc(projSc, &wt) == XR_SUCCESS);
                uploadTestPattern(vkPhys, vkDev, vkQ, 0, pImgs[acqIdx].image, appW, appH, 0, 0);
                uploadTestPattern(vkPhys, vkDev, vkQ, 0, pImgs[acqIdx].image, appW, appH, 1, 1);
                CONF_CHECK(pfnRelSc(projSc, &rel) == XR_SUCCESS);
            }
            CONF_CHECK(pfnAcqSc(quadSc, &acq, &acqIdx) == XR_SUCCESS);
            CONF_CHECK(pfnWaitSc(quadSc, &wt) == XR_SUCCESS);
            CONF_CHECK(pfnRelSc(quadSc, &rel) == XR_SUCCESS);

            XrCompositionLayerProjectionView pv[2] = {};
            for (int e = 0; e < 2; e++) {
                pv[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                pv[e].pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
                pv[e].fov = {-0.785398f, 0.785398f, 0.785398f, -0.785398f};
                pv[e].subImage = {projSc, {{0, 0}, {static_cast<int32_t>(appW), static_cast<int32_t>(appH)}}, static_cast<uint32_t>(e)};
            }
            XrCompositionLayerProjection projL = {XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, 0, nullptr, 2, pv};
            XrCompositionLayerQuad quadL = {
                XR_TYPE_COMPOSITION_LAYER_QUAD, nullptr, 0, nullptr, 0,
                {quadSc, {{0, 0}, {512, 512}}, 0},
                {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.5f}},
                {1.0f, 1.0f}
            };
            const XrCompositionLayerBaseHeader* bothLayers[2] = {
                reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projL),
                reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quadL),
            };
            XrFrameEndInfo fei1 = {XR_TYPE_FRAME_END_INFO, nullptr, 900000000LL, 1, 2, bothLayers};
            gRt.eyeTrackQueries = 0;
            gRt.lastQuadSc = nullptr;
            CONF_CHECK(pfnEndFrame(xrSess, &fei1) == XR_SUCCESS);
            CONF_CHECK(gRt.eyeTrackQueries >= 1u);
            CONF_CHECK(gRt.lastQuadSc == quadSc); // Quad layer received a real runtime swapchain!
            CONF_CHECK(gRt.lastSubmittedW[0] == gRt.recEyeW && gRt.lastSubmittedH[0] == gRt.recEyeH);
            CONF_CHECK(gRt.lastSubmittedSc[0] != projSc);

            // C. mode=passthru -> submits real low-res projSc directly to runtime!
            f = std::fopen(lf, "wb");
            CONF_CHECK(f != nullptr);
            std::fprintf(f, "mode=passthru\ncompare=fgpu\nroi=616\nhud=0\nsharpness=0.45\n");
            std::fclose(f);
            nanosleep(&ts, nullptr);
            CONF_CHECK(pfnAcqSc(projSc, &acq, &acqIdx) == XR_SUCCESS);
            CONF_CHECK(pfnWaitSc(projSc, &wt) == XR_SUCCESS);
            CONF_CHECK(pfnRelSc(projSc, &rel) == XR_SUCCESS);
            XrFrameEndInfo feiPt = {XR_TYPE_FRAME_END_INFO, nullptr, 916666666LL, 1, 1, bothLayers};
            CONF_CHECK(pfnEndFrame(xrSess, &feiPt) == XR_SUCCESS);
            CONF_CHECK(gRt.lastSubmittedSc[0] == projSc);
            CONF_CHECK(gRt.lastSubmittedW[0] == appW && gRt.lastSubmittedH[0] == appH);

            // D. Side-by-side stereo atlas swapchain (2*appW x appH, arraySize=1) -> 2*recEyeW x recEyeH subrects in Crisp mode!
            f = std::fopen(lf, "wb");
            CONF_CHECK(f != nullptr);
            std::fprintf(f, "mode=crisp\ncompare=fgpu\nroi=616\nhud=0\neyetrack=1\nsharpness=0.65\n");
            std::fclose(f);
            nanosleep(&ts, nullptr);

            XrSwapchain atlasSc = nullptr;
            XrSwapchainCreateInfo atlasCi = {
                XR_TYPE_SWAPCHAIN_CREATE_INFO, nullptr, 0,
                XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT,
                VK_FORMAT_R8G8B8A8_UNORM, 1, appW * 2u, appH, 1, 1, 1
            };
            CONF_CHECK(pfnCreateSc(xrSess, &atlasCi, &atlasSc) == XR_SUCCESS);
            uint32_t aic = 0;
            pfnEnumScImgs(atlasSc, 0, &aic, nullptr);
            std::vector<XrSwapchainImageVulkanKHR> aImgs(aic, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE});
            pfnEnumScImgs(atlasSc, aic, &aic, reinterpret_cast<XrSwapchainImageBaseHeader*>(aImgs.data()));
            for (uint32_t k = 0; k < aic; k++) {
                CONF_CHECK(pfnAcqSc(atlasSc, &acq, &acqIdx) == XR_SUCCESS);
                CONF_CHECK(pfnWaitSc(atlasSc, &wt) == XR_SUCCESS);
                uploadTestPattern(vkPhys, vkDev, vkQ, 0, aImgs[acqIdx].image, appW * 2u, appH, 0, 0);
                CONF_CHECK(pfnRelSc(atlasSc, &rel) == XR_SUCCESS);
            }
            CONF_CHECK(pfnAcqSc(atlasSc, &acq, &acqIdx) == XR_SUCCESS);
            CONF_CHECK(pfnWaitSc(atlasSc, &wt) == XR_SUCCESS);
            CONF_CHECK(pfnRelSc(atlasSc, &rel) == XR_SUCCESS);

            pv[0].subImage = {atlasSc, {{0, 0}, {static_cast<int32_t>(appW), static_cast<int32_t>(appH)}}, 0};
            pv[1].subImage = {atlasSc, {{static_cast<int32_t>(appW), 0}, {static_cast<int32_t>(appW), static_cast<int32_t>(appH)}}, 0};
            XrFrameEndInfo feiAtlas = {XR_TYPE_FRAME_END_INFO, nullptr, 933333333LL, 1, 1, bothLayers};
            CONF_CHECK(pfnEndFrame(xrSess, &feiAtlas) == XR_SUCCESS);
            CONF_CHECK(gRt.lastSubmittedX[0] == 0 && gRt.lastSubmittedW[0] == gRt.recEyeW);
            CONF_CHECK(gRt.lastSubmittedX[1] == static_cast<int32_t>(gRt.recEyeW) && gRt.lastSubmittedW[1] == gRt.recEyeW);

            // E. Verify PID-prefixed `SF_VR_GAZE_ADDR`, `submitImg[0..1]` publication, & that mid-session
            //    `xrEnumerateViewConfigurationViews` NEVER clobbers `eyeTrackActive == 1`!
            const SfVrSharedGazeState* oxrSh = sfParseVrSharedGazeEnv(getenv("SF_VR_GAZE_ADDR"), static_cast<int>(getpid()));
            CONF_CHECK(oxrSh != nullptr && oxrSh->eyeTrackActive == 1u);
            CONF_CHECK(oxrSh->submitImg[0] != 0ULL && oxrSh->submitImg[1] != 0ULL);
            CONF_CHECK((oxrSh->flags & SF_VR_SHARED_GAZE_FLAG_SBS_ATLAS) != 0u);
            pfnEnumViews(xrInst, 1, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &vCount, views);
            CONF_CHECK(oxrSh->eyeTrackActive == 1u);

            // F. Verify non-multiple-of-4 swapchain dimensions (e.g. Beat Saber 1.2x menu `2074x2074`, `% 4 == 2`)
            //    virtualize and upscale cleanly via Vulkan graphics render pass!
            XrSwapchain oddSc = nullptr;
            XrSwapchainCreateInfo oddSci = {
                XR_TYPE_SWAPCHAIN_CREATE_INFO, nullptr, 0,
                XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT,
                VK_FORMAT_R8G8B8A8_SRGB, 1, 2074u, 2074u, 1, 2, 1
            };
            CONF_CHECK(pfnCreateSc(xrSess, &oddSci, &oddSc) == XR_SUCCESS && oddSc != nullptr);
            uint32_t oddCnt = 0;
            CONF_CHECK(pfnEnumScImgs(oddSc, 0, &oddCnt, nullptr) == XR_SUCCESS && oddCnt > 0);
            XrSwapchainImageVulkanKHR oddImgs[8] = {};
            for (uint32_t i = 0; i < oddCnt; ++i) oddImgs[i] = {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE};
            CONF_CHECK(pfnEnumScImgs(oddSc, oddCnt, &oddCnt, reinterpret_cast<XrSwapchainImageBaseHeader*>(oddImgs)) == XR_SUCCESS);
            uint32_t oddIdx = 0;
            CONF_CHECK(pfnAcqSc(oddSc, &acq, &oddIdx) == XR_SUCCESS);
            CONF_CHECK(pfnWaitSc(oddSc, &wt) == XR_SUCCESS);
            uploadTestPattern(vkPhys, vkDev, vkQ, 0, oddImgs[oddIdx].image, 2074u, 2074u, 0, 2);
            CONF_CHECK(pfnRelSc(oddSc, &rel) == XR_SUCCESS);
            pv[0].subImage = {oddSc, {{0, 0}, {2074, 2074}}, 0};
            pv[1].subImage = {oddSc, {{0, 0}, {2074, 2074}}, 1};
            XrFrameEndInfo feiOdd = {XR_TYPE_FRAME_END_INFO, nullptr, 950000000LL, 1, 1, bothLayers};
            CONF_CHECK(pfnEndFrame(xrSess, &feiOdd) == XR_SUCCESS);
            CONF_CHECK(oxrSh->eyeRenderW == 2074u && oxrSh->eyeRenderH == 2074u);
            CONF_CHECK(oxrSh->submitImg[0] == reinterpret_cast<uint64_t>(oddImgs[oddIdx].image));
            pfnDestroySc(oddSc);

            pfnDestroySc(atlasSc);
            pfnDestroySc(quadSc);
            pfnDestroySc(projSc);
            std::fprintf(stderr, "PASS: OpenXR Step 2 conformance (XR_META_foveation_eye_tracked + Quad layer + passthru + side-by-side subrects)!\n");
        }
        #undef CONF_CHECK
    }

    const SfVrSharedGazeState* oxrAfter = runConformance
        ? sfParseVrSharedGazeEnv(getenv("SF_VR_GAZE_ADDR"), static_cast<int>(getpid()))
        : nullptr;

    pfnDestroySession(xrSess);
    pfnDestroyInst(xrInst);
    vkDestroyDevice(vkDev, nullptr);
    vkDestroyInstance(vkInst, nullptr);
    dlclose(dl);

    if (runConformance) {
        // Verify `-Wl,-z,nodelete` kept `gOxrSharedGaze` mapped across `dlclose` and `xrDestroyInstance`
        // published `eyeTrackActive = 0` + `SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL`!
        if (!oxrAfter || oxrAfter->magic != kSfVrSharedGazeMagic ||
            oxrAfter->eyeTrackActive != 0u ||
            (oxrAfter->flags & SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL) == 0u) {
            std::fprintf(stderr, "CONFORMANCE FAIL: gOxrSharedGaze invalid or unneutralized after xrDestroyInstance + dlclose!\n");
            return 1;
        }
    }
    return 0;
}
