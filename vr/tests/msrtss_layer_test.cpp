// Unit & ABI conformance test for VK_LAYER_SF_vr_msrtss (libVkLayer_SF_vr_msrtss.so).
// Verifies:
//   1. 1024x1024 _rt_WaterRefraction and 2592x2592 _rt_VRSharedSky color images are NOT tagged
//      with VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT, while VR eye color
//      images (1728x1728) and oversized shared depth-stencil images (2592x2592) ARE tagged.
//   2. VK_IMAGE_VIEW_TYPE_2D_ARRAY render-target views (used by DXVK 2.x) preserve image sample
//      capability masks so msrtss=2 upgrades 1728x1728 VR eye passes backed by 2592x2592 depth,
//      while leaving 1024x1024 water and 2592x2592 SharedSky passes un-upgraded.
//   3. 2592x2592 _rt_VRSharedSky is excluded from VR eye pass eye-toggle tracking so gaze push
//      constants stay locked to Eye 0 / Eye 1 instead of inverting every frame.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <time.h>
#include <unistd.h>
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include "../core/config_schema.h"
#include "sf_vr_shared_gaze.h"

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

namespace {

struct MockDispatchObj {
    void* dispatchTable;
};

static int gInstKeyTag = 0;
static int gDevKeyTag  = 0;

static MockDispatchObj gMockInstance = {&gInstKeyTag};
static MockDispatchObj gMockPhysDev  = {&gInstKeyTag};
static MockDispatchObj gMockDevice   = {&gDevKeyTag};
static MockDispatchObj gMockCmdBuf   = {&gDevKeyTag};

static uint64_t gNextHandle = 0x1000u;
static VkImageCreateFlags gLastImageFlags = 0;
static VkResolveModeFlagBits gLastColResolve = VK_RESOLVE_MODE_NONE;
static VkSampleCountFlagBits gLastMsrtssSamples = VK_SAMPLE_COUNT_1_BIT;
static float gLastPushedGazeX = -999.0f;
static float gLastPushedGazeR2 = -1.0f;
static float gLastPushedGazeActive = -1.0f;
static VkExtent2D gCurFragRate = {1u, 1u};
static VkExtent2D gFragRateDuringPass = {1u, 1u};

static VKAPI_ATTR VkResult VKAPI_CALL mock_CreateInstance(
    const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance* pInstance) {
    *pInstance = reinterpret_cast<VkInstance>(&gMockInstance);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mock_DestroyInstance(VkInstance, const VkAllocationCallbacks*) {}

static VKAPI_ATTR VkResult VKAPI_CALL mock_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice, const char*, uint32_t* pCount, VkExtensionProperties* pProps) {
    static const char* kExts[] = {
        "VK_KHR_create_renderpass2",
        "VK_KHR_depth_stencil_resolve",
        "VK_EXT_multisampled_render_to_single_sampled",
    };
    if (!pProps) {
        *pCount = 3;
        return VK_SUCCESS;
    }
    uint32_t n = (*pCount < 3u) ? *pCount : 3u;
    for (uint32_t i = 0; i < n; ++i) {
        std::memset(&pProps[i], 0, sizeof(pProps[i]));
        std::strncpy(pProps[i].extensionName, kExts[i], sizeof(pProps[i].extensionName) - 1);
        pProps[i].specVersion = 1;
    }
    *pCount = n;
    return (n < 3u) ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_GetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2*, VkImageFormatProperties2* pOut) {
    pOut->imageFormatProperties.maxExtent = {8192, 8192, 1};
    pOut->imageFormatProperties.maxMipLevels = 1;
    pOut->imageFormatProperties.maxArrayLayers = 1;
    pOut->imageFormatProperties.sampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT;
    pOut->imageFormatProperties.maxResourceSize = 1ull << 30;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_CreateDevice(
    VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice* pDevice) {
    *pDevice = reinterpret_cast<VkDevice>(&gMockDevice);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mock_DestroyDevice(VkDevice, const VkAllocationCallbacks*) {}

static VKAPI_ATTR VkResult VKAPI_CALL mock_CreateImage(
    VkDevice, const VkImageCreateInfo* pCi, const VkAllocationCallbacks*, VkImage* pImage) {
    gLastImageFlags = pCi->flags;
    *pImage = reinterpret_cast<VkImage>(++gNextHandle);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mock_DestroyImage(VkDevice, VkImage, const VkAllocationCallbacks*) {}

static VKAPI_ATTR VkResult VKAPI_CALL mock_CreateImageView(
    VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView* pView) {
    *pView = reinterpret_cast<VkImageView>(++gNextHandle);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mock_DestroyImageView(VkDevice, VkImageView, const VkAllocationCallbacks*) {}

static VKAPI_ATTR VkResult VKAPI_CALL mock_CreatePipelineLayout(
    VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout* pLayout) {
    *pLayout = reinterpret_cast<VkPipelineLayout>(++gNextHandle);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL mock_DestroyPipelineLayout(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) {}

static VKAPI_ATTR VkResult VKAPI_CALL mock_BeginCommandBuffer(VkCommandBuffer, const VkCommandBufferBeginInfo*) {
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL mock_ResetCommandBuffer(VkCommandBuffer, VkCommandBufferResetFlags) {
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_CmdBeginRendering(VkCommandBuffer, const VkRenderingInfo* pRi) {
    gLastColResolve = (pRi && pRi->colorAttachmentCount > 0 && pRi->pColorAttachments)
                          ? pRi->pColorAttachments[0].resolveMode
                          : VK_RESOLVE_MODE_NONE;
    gLastMsrtssSamples = VK_SAMPLE_COUNT_1_BIT;
    const auto* cur = pRi ? reinterpret_cast<const VkBaseInStructure*>(pRi->pNext) : nullptr;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT) {
            const auto* ms = reinterpret_cast<const VkMultisampledRenderToSingleSampledInfoEXT*>(cur);
            if (ms->multisampledRenderToSingleSampledEnable) {
                gLastMsrtssSamples = ms->rasterizationSamples;
            }
        }
        cur = cur->pNext;
    }
}
static VKAPI_ATTR void VKAPI_CALL mock_CmdEndRendering(VkCommandBuffer) {}
static VKAPI_ATTR void VKAPI_CALL mock_CmdSetRasterizationSamplesEXT(VkCommandBuffer, VkSampleCountFlagBits) {}
static VKAPI_ATTR void VKAPI_CALL mock_CmdSetSampleMaskEXT(VkCommandBuffer, VkSampleCountFlagBits, const VkSampleMask*) {}
static VKAPI_ATTR void VKAPI_CALL mock_CmdSetViewport(VkCommandBuffer, uint32_t, uint32_t, const VkViewport*) {}
static VKAPI_ATTR void VKAPI_CALL mock_CmdBindDescriptorSets(
    VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t,
    const VkDescriptorSet*, uint32_t, const uint32_t*) {}
static VKAPI_ATTR void VKAPI_CALL mock_CmdPushConstants(
    VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t offset, uint32_t size, const void* pValues) {
    if (offset == 192u && size == 16u && pValues) {
        float xy[4] = {};
        std::memcpy(xy, pValues, 16u);
        gLastPushedGazeX = xy[0];
        gLastPushedGazeR2 = xy[2];
        gLastPushedGazeActive = xy[3];
    }
}
static VKAPI_ATTR void VKAPI_CALL mock_CmdSetFragmentShadingRateKHR(
    VkCommandBuffer, const VkExtent2D* pFragmentSize, const VkFragmentShadingRateCombinerOpKHR[2]) {
    if (pFragmentSize) gCurFragRate = *pFragmentSize;
}
static VKAPI_ATTR void VKAPI_CALL mock_CmdDraw(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) {}
static VKAPI_ATTR void VKAPI_CALL mock_CmdDrawIndexed(VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) {
    gFragRateDuringPass = gCurFragRate;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_GetDeviceProcAddr(VkDevice, const char* name) {
    if (!name) return nullptr;
    if (std::strcmp(name, "vkDestroyDevice") == 0)              return reinterpret_cast<PFN_vkVoidFunction>(&mock_DestroyDevice);
    if (std::strcmp(name, "vkCreateImage") == 0)                return reinterpret_cast<PFN_vkVoidFunction>(&mock_CreateImage);
    if (std::strcmp(name, "vkDestroyImage") == 0)               return reinterpret_cast<PFN_vkVoidFunction>(&mock_DestroyImage);
    if (std::strcmp(name, "vkCreateImageView") == 0)            return reinterpret_cast<PFN_vkVoidFunction>(&mock_CreateImageView);
    if (std::strcmp(name, "vkDestroyImageView") == 0)           return reinterpret_cast<PFN_vkVoidFunction>(&mock_DestroyImageView);
    if (std::strcmp(name, "vkCreatePipelineLayout") == 0)       return reinterpret_cast<PFN_vkVoidFunction>(&mock_CreatePipelineLayout);
    if (std::strcmp(name, "vkDestroyPipelineLayout") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&mock_DestroyPipelineLayout);
    if (std::strcmp(name, "vkBeginCommandBuffer") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&mock_BeginCommandBuffer);
    if (std::strcmp(name, "vkResetCommandBuffer") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&mock_ResetCommandBuffer);
    if (std::strcmp(name, "vkCmdBeginRendering") == 0)          return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdBeginRendering);
    if (std::strcmp(name, "vkCmdEndRendering") == 0)            return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdEndRendering);
    if (std::strcmp(name, "vkCmdSetRasterizationSamplesEXT") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdSetRasterizationSamplesEXT);
    if (std::strcmp(name, "vkCmdSetSampleMaskEXT") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdSetSampleMaskEXT);
    if (std::strcmp(name, "vkCmdSetViewport") == 0)             return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdSetViewport);
    if (std::strcmp(name, "vkCmdBindDescriptorSets") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdBindDescriptorSets);
    if (std::strcmp(name, "vkCmdPushConstants") == 0)           return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdPushConstants);
    if (std::strcmp(name, "vkCmdSetFragmentShadingRateKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdSetFragmentShadingRateKHR);
    if (std::strcmp(name, "vkCmdDraw") == 0)                    return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdDraw);
    if (std::strcmp(name, "vkCmdDrawIndexed") == 0)             return reinterpret_cast<PFN_vkVoidFunction>(&mock_CmdDrawIndexed);
    return nullptr;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_GetInstanceProcAddr(VkInstance, const char* name) {
    if (!name) return nullptr;
    if (std::strcmp(name, "vkCreateInstance") == 0)                        return reinterpret_cast<PFN_vkVoidFunction>(&mock_CreateInstance);
    if (std::strcmp(name, "vkDestroyInstance") == 0)                       return reinterpret_cast<PFN_vkVoidFunction>(&mock_DestroyInstance);
    if (std::strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0)    return reinterpret_cast<PFN_vkVoidFunction>(&mock_EnumerateDeviceExtensionProperties);
    if (std::strcmp(name, "vkGetPhysicalDeviceImageFormatProperties2") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&mock_GetPhysicalDeviceImageFormatProperties2);
    if (std::strcmp(name, "vkCreateDevice") == 0)                          return reinterpret_cast<PFN_vkVoidFunction>(&mock_CreateDevice);
    if (std::strcmp(name, "vkGetDeviceProcAddr") == 0)                     return reinterpret_cast<PFN_vkVoidFunction>(&mock_GetDeviceProcAddr);
    return nullptr;
}

static std::string slurp(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) return {};
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(f); return {}; }
    std::string out(static_cast<size_t>(sz), '\0');
    (void)std::fread(&out[0], 1, out.size(), f);
    std::fclose(f);
    return out;
}

static void writeText(const char* path, const char* body) {
    FILE* f = std::fopen(path, "wb");
    if (f) {
        std::fwrite(body, 1, std::strlen(body), f);
        std::fclose(f);
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <libVkLayer_SF_vr_msrtss.so>\n", argv[0]);
        return 2;
    }

    const char* livePath = "/tmp/sf_msrtss_test_live.ini";
    unlink(livePath);
    writeText(livePath, "engine=source_dxvk9\nalphagaze=1\nmsrtss=2\n");

    auto monoNowNs = []() -> uint64_t {
        timespec ts = {0, 0};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
    };

    SfVrSharedGazeState gaze = {};
    gaze.magic          = kSfVrSharedGazeMagic;
    gaze.seq            = 2u; // even -> consistent
    gaze.srcUvX[0]      = 0.25f; gaze.srcUvY[0] = 0.50f;
    gaze.srcUvX[1]      = 0.75f; gaze.srcUvY[1] = 0.50f;
    gaze.roiRadiusFrac  = 0.30f;
    gaze.eyeTrackActive = 1u;
    gaze.version        = kSfVrSharedGazeVersion;
    gaze.sampleMonoNs   = monoNowNs();

    char gazeAddrAddr[64] = {};
    std::snprintf(gazeAddrAddr, sizeof(gazeAddrAddr), "0x%llx",
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&gaze)));

    setenv(kSfEnvEngineProfile, "source_dxvk9", 1);
    setenv("SF_VR_LIVE_FILE", livePath, 1);
    setenv("SF_VR_GAZE_ADDR", gazeAddrAddr, 1);
    setenv("SF_VR_ALPHAGAZE", "1", 1);
    setenv("SF_VR_MSRTSS", "2", 1);

    void* so = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!so) {
        std::fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }

    auto negotiate = reinterpret_cast<PFN_vkNegotiateLoaderLayerInterfaceVersion>(
        dlsym(so, "vkNegotiateLoaderLayerInterfaceVersion"));
    CHECK(negotiate != nullptr);

    VkNegotiateLayerInterface nli = {};
    nli.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT;
    nli.loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
    CHECK(negotiate(&nli) == VK_SUCCESS);
    CHECK(nli.pfnGetInstanceProcAddr != nullptr);
    CHECK(nli.pfnGetDeviceProcAddr != nullptr);

    VkLayerInstanceLink instLink = {nullptr, &mock_GetInstanceProcAddr, nullptr};
    VkLayerInstanceCreateInfo lici = {};
    lici.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO;
    lici.function = VK_LAYER_LINK_INFO;
    lici.u.pLayerInfo = &instLink;

    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &lici, 0, nullptr, 0, nullptr, 0, nullptr};
    auto pfnCreateInst = reinterpret_cast<PFN_vkCreateInstance>(nli.pfnGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
    CHECK(pfnCreateInst != nullptr);
    VkInstance inst = VK_NULL_HANDLE;
    CHECK(pfnCreateInst(&ici, nullptr, &inst) == VK_SUCCESS);

    VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsrFeat = {};
    fsrFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR;
    fsrFeat.pipelineFragmentShadingRate = VK_TRUE;

    VkLayerDeviceLink devLink = {nullptr, &mock_GetInstanceProcAddr, &mock_GetDeviceProcAddr};
    VkLayerDeviceCreateInfo ldci = {};
    ldci.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO;
    ldci.pNext = &fsrFeat;
    ldci.function = VK_LAYER_LINK_INFO;
    ldci.u.pLayerInfo = &devLink;

    const char* devExts[] = {"VK_EXT_extended_dynamic_state3", "VK_KHR_fragment_shading_rate"};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &ldci, 0, 0, nullptr, 0, nullptr, 2, devExts, nullptr};
    auto pfnCreateDev = reinterpret_cast<PFN_vkCreateDevice>(nli.pfnGetInstanceProcAddr(inst, "vkCreateDevice"));
    CHECK(pfnCreateDev != nullptr);
    VkDevice dev = VK_NULL_HANDLE;
    CHECK(pfnCreateDev(reinterpret_cast<VkPhysicalDevice>(&gMockPhysDev), &dci, nullptr, &dev) == VK_SUCCESS);

    auto pfnCreateImg  = reinterpret_cast<PFN_vkCreateImage>(nli.pfnGetDeviceProcAddr(dev, "vkCreateImage"));
    auto pfnCreateView = reinterpret_cast<PFN_vkCreateImageView>(nli.pfnGetDeviceProcAddr(dev, "vkCreateImageView"));
    auto pfnCreatePipeLayout = reinterpret_cast<PFN_vkCreatePipelineLayout>(nli.pfnGetDeviceProcAddr(dev, "vkCreatePipelineLayout"));
    auto pfnBeginCb    = reinterpret_cast<PFN_vkBeginCommandBuffer>(nli.pfnGetDeviceProcAddr(dev, "vkBeginCommandBuffer"));
    auto pfnBeginRend  = reinterpret_cast<PFN_vkCmdBeginRendering>(nli.pfnGetDeviceProcAddr(dev, "vkCmdBeginRendering"));
    auto pfnEndRend    = reinterpret_cast<PFN_vkCmdEndRendering>(nli.pfnGetDeviceProcAddr(dev, "vkCmdEndRendering"));
    auto pfnBindDs     = reinterpret_cast<PFN_vkCmdBindDescriptorSets>(nli.pfnGetDeviceProcAddr(dev, "vkCmdBindDescriptorSets"));
    auto pfnSetVp      = reinterpret_cast<PFN_vkCmdSetViewport>(nli.pfnGetDeviceProcAddr(dev, "vkCmdSetViewport"));
    auto pfnDrawIdx    = reinterpret_cast<PFN_vkCmdDrawIndexed>(nli.pfnGetDeviceProcAddr(dev, "vkCmdDrawIndexed"));
    auto pfnDestroyDev = reinterpret_cast<PFN_vkDestroyDevice>(nli.pfnGetDeviceProcAddr(dev, "vkDestroyDevice"));
    auto pfnDestroyInst= reinterpret_cast<PFN_vkDestroyInstance>(nli.pfnGetInstanceProcAddr(inst, "vkDestroyInstance"));
    CHECK(pfnCreateImg && pfnCreateView && pfnCreatePipeLayout && pfnBeginCb && pfnBeginRend && pfnEndRend && pfnDrawIdx);

    auto makeImgAndView = [&](uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                              VkImage* outImg, VkImageView* outView) -> int {
        VkImageCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {w, h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        CHECK(pfnCreateImg(dev, &ci, nullptr, outImg) == VK_SUCCESS);

        VkImageViewCreateInfo vci = {};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = *outImg;
        // DXVK 2.x creates render-target attachment views as VK_IMAGE_VIEW_TYPE_2D_ARRAY (layerCount=1)
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        vci.format = fmt;
        vci.subresourceRange = {
            (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
                ? static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_DEPTH_BIT)
                : static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_COLOR_BIT),
            0, 1, 0, 1
        };
        CHECK(pfnCreateView(dev, &vci, nullptr, outView) == VK_SUCCESS);
        return 0;
    };

    // 1. Check MSRTSS image tagging: 1024^2 water & 2592^2 SharedSky untagged; 1728^2 eye & 2592^2 depth tagged
    VkImage waterImg = VK_NULL_HANDLE, skyImg = VK_NULL_HANDLE, eyeImg = VK_NULL_HANDLE, depImg = VK_NULL_HANDLE;
    VkImageView waterView = VK_NULL_HANDLE, skyView = VK_NULL_HANDLE, eyeView = VK_NULL_HANDLE, depView = VK_NULL_HANDLE;

    CHECK(makeImgAndView(1024, 1024, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &waterImg, &waterView) == 0);
    CHECK((gLastImageFlags & VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT) == 0);

    CHECK(makeImgAndView(2592, 2592, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &skyImg, &skyView) == 0);
    CHECK((gLastImageFlags & VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT) == 0);

    CHECK(makeImgAndView(1728, 1728, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &eyeImg, &eyeView) == 0);
    CHECK((gLastImageFlags & VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT) != 0);

    CHECK(makeImgAndView(2592, 2592, VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, &depImg, &depView) == 0);
    CHECK((gLastImageFlags & VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT) != 0);

    // Create a gaze-capable pipeline layout (push constant range <= 192 bytes on FRAGMENT)
    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &pcr};
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    CHECK(pfnCreatePipeLayout(dev, &plci, nullptr, &pipeLayout) == VK_SUCCESS);

    VkCommandBuffer cb = reinterpret_cast<VkCommandBuffer>(&gMockCmdBuf);
    VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
    CHECK(pfnBeginCb(cb, &cbbi) == VK_SUCCESS);

    auto runPass = [&](VkImageView colV, uint32_t w, uint32_t h,
                       VkAttachmentLoadOp colLoad, VkAttachmentLoadOp depLoad, uint32_t nDraws) {
        VkRenderingAttachmentInfo colAtt = {};
        colAtt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colAtt.imageView = colV;
        colAtt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colAtt.loadOp = colLoad;
        colAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingAttachmentInfo depAtt = {};
        depAtt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depAtt.imageView = depView;
        depAtt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depAtt.loadOp = depLoad;
        depAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depAtt.clearValue.depthStencil = {0.25f, 0u};

        VkRenderingInfo ri = {};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = {{0, 0}, {w, h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &colAtt;
        ri.pDepthAttachment = &depAtt;

        pfnBeginRend(cb, &ri);
        VkViewport vp = {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
        pfnSetVp(cb, 0, 1, &vp);
        pfnBindDs(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 0, 0, nullptr, 0, nullptr);
        for (uint32_t i = 0; i < nDraws; ++i) {
            pfnDrawIdx(cb, 36, 1, 0, 0, 0);
        }
        pfnEndRend(cb);
    };

    // 2. Simulate HL2VR Frame 0: Right Eye SharedSky (2592^2) -> Right Eye WaterRefraction (1024^2)
    //    -> Right Eye MainView (1728^2) -> Left Eye WaterRefraction (1024^2) -> Left Eye MainView (1728^2)
    gLastPushedGazeX = -999.0f;
    runPass(skyView, 2592, 2592, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_CLEAR, 4);
    // SharedSky (2592 > 2200) must NOT trigger VR eye gaze push, MSRTSS upgrade, or nextEyeToggle flip!
    CHECK(gLastPushedGazeX < -100.0f);
    CHECK(gLastMsrtssSamples == VK_SAMPLE_COUNT_1_BIT);

    // Right Eye _rt_WaterRefraction (1024^2) must NOT be upgraded to MSRTSS or flip nextEyeToggle,
    // MUST shade at 2x2 VRS during draws, and MUST restore 1x1 on EndRendering!
    runPass(waterView, 1024, 1024, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_LOAD, 14);
    CHECK(gLastMsrtssSamples == VK_SAMPLE_COUNT_1_BIT);
    CHECK(gFragRateDuringPass.width == 2u && gFragRateDuringPass.height == 2u);
    CHECK(gCurFragRate.width == 1u && gCurFragRate.height == 1u);
    CHECK(gLastPushedGazeX < -1.0e5f && gLastPushedGazeR2 == 0.0f && gLastPushedGazeActive > 0.5f);

    // Right Eye MainView (first real eye pass -> eye 0: gazeX = 0.25 * 1728 = 432, upgraded to 2x MSRTSS via 2D_ARRAY views!)
    runPass(eyeView, 1728, 1728, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_LOAD, 50);
    CHECK(std::fabs(gLastPushedGazeX - (0.25f * 1728.0f)) < 0.5f);
    CHECK(gLastMsrtssSamples == VK_SAMPLE_COUNT_2_BIT);
    CHECK(gLastColResolve == VK_RESOLVE_MODE_AVERAGE_BIT);
    CHECK(gFragRateDuringPass.width == 1u && gFragRateDuringPass.height == 1u);

    // Left Eye _rt_WaterRefraction (1024^2) -> stays 1x MSRTSS, applies 2x2 VRS, AND overwrites Right Eye's
    // 432.0f gaze push with the auxiliary 1-tap fast-path push (-1e6, -1e6, 0.0, 1.0)!
    runPass(waterView, 1024, 1024, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_LOAD, 16);
    CHECK(gLastMsrtssSamples == VK_SAMPLE_COUNT_1_BIT);
    CHECK(gFragRateDuringPass.width == 2u && gFragRateDuringPass.height == 2u);
    CHECK(gCurFragRate.width == 1u && gCurFragRate.height == 1u);
    CHECK(gLastPushedGazeX < -1.0e5f && gLastPushedGazeR2 == 0.0f && gLastPushedGazeActive > 0.5f);

    // Left Eye MainView (second real eye pass -> eye 1: gazeX = 0.75 * 1728 = 1296, upgraded to 2x MSRTSS)
    runPass(eyeView, 1728, 1728, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_LOAD, 50);
    CHECK(std::fabs(gLastPushedGazeX - (0.75f * 1728.0f)) < 0.5f);
    CHECK(gLastMsrtssSamples == VK_SAMPLE_COUNT_2_BIT);

    // Frame 1 Right Eye after SharedSky must STILL be eye 0 (432), proving SharedSky didn't invert eye parity!
    gaze.sampleMonoNs = monoNowNs();
    runPass(skyView, 2592, 2592, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_CLEAR, 4);
    runPass(eyeView, 1728, 1728, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_LOAD, 50);
    CHECK(std::fabs(gLastPushedGazeX - (0.25f * 1728.0f)) < 0.5f);

    // 3. Stale gaze timestamp (>250 ms old) MUST fall back to centered (0.5 * 1728 = 864)!
    gaze.sampleMonoNs = monoNowNs() - 600000000ULL; // 600 ms stale
    runPass(eyeView, 1728, 1728, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_LOAD, 50);
    CHECK(std::fabs(gLastPushedGazeX - (0.50f * 1728.0f)) < 0.5f);

    // 4. Verify command-buffer reuse resets stale non-default app VRS state AND suppresses gaze push outside rendering!
    auto pfnSetFsr  = reinterpret_cast<PFN_vkCmdSetFragmentShadingRateKHR>(nli.pfnGetDeviceProcAddr(dev, "vkCmdSetFragmentShadingRateKHR"));
    auto pfnResetCb = reinterpret_cast<PFN_vkResetCommandBuffer>(nli.pfnGetDeviceProcAddr(dev, "vkResetCommandBuffer"));
    CHECK(pfnSetFsr && pfnResetCb);
    {
        VkExtent2D stale4x4 = {4u, 4u};
        VkFragmentShadingRateCombinerOpKHR repOps[2] = {
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR,
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR
        };
        pfnSetFsr(cb, &stale4x4, repOps);
        CHECK(gCurFragRate.width == 4u && gCurFragRate.height == 4u);

        // Reset + BeginCommandBuffer MUST initialize shading rate back to 1x1 and clear stale 4x4 appFragSize!
        CHECK(pfnResetCb(cb, 0) == VK_SUCCESS);
        CHECK(pfnBeginCb(cb, &cbbi) == VK_SUCCESS);
        CHECK(gCurFragRate.width == 1u && gCurFragRate.height == 1u);

        // Binding descriptors OUTSIDE BeginRendering..EndRendering must NOT push auxiliary gaze constants!
        gLastPushedGazeX = -999.0f;
        pfnBindDs(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 0, 0, nullptr, 0, nullptr);
        CHECK(std::fabs(gLastPushedGazeX - (-999.0f)) < 0.01f);

        // Water pass after reset must shade at 2x2 and restore 1x1 (NOT stale 4x4!) on EndRendering!
        runPass(waterView, 1024, 1024, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_LOAD, 8);
        CHECK(gFragRateDuringPass.width == 2u && gFragRateDuringPass.height == 2u);
        CHECK(gCurFragRate.width == 1u && gCurFragRate.height == 1u);
    }

    // 5. msrtss=0 MUST NOT tag VkImages with MSRTSS bit (preserves Adreno UBWC), and watervrs=0 disables 2x2 water VRS!
    writeText(livePath, "engine=source_dxvk9\nalphagaze=1\nmsrtss=0\nwatervrs=0\n");
    timespec waitPoll = {0, 270000000L};
    nanosleep(&waitPoll, nullptr);
    VkImage ubwcEyeImg = VK_NULL_HANDLE;
    VkImageView ubwcEyeView = VK_NULL_HANDLE;
    CHECK(makeImgAndView(1728, 1728, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &ubwcEyeImg, &ubwcEyeView) == 0);
    CHECK((gLastImageFlags & VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT) == 0);
    runPass(waterView, 1024, 1024, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_LOAD, 4);
    CHECK(gFragRateDuringPass.width == 1u && gFragRateDuringPass.height == 1u);

    pfnDestroyDev(dev, nullptr);
    pfnDestroyInst(inst, nullptr);
    dlclose(so);
    unlink(livePath);
    std::printf("PASS msrtss_layer_test\n");
    return 0;
}
