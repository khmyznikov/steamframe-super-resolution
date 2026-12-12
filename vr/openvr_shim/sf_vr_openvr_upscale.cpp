/* Steam Frame Zero-Copy Native OpenVR Upscaling Shim (libsf_vr_openvr_upscale.so)
 *
 * Brings legacy OpenVR / Proton (32-bit i386 & 64-bit x86_64 DXVK D3D9/D3D11 + native Linux)
 * VR titles (such as Half-Life 2: VR Mod, AppID 658920) onto the same zero-copy Adreno 750
 * GMEM/UBWC 1-pass circular foveated SGSR v1 / Catmull+RCAS VkRenderPass pipeline and
 * live_<appid>.ini / telemetry_<appid>.json HUD ecosystem as OpenXR titles.
 *
 * Built with zero libstdc++ and zero link-time libvulkan dependency so LD_PRELOAD works
 * cleanly across both host SteamOS (Arch glibc) and SteamLinuxRuntime_4-arm64 (pressure-vessel).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "upscale_foveated_frag_spv.h"
#include "upscale_fullscreen_vert_spv.h"

namespace {

enum DispMode : int32_t {
    DISP_NPU         = 0,
    DISP_SPLIT       = 1,
    DISP_GPU         = 2,
    DISP_NEAREST     = 3,
    DISP_BILINEAR    = 4,
    DISP_FGPU        = 5,
    DISP_FGPU_SPLIT  = 6,
    DISP_SGSR1       = 7,
    DISP_SGSR1_SPLIT = 8,
};

enum CompareMode : int32_t {
    COMPARE_NEAREST  = 0,
    COMPARE_CATMULL  = 1,
    COMPARE_BILINEAR = 2,
    COMPARE_FGPU     = 3,
};

struct SpinGuard {
    static volatile char sFlag;
    SpinGuard() {
        while (__atomic_test_and_set(&sFlag, __ATOMIC_ACQUIRE)) {}
    }
    ~SpinGuard() { __atomic_clear(&sFlag, __ATOMIC_RELEASE); }
};
volatile char SpinGuard::sFlag = 0;

static int32_t minI32(int32_t a, int32_t b) { return a < b ? a : b; }

static double nowMs() {
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) * 1e-6;
}

static void logMsg(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void logMsg(const char* fmt, ...) {
    const char* logPath = getenv("SF_VR_OPENVR_LOG");
    if (!logPath || !logPath[0]) return;
    int fd = open(logPath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    char buf[512] = {};
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n > 0) {
        buf[n++] = '\n';
        (void)write(fd, buf, static_cast<size_t>(n));
    }
    close(fd);
}

// --- Minimal ABI-exact OpenVR structs ---

struct HmdMatrix34_t {
    float m[3][4];
};

struct VRTextureBounds_t {
    float uMin;
    float vMin;
    float uMax;
    float vMax;
};

struct Texture_t {
    void*   handle;
    int32_t eType;       // 2 == TextureType_Vulkan
    int32_t eColorSpace;
};

struct VRVulkanTextureData_t {
    uint64_t         m_nImage;
    VkDevice         m_pDevice;
    VkPhysicalDevice m_pPhysicalDevice;
    VkInstance       m_pInstance;
    VkQueue          m_pQueue;
    uint32_t         m_nQueueFamilyIndex;
    uint32_t         m_nWidth;
    uint32_t         m_nHeight;
    uint32_t         m_nFormat;
    uint32_t         m_nSampleCount;
};

struct VRVulkanTextureArrayData_t : VRVulkanTextureData_t {
    uint32_t m_unArrayIndex;
    uint32_t m_unArraySize;
};

static constexpr int32_t kSubmitLensDistortionAlreadyApplied = 1;
static constexpr int32_t kSubmitTextureWithPose              = 8;
static constexpr int32_t kSubmitTextureWithDepth             = 16;
static constexpr int32_t kSubmitVulkanTextureWithArrayData   = 64;

// Push-constant layout matching upscale_foveated.frag byte-for-byte
struct PushUnpack {
    int32_t inW;
    int32_t inH;
    int32_t outW;
    int32_t outH;
    int32_t roiOutX;
    int32_t roiOutY;
    int32_t roiOutW;
    int32_t roiOutH;
    int32_t bpr;
    int32_t npuActive;
    int32_t featherPx;
    int32_t modeFlags;
    float   tanL;
    float   tanR;
    float   tanY0;
    float   tanY1;
    float   r00, r01, r02;
    float   r10, r11, r12;
    float   r20, r21, r22;
    float   roiHalfTan;
    float   sharpness;
};

// --- Dynamic Vulkan function table ---

struct VkDispatch {
    bool ready = false;
    PFN_vkGetInstanceProcAddr               GetInstanceProcAddr = nullptr;
    PFN_vkGetDeviceProcAddr                 GetDeviceProcAddr = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;

    PFN_vkCreateSampler                     CreateSampler = nullptr;
    PFN_vkDestroySampler                    DestroySampler = nullptr;
    PFN_vkCreateShaderModule                CreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule               DestroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout         CreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout        DestroyDescriptorSetLayout = nullptr;
    PFN_vkCreatePipelineLayout              CreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout             DestroyPipelineLayout = nullptr;
    PFN_vkCreateRenderPass                  CreateRenderPass = nullptr;
    PFN_vkDestroyRenderPass                 DestroyRenderPass = nullptr;
    PFN_vkCreateGraphicsPipelines           CreateGraphicsPipelines = nullptr;
    PFN_vkDestroyPipeline                   DestroyPipeline = nullptr;
    PFN_vkCreateDescriptorPool              CreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool             DestroyDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets            AllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets              UpdateDescriptorSets = nullptr;
    PFN_vkCreateImage                       CreateImage = nullptr;
    PFN_vkDestroyImage                      DestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements        GetImageMemoryRequirements = nullptr;
    PFN_vkAllocateMemory                    AllocateMemory = nullptr;
    PFN_vkFreeMemory                        FreeMemory = nullptr;
    PFN_vkBindImageMemory                   BindImageMemory = nullptr;
    PFN_vkCreateImageView                   CreateImageView = nullptr;
    PFN_vkDestroyImageView                  DestroyImageView = nullptr;
    PFN_vkCreateFramebuffer                 CreateFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer                DestroyFramebuffer = nullptr;
    PFN_vkCreateCommandPool                 CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool                DestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers            AllocateCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer                ResetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer                BeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer                  EndCommandBuffer = nullptr;
    PFN_vkCreateFence                       CreateFence = nullptr;
    PFN_vkDestroyFence                      DestroyFence = nullptr;
    PFN_vkWaitForFences                     WaitForFences = nullptr;
    PFN_vkResetFences                       ResetFences = nullptr;
    PFN_vkCmdPipelineBarrier                CmdPipelineBarrier = nullptr;
    PFN_vkCmdResolveImage                   CmdResolveImage = nullptr;
    PFN_vkCmdBeginRenderPass                CmdBeginRenderPass = nullptr;
    PFN_vkCmdEndRenderPass                  CmdEndRenderPass = nullptr;
    PFN_vkCmdBindPipeline                   CmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets             CmdBindDescriptorSets = nullptr;
    PFN_vkCmdSetViewport                    CmdSetViewport = nullptr;
    PFN_vkCmdSetScissor                     CmdSetScissor = nullptr;
    PFN_vkCmdPushConstants                  CmdPushConstants = nullptr;
    PFN_vkCmdDraw                           CmdDraw = nullptr;
    PFN_vkQueueSubmit                       QueueSubmit = nullptr;
    PFN_vkDeviceWaitIdle                    DeviceWaitIdle = nullptr;
};

static bool loadVulkanDispatch(VkInstance inst, VkDevice dev, VkDispatch& v) {
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return false;

    using PFN_dlsym = void* (*)(void*, const char*);
    static PFN_dlsym sRealDlsym = nullptr;
    if (!sRealDlsym) {
        sRealDlsym = reinterpret_cast<PFN_dlsym>(dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34"));
        if (!sRealDlsym) sRealDlsym = reinterpret_cast<PFN_dlsym>(dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17"));
    }
    if (!sRealDlsym) return false;

    v.GetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(sRealDlsym(lib, "vkGetInstanceProcAddr"));
    if (!v.GetInstanceProcAddr) return false;
    v.GetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(v.GetInstanceProcAddr(inst, "vkGetDeviceProcAddr"));
    if (!v.GetDeviceProcAddr) v.GetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(sRealDlsym(lib, "vkGetDeviceProcAddr"));
    if (!v.GetDeviceProcAddr) return false;

    v.GetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        v.GetInstanceProcAddr(inst, "vkGetPhysicalDeviceMemoryProperties"));

    #define LOAD_DEV_FN(field, name) \
        v.field = reinterpret_cast<decltype(v.field)>(v.GetDeviceProcAddr(dev, name)); \
        if (!v.field) return false;

    LOAD_DEV_FN(CreateSampler,             "vkCreateSampler")
    LOAD_DEV_FN(DestroySampler,            "vkDestroySampler")
    LOAD_DEV_FN(CreateShaderModule,        "vkCreateShaderModule")
    LOAD_DEV_FN(DestroyShaderModule,       "vkDestroyShaderModule")
    LOAD_DEV_FN(CreateDescriptorSetLayout, "vkCreateDescriptorSetLayout")
    LOAD_DEV_FN(DestroyDescriptorSetLayout,"vkDestroyDescriptorSetLayout")
    LOAD_DEV_FN(CreatePipelineLayout,      "vkCreatePipelineLayout")
    LOAD_DEV_FN(DestroyPipelineLayout,     "vkDestroyPipelineLayout")
    LOAD_DEV_FN(CreateRenderPass,          "vkCreateRenderPass")
    LOAD_DEV_FN(DestroyRenderPass,         "vkDestroyRenderPass")
    LOAD_DEV_FN(CreateGraphicsPipelines,   "vkCreateGraphicsPipelines")
    LOAD_DEV_FN(DestroyPipeline,           "vkDestroyPipeline")
    LOAD_DEV_FN(CreateDescriptorPool,      "vkCreateDescriptorPool")
    LOAD_DEV_FN(DestroyDescriptorPool,     "vkDestroyDescriptorPool")
    LOAD_DEV_FN(AllocateDescriptorSets,    "vkAllocateDescriptorSets")
    LOAD_DEV_FN(UpdateDescriptorSets,      "vkUpdateDescriptorSets")
    LOAD_DEV_FN(CreateImage,               "vkCreateImage")
    LOAD_DEV_FN(DestroyImage,              "vkDestroyImage")
    LOAD_DEV_FN(GetImageMemoryRequirements,"vkGetImageMemoryRequirements")
    LOAD_DEV_FN(AllocateMemory,            "vkAllocateMemory")
    LOAD_DEV_FN(FreeMemory,                "vkFreeMemory")
    LOAD_DEV_FN(BindImageMemory,           "vkBindImageMemory")
    LOAD_DEV_FN(CreateImageView,           "vkCreateImageView")
    LOAD_DEV_FN(DestroyImageView,          "vkDestroyImageView")
    LOAD_DEV_FN(CreateFramebuffer,         "vkCreateFramebuffer")
    LOAD_DEV_FN(DestroyFramebuffer,        "vkDestroyFramebuffer")
    LOAD_DEV_FN(CreateCommandPool,         "vkCreateCommandPool")
    LOAD_DEV_FN(DestroyCommandPool,        "vkDestroyCommandPool")
    LOAD_DEV_FN(AllocateCommandBuffers,    "vkAllocateCommandBuffers")
    LOAD_DEV_FN(ResetCommandBuffer,        "vkResetCommandBuffer")
    LOAD_DEV_FN(BeginCommandBuffer,        "vkBeginCommandBuffer")
    LOAD_DEV_FN(EndCommandBuffer,          "vkEndCommandBuffer")
    LOAD_DEV_FN(CreateFence,               "vkCreateFence")
    LOAD_DEV_FN(DestroyFence,              "vkDestroyFence")
    LOAD_DEV_FN(WaitForFences,             "vkWaitForFences")
    LOAD_DEV_FN(ResetFences,               "vkResetFences")
    LOAD_DEV_FN(CmdPipelineBarrier,        "vkCmdPipelineBarrier")
    LOAD_DEV_FN(CmdResolveImage,           "vkCmdResolveImage")
    LOAD_DEV_FN(CmdBeginRenderPass,        "vkCmdBeginRenderPass")
    LOAD_DEV_FN(CmdEndRenderPass,          "vkCmdEndRenderPass")
    LOAD_DEV_FN(CmdBindPipeline,           "vkCmdBindPipeline")
    LOAD_DEV_FN(CmdBindDescriptorSets,     "vkCmdBindDescriptorSets")
    LOAD_DEV_FN(CmdSetViewport,            "vkCmdSetViewport")
    LOAD_DEV_FN(CmdSetScissor,             "vkCmdSetScissor")
    LOAD_DEV_FN(CmdPushConstants,          "vkCmdPushConstants")
    LOAD_DEV_FN(CmdDraw,                   "vkCmdDraw")
    LOAD_DEV_FN(QueueSubmit,               "vkQueueSubmit")
    LOAD_DEV_FN(DeviceWaitIdle,            "vkDeviceWaitIdle")
    #undef LOAD_DEV_FN

    v.ready = v.GetPhysicalDeviceMemoryProperties != nullptr;
    return v.ready;
}

// --- Config parsing & formatting helpers ---

static float parseFloatSimple(const char* s) {
    if (!s) return 0.0f;
    while (*s == ' ' || *s == '\t') s++;
    float intPart = 0.0f;
    bool any = false;
    while (*s >= '0' && *s <= '9') {
        intPart = intPart * 10.0f + static_cast<float>(*s - '0');
        s++;
        any = true;
    }
    float fracPart = 0.0f, div = 1.0f;
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') {
            fracPart = fracPart * 10.0f + static_cast<float>(*s - '0');
            div *= 10.0f;
            s++;
            any = true;
        }
    }
    return any ? (intPart + fracPart / div) : 0.0f;
}

static float normalizeRenderScale(float s) {
    if (s < 0.35f) s = 0.35f;
    if (s > 0.90f) s = 0.90f;
    const float k5over7 = 5.0f / 7.0f;
    float d50 = (s > 0.50f)   ? (s - 0.50f)   : (0.50f - s);
    float d67 = (s > 0.67f)   ? (s - 0.67f)   : (0.67f - s);
    float d71 = (s > k5over7) ? (s - k5over7) : (k5over7 - s);
    float d75 = (s > 0.75f)   ? (s - 0.75f)   : (0.75f - s);
    if (d50 < 0.008f) return 0.50f;
    if (d67 < 0.008f) return 2.0f / 3.0f;
    if (d71 < 0.009f) return k5over7;
    if (d75 < 0.008f) return 0.75f;
    return s;
}

static constexpr uint32_t kRing          = 4u;
static constexpr uint32_t kMaxSrcCache   = 48u;
static constexpr uint32_t kMaxVtblSlots  = 72u;

struct SrcCacheEntry {
    uint64_t        imageHandle = 0;
    uint32_t        arrayLayer = 0;
    uint32_t        w = 0;
    uint32_t        h = 0;
    VkFormat        unormFmt = VK_FORMAT_UNDEFINED;
    VkImageView     view = VK_NULL_HANDLE;
    VkDescriptorSet ds = VK_NULL_HANDLE;
};

struct EyeGeometry {
    bool  valid = false;
    float tanL = -1.0f, tanR = 1.0f, tanU = 1.0f, tanD = -1.0f;
    float R[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
};

struct OpenVrState {
    bool        sceneActive = false;
    bool        targetCached = false;
    float       renderScale = 5.0f / 7.0f;
    uint32_t    renderPx = 0;
    uint32_t    origRecW = 0;
    uint32_t    origRecH = 0;
    uint32_t    scaledRecW = 0;
    uint32_t    scaledRecH = 0;

    int32_t     dispMode = DISP_SGSR1;
    int32_t     compareMode = COMPARE_FGPU;
    bool        hudOn = false;
    int32_t     roiLowPx = 616;
    float       sharpness = 0.45f;
    char        liveFilePath[256] = {};
    char        telemetryFilePath[256] = {};
    double      lastLivePollMs = 0.0;
    double      lastTelemetryMs = 0.0;
    uint64_t    frames = 0;
    uint64_t    lastTelemFrames = 0;
    uint64_t    upscaledEyes = 0;
    double      eyeDrawMsAcc = 0.0;
    double      lastUnpackMs = 0.0;
    double      lastEndframeMs = 0.0;

    void*       coreObj = nullptr;
    void*       origCoreVtbl[kMaxVtblSlots] = {};
    void*       hookCoreVtbl[kMaxVtblSlots] = {};

    void*       sysObj = nullptr;
    void*       origSysVtbl[kMaxVtblSlots] = {};
    void*       hookSysVtbl[kMaxVtblSlots] = {};

    void*       compObj = nullptr;
    int         compSubmitSlot = 6;
    void*       origCompVtbl[kMaxVtblSlots] = {};
    void*       hookCompVtbl[kMaxVtblSlots] = {};

    EyeGeometry eyeGeom[2] = {};

    // Vulkan pipeline & ring-buffered output resources
    VkDispatch            vk = {};
    VkDevice              vkDevice = VK_NULL_HANDLE;
    VkPhysicalDevice      vkPhys = VK_NULL_HANDLE;
    uint32_t              queueFamily = 0;
    VkFormat              outAppFmt = VK_FORMAT_UNDEFINED;
    VkFormat              sampleUnormFmt = VK_FORMAT_UNDEFINED;
    bool                  isSrgb = false;
    uint32_t              inW = 0, inH = 0;
    uint32_t              outW = 0, outH = 0;

    VkSampler             linearSampler = VK_NULL_HANDLE;
    VkShaderModule        modVert = VK_NULL_HANDLE;
    VkShaderModule        modFrag = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslGfx = VK_NULL_HANDLE;
    VkPipelineLayout      plGfx = VK_NULL_HANDLE;
    VkRenderPass          renderPass = VK_NULL_HANDLE;
    VkPipeline            pipeline = VK_NULL_HANDLE;
    VkDescriptorPool      descPool = VK_NULL_HANDLE;
    VkCommandPool         cmdPool = VK_NULL_HANDLE;

    VkImage               outImgs[2][kRing] = {};
    VkDeviceMemory        outMems[2][kRing] = {};
    VkImageView           outViews[2][kRing] = {};
    VkFramebuffer         outFbos[2][kRing] = {};
    VkCommandBuffer       cmdBufs[2][kRing] = {};
    VkFence               fences[2][kRing] = {};
    uint32_t              eyeRingIdx[2] = {};

    // Optional per-eye 1x MSAA resolve target when game submits m_nSampleCount > 1
    VkImage               msaaResImg[2] = {};
    VkDeviceMemory        msaaResMem[2] = {};
    VkImageView           msaaResView[2] = {};
    VkDescriptorSet       msaaResDs[2] = {};
    uint32_t              msaaW[2] = {};
    uint32_t              msaaH[2] = {};

    SrcCacheEntry         srcCache[kMaxSrcCache] = {};
    uint32_t              srcCacheNext = 0;
};

static OpenVrState gSt = {};

static void parseMode(const char* val) {
    if (strncmp(val, "sgsr1_split", 11) == 0) gSt.dispMode = DISP_SGSR1_SPLIT;
    else if (strncmp(val, "sgsr1", 5) == 0)   gSt.dispMode = DISP_SGSR1;
    else if (strncmp(val, "fgpu_split", 10) == 0) gSt.dispMode = DISP_FGPU_SPLIT;
    else if (strncmp(val, "fgpu", 4) == 0)    gSt.dispMode = DISP_FGPU;
    else if (strncmp(val, "bilinear", 8) == 0) gSt.dispMode = DISP_BILINEAR;
    else if (strncmp(val, "nearest", 7) == 0) gSt.dispMode = DISP_NEAREST;
    else if (strncmp(val, "gpu", 3) == 0)     gSt.dispMode = DISP_GPU;
    else if (strncmp(val, "split", 5) == 0)   gSt.dispMode = DISP_SGSR1_SPLIT;
    else if (strncmp(val, "npu", 3) == 0)     gSt.dispMode = DISP_SGSR1;
}

static void parseCompare(const char* val) {
    if (strncmp(val, "fgpu", 4) == 0)         gSt.compareMode = COMPARE_FGPU;
    else if (strncmp(val, "bilinear", 8) == 0) gSt.compareMode = COMPARE_BILINEAR;
    else if (strncmp(val, "catmull", 7) == 0)  gSt.compareMode = COMPARE_CATMULL;
    else                                       gSt.compareMode = COMPARE_NEAREST;
}

static const char* modeLabel() {
    switch (gSt.dispMode) {
        case DISP_SGSR1_SPLIT: return "sgsr1_split";
        case DISP_SGSR1:       return "sgsr1";
        case DISP_FGPU_SPLIT:  return "fgpu_split";
        case DISP_FGPU:        return "fgpu";
        case DISP_BILINEAR:    return "bilinear";
        case DISP_NEAREST:     return "nearest";
        case DISP_GPU:         return "gpu";
        default:               return "sgsr1";
    }
}

static const char* compareLabel() {
    switch (gSt.compareMode) {
        case COMPARE_FGPU:     return "fgpu";
        case COMPARE_BILINEAR: return "bilinear";
        case COMPARE_CATMULL:  return "catmull";
        default:               return "nearest";
    }
}

static void loadInitialPathsAndTarget() {
    if (gSt.targetCached) return;
    gSt.renderScale = 5.0f / 7.0f;
    gSt.renderPx = 0u;
    if (const char* lf = getenv("SF_VR_LIVE_FILE"); lf && lf[0]) {
        strncpy(gSt.liveFilePath, lf, sizeof(gSt.liveFilePath) - 1);
    }
    if (const char* tf = getenv("SF_VR_TELEMETRY_FILE"); tf && tf[0]) {
        strncpy(gSt.telemetryFilePath, tf, sizeof(gSt.telemetryFilePath) - 1);
    }
    if (const char* es = getenv("SF_VR_RENDER_SCALE"); es && es[0]) {
        float v = parseFloatSimple(es);
        if (v >= 0.35f && v <= 0.90f) gSt.renderScale = normalizeRenderScale(v);
    }
    if (const char* ep = getenv("SF_VR_RENDER_PX"); ep && ep[0]) {
        int px = atoi(ep);
        if (px >= 256 && px <= 2560) gSt.renderPx = static_cast<uint32_t>((px / 4) * 4);
    }
    if (gSt.liveFilePath[0]) {
        int fd = open(gSt.liveFilePath, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[512] = {};
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) {
                buf[n] = '\0';
                const char* p = buf;
                while (*p) {
                    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
                    if (!*p) break;
                    const char* end = p;
                    while (*end && *end != '\n' && *end != '\r') end++;
                    if (strncmp(p, "scale=", 6) == 0) {
                        float v = parseFloatSimple(p + 6);
                        if (v >= 0.35f && v <= 0.90f) gSt.renderScale = normalizeRenderScale(v);
                    } else if (strncmp(p, "render_px=", 10) == 0) {
                        int px = atoi(p + 10);
                        gSt.renderPx = (px >= 256 && px <= 2560) ? static_cast<uint32_t>((px / 4) * 4) : 0u;
                    } else if (strncmp(p, "mode=", 5) == 0) {
                        parseMode(p + 5);
                    } else if (strncmp(p, "compare=", 8) == 0) {
                        parseCompare(p + 8);
                    } else if (strncmp(p, "roi=", 4) == 0) {
                        int r = atoi(p + 4);
                        if (r >= 128 && r <= 1536) gSt.roiLowPx = (r / 4) * 4;
                    } else if (strncmp(p, "hud=", 4) == 0) {
                        gSt.hudOn = (atoi(p + 4) != 0);
                    } else if (strncmp(p, "sharpness=", 10) == 0) {
                        float sh = parseFloatSimple(p + 10);
                        if (sh >= 0.0f && sh <= 1.5f) gSt.sharpness = sh;
                    }
                    p = (*end) ? (end + 1) : end;
                }
            }
        }
    }
    gSt.targetCached = true;
}

static void pollLiveConfig(double now) {
    if (!gSt.liveFilePath[0] || (now - gSt.lastLivePollMs) < 250.0) return;
    gSt.lastLivePollMs = now;
    int fd = open(gSt.liveFilePath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[512] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    const char* p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        const char* end = p;
        while (*end && *end != '\n' && *end != '\r') end++;
        if (strncmp(p, "mode=", 5) == 0)          parseMode(p + 5);
        else if (strncmp(p, "compare=", 8) == 0)  parseCompare(p + 8);
        else if (strncmp(p, "roi=", 4) == 0) {
            int r = atoi(p + 4);
            if (r >= 128 && r <= 1536) gSt.roiLowPx = (r / 4) * 4;
        } else if (strncmp(p, "hud=", 4) == 0) {
            gSt.hudOn = (atoi(p + 4) != 0);
        } else if (strncmp(p, "sharpness=", 10) == 0) {
            float sh = parseFloatSimple(p + 10);
            if (sh >= 0.0f && sh <= 1.5f) gSt.sharpness = sh;
        }
        p = (*end) ? (end + 1) : end;
    }
}

static void flushTelemetry(double now) {
    if (!gSt.telemetryFilePath[0] || (now - gSt.lastTelemetryMs) < 1000.0) return;
    double dtSec = (gSt.lastTelemetryMs > 0.0) ? ((now - gSt.lastTelemetryMs) * 1e-3) : 1.0;
    double fps = static_cast<double>(gSt.frames - gSt.lastTelemFrames) / (dtSec > 1e-3 ? dtSec : 1.0);
    gSt.lastTelemetryMs = now;
    gSt.lastTelemFrames = gSt.frames;

    char tmpPath[280] = {};
    snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", gSt.telemetryFilePath);
    char out[896] = {};
    int len = snprintf(
        out, sizeof(out),
        "{\n"
        "  \"mode\": \"%s\",\n"
        "  \"compare\": \"%s\",\n"
        "  \"roi_low_px\": %d,\n"
        "  \"sharpness\": %.2f,\n"
        "  \"hud\": %s,\n"
        "  \"npu_connected\": false,\n"
        "  \"gles_direct\": false,\n"
        "  \"vk_direct\": true,\n"
        "  \"openvr\": true,\n"
        "  \"render_scale\": %.4f,\n"
        "  \"app_eye\": [%u, %u],\n"
        "  \"compositor_eye\": [%u, %u],\n"
        "  \"array_size\": 1,\n"
        "  \"fps\": %.2f,\n"
        "  \"frames\": %llu,\n"
        "  \"npu_eyes\": 0,\n"
        "  \"fallback_eyes\": %llu,\n"
        "  \"last_pack_ms\": 0.000,\n"
        "  \"last_cdsp_ms\": 0.000,\n"
        "  \"last_unpack_ms\": %.3f,\n"
        "  \"last_endframe_ms\": %.3f\n"
        "}\n",
        modeLabel(),
        compareLabel(),
        static_cast<int>(gSt.roiLowPx),
        static_cast<double>(gSt.sharpness),
        gSt.hudOn ? "true" : "false",
        (gSt.outW > 0) ? (static_cast<double>(gSt.inW) / static_cast<double>(gSt.outW)) : 0.5,
        gSt.inW, gSt.inH,
        gSt.outW, gSt.outH,
        fps,
        static_cast<unsigned long long>(gSt.frames),
        static_cast<unsigned long long>(gSt.upscaledEyes),
        gSt.lastUnpackMs,
        gSt.lastEndframeMs
    );
    if (len <= 0) return;
    int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        (void)write(fd, out, static_cast<size_t>(len));
        close(fd);
        rename(tmpPath, gSt.telemetryFilePath);
    }
}

// --- Vulkan Upscaler Resource Management ---

static uint32_t findMemType(uint32_t typeBits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props = {};
    gSt.vk.GetPhysicalDeviceMemoryProperties(gSt.vkPhys, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        if (typeBits & (1u << i)) return i;
    }
    return UINT32_MAX;
}

static bool classifyVkFmt(uint32_t rawFmt, VkFormat& appFmt, VkFormat& unormFmt, bool& isSrgb) {
    VkFormat fmt = static_cast<VkFormat>(rawFmt);
    appFmt = fmt;
    switch (fmt) {
        case VK_FORMAT_R8G8B8A8_UNORM: unormFmt = VK_FORMAT_R8G8B8A8_UNORM; isSrgb = false; return true;
        case VK_FORMAT_R8G8B8A8_SRGB:  unormFmt = VK_FORMAT_R8G8B8A8_UNORM; isSrgb = true;  return true;
        case VK_FORMAT_B8G8R8A8_UNORM: unormFmt = VK_FORMAT_B8G8R8A8_UNORM; isSrgb = false; return true;
        case VK_FORMAT_B8G8R8A8_SRGB:  unormFmt = VK_FORMAT_B8G8R8A8_UNORM; isSrgb = true;  return true;
        default: return false;
    }
}

static void destroyVulkanState() {
    if (gSt.vkDevice == VK_NULL_HANDLE || !gSt.vk.ready) return;
    auto& v = gSt.vk;
    v.DeviceWaitIdle(gSt.vkDevice);

    for (uint32_t i = 0; i < kMaxSrcCache; i++) {
        if (gSt.srcCache[i].view) v.DestroyImageView(gSt.vkDevice, gSt.srcCache[i].view, nullptr);
        gSt.srcCache[i] = SrcCacheEntry{};
    }
    for (int e = 0; e < 2; e++) {
        if (gSt.msaaResView[e]) v.DestroyImageView(gSt.vkDevice, gSt.msaaResView[e], nullptr);
        if (gSt.msaaResImg[e])  v.DestroyImage(gSt.vkDevice, gSt.msaaResImg[e], nullptr);
        if (gSt.msaaResMem[e])  v.FreeMemory(gSt.vkDevice, gSt.msaaResMem[e], nullptr);
        gSt.msaaResView[e] = VK_NULL_HANDLE;
        gSt.msaaResImg[e]  = VK_NULL_HANDLE;
        gSt.msaaResMem[e]  = VK_NULL_HANDLE;
        gSt.msaaResDs[e]   = VK_NULL_HANDLE;
        gSt.msaaW[e] = gSt.msaaH[e] = 0;

        for (uint32_t s = 0; s < kRing; s++) {
            if (gSt.outFbos[e][s])  v.DestroyFramebuffer(gSt.vkDevice, gSt.outFbos[e][s], nullptr);
            if (gSt.outViews[e][s]) v.DestroyImageView(gSt.vkDevice, gSt.outViews[e][s], nullptr);
            if (gSt.outImgs[e][s])  v.DestroyImage(gSt.vkDevice, gSt.outImgs[e][s], nullptr);
            if (gSt.outMems[e][s])  v.FreeMemory(gSt.vkDevice, gSt.outMems[e][s], nullptr);
            if (gSt.fences[e][s])   v.DestroyFence(gSt.vkDevice, gSt.fences[e][s], nullptr);
            gSt.outFbos[e][s]  = VK_NULL_HANDLE;
            gSt.outViews[e][s] = VK_NULL_HANDLE;
            gSt.outImgs[e][s]  = VK_NULL_HANDLE;
            gSt.outMems[e][s]  = VK_NULL_HANDLE;
            gSt.fences[e][s]   = VK_NULL_HANDLE;
            gSt.cmdBufs[e][s]  = VK_NULL_HANDLE;
        }
    }
    if (gSt.cmdPool)       v.DestroyCommandPool(gSt.vkDevice, gSt.cmdPool, nullptr);
    if (gSt.descPool)      v.DestroyDescriptorPool(gSt.vkDevice, gSt.descPool, nullptr);
    if (gSt.pipeline)      v.DestroyPipeline(gSt.vkDevice, gSt.pipeline, nullptr);
    if (gSt.renderPass)    v.DestroyRenderPass(gSt.vkDevice, gSt.renderPass, nullptr);
    if (gSt.plGfx)         v.DestroyPipelineLayout(gSt.vkDevice, gSt.plGfx, nullptr);
    if (gSt.dslGfx)        v.DestroyDescriptorSetLayout(gSt.vkDevice, gSt.dslGfx, nullptr);
    if (gSt.modVert)       v.DestroyShaderModule(gSt.vkDevice, gSt.modVert, nullptr);
    if (gSt.modFrag)       v.DestroyShaderModule(gSt.vkDevice, gSt.modFrag, nullptr);
    if (gSt.linearSampler) v.DestroySampler(gSt.vkDevice, gSt.linearSampler, nullptr);

    gSt.cmdPool = VK_NULL_HANDLE;
    gSt.descPool = VK_NULL_HANDLE;
    gSt.pipeline = VK_NULL_HANDLE;
    gSt.renderPass = VK_NULL_HANDLE;
    gSt.plGfx = VK_NULL_HANDLE;
    gSt.dslGfx = VK_NULL_HANDLE;
    gSt.modVert = VK_NULL_HANDLE;
    gSt.modFrag = VK_NULL_HANDLE;
    gSt.linearSampler = VK_NULL_HANDLE;
    gSt.vkDevice = VK_NULL_HANDLE;
}

static bool ensureVulkanPipeline(
    const VRVulkanTextureData_t& vd, VkFormat appFmt, VkFormat unormFmt, bool isSrgb, uint32_t outW, uint32_t outH
) {
    if (gSt.vkDevice == vd.m_pDevice && gSt.outAppFmt == appFmt &&
        gSt.outW == outW && gSt.outH == outH && gSt.pipeline != VK_NULL_HANDLE) {
        return true;
    }
    destroyVulkanState();

    if (!loadVulkanDispatch(vd.m_pInstance, vd.m_pDevice, gSt.vk)) {
        logMsg("loadVulkanDispatch failed");
        return false;
    }
    auto& v = gSt.vk;
    gSt.vkDevice = vd.m_pDevice;
    gSt.vkPhys = vd.m_pPhysicalDevice;
    gSt.queueFamily = vd.m_nQueueFamilyIndex;
    gSt.outAppFmt = appFmt;
    gSt.sampleUnormFmt = unormFmt;
    gSt.isSrgb = isSrgb;
    gSt.outW = outW;
    gSt.outH = outH;

    VkSamplerCreateInfo sampCi = {};
    sampCi.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampCi.magFilter = VK_FILTER_LINEAR;
    sampCi.minFilter = VK_FILTER_LINEAR;
    sampCi.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCi.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (v.CreateSampler(gSt.vkDevice, &sampCi, nullptr, &gSt.linearSampler) != VK_SUCCESS) return false;

    VkShaderModuleCreateInfo smV = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kUpscaleVertSpv), kUpscaleVertSpv};
    VkShaderModuleCreateInfo smF = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kUpscaleFragSpv), kUpscaleFragSpv};
    if (v.CreateShaderModule(gSt.vkDevice, &smV, nullptr, &gSt.modVert) != VK_SUCCESS ||
        v.CreateShaderModule(gSt.vkDevice, &smF, nullptr, &gSt.modFrag) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding b0 = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dslCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &b0};
    if (v.CreateDescriptorSetLayout(gSt.vkDevice, &dslCi, nullptr, &gSt.dslGfx) != VK_SUCCESS) return false;

    VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushUnpack)};
    VkPipelineLayoutCreateInfo plCi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &gSt.dslGfx, 1, &pcr};
    if (v.CreatePipelineLayout(gSt.vkDevice, &plCi, nullptr, &gSt.plGfx) != VK_SUCCESS) return false;

    // OpenVR Submit expects Vulkan images in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
    VkAttachmentDescription att = {};
    att.format = appFmt;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    VkAttachmentReference colorRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &colorRef;

    VkSubpassDependency deps[2] = {};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;

    VkRenderPassCreateInfo rpCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &att, 1, &sub, 2, deps};
    if (v.CreateRenderPass(gSt.vkDevice, &rpCi, nullptr, &gSt.renderPass) != VK_SUCCESS) return false;

    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT,   gSt.modVert, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, gSt.modFrag, "main", nullptr},
    };
    VkPipelineVertexInputStateCreateInfo viCi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 0, nullptr, 0, nullptr};
    VkPipelineInputAssemblyStateCreateInfo iaCi = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkPipelineViewportStateCreateInfo vpCi = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo rsCi = {};
    rsCi.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rsCi.polygonMode = VK_POLYGON_MODE_FILL;
    rsCi.cullMode = VK_CULL_MODE_NONE;
    rsCi.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rsCi.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo msCi = {};
    msCi.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    msCi.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cbAtt = {};
    cbAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cbCi = {};
    cbCi.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cbCi.attachmentCount = 1;
    cbCi.pAttachments = &cbAtt;
    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynCi = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynStates};

    VkGraphicsPipelineCreateInfo gpCi = {};
    gpCi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpCi.stageCount = 2;
    gpCi.pStages = stages;
    gpCi.pVertexInputState = &viCi;
    gpCi.pInputAssemblyState = &iaCi;
    gpCi.pViewportState = &vpCi;
    gpCi.pRasterizationState = &rsCi;
    gpCi.pMultisampleState = &msCi;
    gpCi.pColorBlendState = &cbCi;
    gpCi.pDynamicState = &dynCi;
    gpCi.layout = gSt.plGfx;
    gpCi.renderPass = gSt.renderPass;
    gpCi.subpass = 0;
    if (v.CreateGraphicsPipelines(gSt.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &gSt.pipeline) != VK_SUCCESS) return false;

    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 128};
    VkDescriptorPoolCreateInfo dpCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 128, 1, &ps};
    if (v.CreateDescriptorPool(gSt.vkDevice, &dpCi, nullptr, &gSt.descPool) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo cpCi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, gSt.queueFamily};
    if (v.CreateCommandPool(gSt.vkDevice, &cpCi, nullptr, &gSt.cmdPool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbAi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, gSt.cmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkFenceCreateInfo fenceCi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};

    for (int e = 0; e < 2; e++) {
        for (uint32_t s = 0; s < kRing; s++) {
            VkImageCreateInfo imCi = {};
            imCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            imCi.imageType = VK_IMAGE_TYPE_2D;
            imCi.format = appFmt;
            imCi.extent = {outW, outH, 1};
            imCi.mipLevels = 1;
            imCi.arrayLayers = 1;
            imCi.samples = VK_SAMPLE_COUNT_1_BIT;
            imCi.tiling = VK_IMAGE_TILING_OPTIMAL;
            imCi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            imCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (v.CreateImage(gSt.vkDevice, &imCi, nullptr, &gSt.outImgs[e][s]) != VK_SUCCESS) return false;

            VkMemoryRequirements mreq = {};
            v.GetImageMemoryRequirements(gSt.vkDevice, gSt.outImgs[e][s], &mreq);
            uint32_t mt = findMemType(mreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mreq.size, mt};
            if (v.AllocateMemory(gSt.vkDevice, &mai, nullptr, &gSt.outMems[e][s]) != VK_SUCCESS) return false;
            v.BindImageMemory(gSt.vkDevice, gSt.outImgs[e][s], gSt.outMems[e][s], 0);

            VkImageViewCreateInfo ivCi = {};
            ivCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            ivCi.image = gSt.outImgs[e][s];
            ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivCi.format = appFmt;
            ivCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (v.CreateImageView(gSt.vkDevice, &ivCi, nullptr, &gSt.outViews[e][s]) != VK_SUCCESS) return false;

            VkFramebufferCreateInfo fbCi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, gSt.renderPass, 1, &gSt.outViews[e][s], outW, outH, 1};
            if (v.CreateFramebuffer(gSt.vkDevice, &fbCi, nullptr, &gSt.outFbos[e][s]) != VK_SUCCESS) return false;

            if (v.AllocateCommandBuffers(gSt.vkDevice, &cbAi, &gSt.cmdBufs[e][s]) != VK_SUCCESS) return false;
            if (v.CreateFence(gSt.vkDevice, &fenceCi, nullptr, &gSt.fences[e][s]) != VK_SUCCESS) return false;
        }
    }
    logMsg("Initialized OpenVR zero-copy VkRenderPass pipeline: -> %ux%u fmt=%d", outW, outH, static_cast<int>(appFmt));
    return true;
}

static VkDescriptorSet getOrCreateSrcDescriptor(uint64_t imgHandle, uint32_t arrayLayer, uint32_t w, uint32_t h) {
    auto& v = gSt.vk;
    for (uint32_t i = 0; i < kMaxSrcCache; i++) {
        const auto& c = gSt.srcCache[i];
        if (c.imageHandle == imgHandle && c.arrayLayer == arrayLayer && c.w == w && c.h == h && c.ds != VK_NULL_HANDLE) {
            return c.ds;
        }
    }

    uint32_t idx = gSt.srcCacheNext % kMaxSrcCache;
    gSt.srcCacheNext++;
    if (gSt.srcCache[idx].view) {
        v.DeviceWaitIdle(gSt.vkDevice);
        v.DestroyImageView(gSt.vkDevice, gSt.srcCache[idx].view, nullptr);
        gSt.srcCache[idx].view = VK_NULL_HANDLE;
    }

    // Use exact gSt.outAppFmt so DXVK's non-MUTABLE_FORMAT_BIT UBWC images stay 100% spec-compliant
    VkImageView view = VK_NULL_HANDLE;
    VkImageViewCreateInfo ivCi = {};
    ivCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivCi.image = reinterpret_cast<VkImage>(imgHandle);
    ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivCi.format = gSt.outAppFmt;
    ivCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
    if (v.CreateImageView(gSt.vkDevice, &ivCi, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;

    VkDescriptorSet ds = gSt.srcCache[idx].ds;
    if (ds == VK_NULL_HANDLE) {
        VkDescriptorSetAllocateInfo dsAi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, gSt.descPool, 1, &gSt.dslGfx};
        if (v.AllocateDescriptorSets(gSt.vkDevice, &dsAi, &ds) != VK_SUCCESS) {
            v.DestroyImageView(gSt.vkDevice, view, nullptr);
            return VK_NULL_HANDLE;
        }
    }
    VkDescriptorImageInfo di = {gSt.linearSampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet ws = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di, nullptr, nullptr};
    v.UpdateDescriptorSets(gSt.vkDevice, 1, &ws, 0, nullptr);

    gSt.srcCache[idx] = {imgHandle, arrayLayer, w, h, gSt.outAppFmt, view, ds};
    return ds;
}

static bool ensureMsaaResolveTarget(int eye, uint32_t w, uint32_t h) {
    if (gSt.msaaResImg[eye] != VK_NULL_HANDLE && gSt.msaaW[eye] == w && gSt.msaaH[eye] == h) return true;
    auto& v = gSt.vk;
    if (gSt.msaaResImg[eye]) {
        v.DeviceWaitIdle(gSt.vkDevice);
        if (gSt.msaaResView[eye]) v.DestroyImageView(gSt.vkDevice, gSt.msaaResView[eye], nullptr);
        v.DestroyImage(gSt.vkDevice, gSt.msaaResImg[eye], nullptr);
        v.FreeMemory(gSt.vkDevice, gSt.msaaResMem[eye], nullptr);
        gSt.msaaResView[eye] = VK_NULL_HANDLE;
        gSt.msaaResImg[eye] = VK_NULL_HANDLE;
        gSt.msaaResMem[eye] = VK_NULL_HANDLE;
    }
    VkImageCreateInfo imCi = {};
    imCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imCi.imageType = VK_IMAGE_TYPE_2D;
    imCi.format = gSt.outAppFmt;
    imCi.extent = {w, h, 1};
    imCi.mipLevels = 1;
    imCi.arrayLayers = 1;
    imCi.samples = VK_SAMPLE_COUNT_1_BIT;
    imCi.tiling = VK_IMAGE_TILING_OPTIMAL;
    imCi.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    imCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (v.CreateImage(gSt.vkDevice, &imCi, nullptr, &gSt.msaaResImg[eye]) != VK_SUCCESS) return false;

    VkMemoryRequirements mreq = {};
    v.GetImageMemoryRequirements(gSt.vkDevice, gSt.msaaResImg[eye], &mreq);
    uint32_t mt = findMemType(mreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mreq.size, mt};
    if (v.AllocateMemory(gSt.vkDevice, &mai, nullptr, &gSt.msaaResMem[eye]) != VK_SUCCESS) return false;
    v.BindImageMemory(gSt.vkDevice, gSt.msaaResImg[eye], gSt.msaaResMem[eye], 0);

    VkImageViewCreateInfo ivCi = {};
    ivCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivCi.image = gSt.msaaResImg[eye];
    ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivCi.format = gSt.outAppFmt;
    ivCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (v.CreateImageView(gSt.vkDevice, &ivCi, nullptr, &gSt.msaaResView[eye]) != VK_SUCCESS) return false;

    if (gSt.msaaResDs[eye] == VK_NULL_HANDLE) {
        VkDescriptorSetAllocateInfo dsAi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, gSt.descPool, 1, &gSt.dslGfx};
        if (v.AllocateDescriptorSets(gSt.vkDevice, &dsAi, &gSt.msaaResDs[eye]) != VK_SUCCESS) return false;
    }
    VkDescriptorImageInfo di = {gSt.linearSampler, gSt.msaaResView[eye], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet ws = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, gSt.msaaResDs[eye], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di, nullptr, nullptr};
    v.UpdateDescriptorSets(gSt.vkDevice, 1, &ws, 0, nullptr);

    gSt.msaaW[eye] = w;
    gSt.msaaH[eye] = h;
    return true;
}

static void refreshEyeGeometryIfNeeded(int eye) {
    if (gSt.eyeGeom[eye].valid || !gSt.sysObj || !gSt.origSysVtbl[2] || !gSt.origSysVtbl[4]) return;
    using PFN_GetProjRaw = void (*)(void*, int, float*, float*, float*, float*);
    using PFN_GetEyeToHead = HmdMatrix34_t (*)(void*, int);

    auto getProj = reinterpret_cast<PFN_GetProjRaw>(gSt.origSysVtbl[2]);
    auto getE2H  = reinterpret_cast<PFN_GetEyeToHead>(gSt.origSysVtbl[4]);

    float pfL = -1.0f, pfR = 1.0f, pfTop = -1.0f, pfBot = 1.0f;
    getProj(gSt.sysObj, eye, &pfL, &pfR, &pfTop, &pfBot);
    HmdMatrix34_t m = getE2H(gSt.sysObj, eye);

    auto& g = gSt.eyeGeom[eye];
    g.tanL = pfL;
    g.tanR = pfR;
    // OpenVR GetProjectionRaw returns negative tangent for top (-tanUp) and positive for bottom (+tanDown)
    g.tanU = -pfTop;
    g.tanD = -pfBot;
    g.R[0] = m.m[0][0]; g.R[1] = m.m[0][1]; g.R[2] = m.m[0][2];
    g.R[3] = m.m[1][0]; g.R[4] = m.m[1][1]; g.R[5] = m.m[1][2];
    g.R[6] = m.m[2][0]; g.R[7] = m.m[2][1]; g.R[8] = m.m[2][2];
    g.valid = true;
}

// --- Hooked OpenVR Methods ---

static void hook_SysGetRecommendedRenderTargetSize(void* self, uint32_t* pnWidth, uint32_t* pnHeight) {
    using PFN_Orig = void (*)(void*, uint32_t*, uint32_t*);
    auto orig = reinterpret_cast<PFN_Orig>(gSt.origSysVtbl[0]);
    orig(self, pnWidth, pnHeight);
    if (!pnWidth || !pnHeight || !gSt.sceneActive) return;

    SpinGuard lk;
    loadInitialPathsAndTarget();
    uint32_t ow = *pnWidth;
    uint32_t oh = *pnHeight;
    if (ow == 0 || oh == 0) return;

    uint32_t sw = ow, sh = oh;
    if (gSt.renderPx > 0u && gSt.renderPx < ow) {
        sw = gSt.renderPx;
        sh = (static_cast<uint32_t>(static_cast<float>(oh) * (static_cast<float>(gSt.renderPx) / static_cast<float>(ow)) + 0.5f) / 4u) * 4u;
    } else {
        sw = (static_cast<uint32_t>(static_cast<float>(ow) * gSt.renderScale + 0.5f) / 4u) * 4u;
        sh = (static_cast<uint32_t>(static_cast<float>(oh) * gSt.renderScale + 0.5f) / 4u) * 4u;
    }
    if (gSt.origRecW != ow || gSt.origRecH != oh) {
        logMsg("GetRecommendedRenderTargetSize: %ux%u -> %ux%u", ow, oh, sw, sh);
    }
    gSt.origRecW = ow;
    gSt.origRecH = oh;
    gSt.scaledRecW = sw;
    gSt.scaledRecH = sh;
    *pnWidth = sw;
    *pnHeight = sh;
}

static int hook_CompositorSubmit(
    void* self, int eEye, const Texture_t* pTexture, const VRTextureBounds_t* pBounds, int nSubmitFlags
) {
    double tCall0 = nowMs();
    using PFN_Submit = int (*)(void*, int, const Texture_t*, const VRTextureBounds_t*, int);
    auto origSubmit = reinterpret_cast<PFN_Submit>(gSt.origCompVtbl[gSt.compSubmitSlot]);

    if (!gSt.sceneActive || !pTexture || !pTexture->handle || pTexture->eType != 2 /* TextureType_Vulkan */ ||
        (eEye != 0 && eEye != 1) || (nSubmitFlags & kSubmitLensDistortionAlreadyApplied) != 0) {
        return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
    }

    const auto* vd = reinterpret_cast<const VRVulkanTextureData_t*>(pTexture->handle);
    uint32_t arrayLayer = 0;
    if ((nSubmitFlags & kSubmitVulkanTextureWithArrayData) != 0) {
        const auto* ad = reinterpret_cast<const VRVulkanTextureArrayData_t*>(pTexture->handle);
        if (ad->m_unArrayIndex < ad->m_unArraySize) arrayLayer = ad->m_unArrayIndex;
    }

    VkFormat appFmt = VK_FORMAT_UNDEFINED, unormFmt = VK_FORMAT_UNDEFINED;
    bool isSrgb = false;
    if (vd->m_nImage == 0 || vd->m_pDevice == VK_NULL_HANDLE || vd->m_pQueue == VK_NULL_HANDLE ||
        vd->m_nWidth < 64 || vd->m_nHeight < 64 || !classifyVkFmt(vd->m_nFormat, appFmt, unormFmt, isSrgb)) {
        return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
    }

    float uLo = 0.0f, uHi = 1.0f, vLo = 0.0f, vHi = 1.0f;
    bool uFlipped = false, vFlipped = false, hasSubrect = false;
    if (pBounds) {
        uFlipped = (pBounds->uMin > pBounds->uMax);
        vFlipped = (pBounds->vMin > pBounds->vMax);
        uLo = uFlipped ? pBounds->uMax : pBounds->uMin;
        uHi = uFlipped ? pBounds->uMin : pBounds->uMax;
        vLo = vFlipped ? pBounds->vMax : pBounds->vMin;
        vHi = vFlipped ? pBounds->vMin : pBounds->vMax;
        if (uLo < 0.0f) uLo = 0.0f;
        if (uHi > 1.0f) uHi = 1.0f;
        if (vLo < 0.0f) vLo = 0.0f;
        if (vHi > 1.0f) vHi = 1.0f;
        if (uHi - uLo < 0.05f) { uLo = 0.0f; uHi = 1.0f; }
        if (vHi - vLo < 0.05f) { vLo = 0.0f; vHi = 1.0f; }
        hasSubrect = (uLo > 1e-4f || uHi < 0.9999f || vLo > 1e-4f || vHi < 0.9999f);
    }
    int32_t srcX = static_cast<int32_t>(static_cast<float>(vd->m_nWidth)  * uLo + 0.5f);
    int32_t srcY = static_cast<int32_t>(static_cast<float>(vd->m_nHeight) * vLo + 0.5f);
    uint32_t eyeInW = static_cast<uint32_t>(static_cast<float>(vd->m_nWidth)  * (uHi - uLo) + 0.5f);
    uint32_t eyeInH = static_cast<uint32_t>(static_cast<float>(vd->m_nHeight) * (vHi - vLo) + 0.5f);
    if (eyeInW < 64 || eyeInH < 64) {
        return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
    }

    VkImage outVkImg = VK_NULL_HANDLE;
    uint32_t outW = 0, outH = 0;
    {
        SpinGuard lk;
        loadInitialPathsAndTarget();
        pollLiveConfig(tCall0);
        refreshEyeGeometryIfNeeded(eEye);

        if (gSt.scaledRecW > 0 && eyeInW == gSt.scaledRecW && eyeInH == gSt.scaledRecH && gSt.origRecW > 0) {
            outW = gSt.origRecW;
            outH = gSt.origRecH;
        } else if (gSt.origRecW > eyeInW) {
            outW = gSt.origRecW;
            outH = gSt.origRecH;
        } else {
            float s = (gSt.renderScale >= 0.35f && gSt.renderScale <= 0.90f) ? gSt.renderScale : (5.0f / 7.0f);
            outW = ((static_cast<uint32_t>(static_cast<float>(eyeInW) / s + 0.5f) + 1u) / 2u) * 2u;
            outH = ((static_cast<uint32_t>(static_cast<float>(eyeInH) / s + 0.5f) + 1u) / 2u) * 2u;
        }

        if (outW <= eyeInW || !ensureVulkanPipeline(*vd, appFmt, unormFmt, isSrgb, outW, outH)) {
            return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
        }

        gSt.inW = eyeInW;
        gSt.inH = eyeInH;

        VkDescriptorSet srcDs = VK_NULL_HANDLE;
        bool isMsaa = vd->m_nSampleCount > 1;
        if (isMsaa) {
            if (!ensureMsaaResolveTarget(eEye, vd->m_nWidth, vd->m_nHeight)) {
                return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
            }
            srcDs = gSt.msaaResDs[eEye];
        } else {
            srcDs = getOrCreateSrcDescriptor(vd->m_nImage, arrayLayer, vd->m_nWidth, vd->m_nHeight);
            if (srcDs == VK_NULL_HANDLE) {
                return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
            }
        }

        auto& v = gSt.vk;
        uint32_t slot = gSt.eyeRingIdx[eEye]++ & (kRing - 1u);
        VkCommandBuffer cb = gSt.cmdBufs[eEye][slot];
        VkFence fence = gSt.fences[eEye][slot];
        outVkImg = gSt.outImgs[eEye][slot];

        double tDraw0 = nowMs();
        v.WaitForFences(gSt.vkDevice, 1, &fence, VK_TRUE, UINT64_MAX);
        v.ResetFences(gSt.vkDevice, 1, &fence);
        v.ResetCommandBuffer(cb, 0);

        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        v.BeginCommandBuffer(cb, &bi);

        VkImage srcVkImg = reinterpret_cast<VkImage>(vd->m_nImage);
        if (isMsaa) {
            VkImageMemoryBarrier resPre = {};
            resPre.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            resPre.srcAccessMask = 0;
            resPre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            resPre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            resPre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            resPre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            resPre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            resPre.image = gSt.msaaResImg[eEye];
            resPre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            v.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &resPre);

            VkImageResolve reg = {};
            reg.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, arrayLayer, 1};
            reg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            reg.extent = {vd->m_nWidth, vd->m_nHeight, 1};
            v.CmdResolveImage(cb, srcVkImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              gSt.msaaResImg[eEye], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

            VkImageMemoryBarrier resPost = resPre;
            resPost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            resPost.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            resPost.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            resPost.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            v.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &resPost);
        } else {
            VkImageMemoryBarrier toRead = {};
            toRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            toRead.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toRead.image = srcVkImg;
            toRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
            v.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &toRead);
        }

        VkRenderPassBeginInfo rpBi = {
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
            gSt.renderPass, gSt.outFbos[eEye][slot], {{0, 0}, {outW, outH}}, 0, nullptr
        };
        v.CmdBeginRenderPass(cb, &rpBi, VK_SUBPASS_CONTENTS_INLINE);
        v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.pipeline);
        v.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.plGfx, 0, 1, &srcDs, 0, nullptr);

        VkViewport vp = {0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
        VkRect2D scis = {{0, 0}, {outW, outH}};
        v.CmdSetViewport(cb, 0, 1, &vp);
        v.CmdSetScissor(cb, 0, 1, &scis);

        const auto& eg = gSt.eyeGeom[eEye];
        float tanY0 = vFlipped ? eg.tanD : eg.tanU;
        float tanY1 = vFlipped ? eg.tanU : eg.tanD;
        int32_t roiLowW = (minI32(gSt.roiLowPx, static_cast<int32_t>(eyeInW)) / 4) * 4;
        float roiHalfTan = 0.42f * (static_cast<float>(roiLowW) / static_cast<float>(eyeInW)) * (eg.tanR - eg.tanL);

        int32_t flags = (gSt.dispMode & 15) |
                        (gSt.hudOn ? 16 : 0) |
                        ((gSt.compareMode & 3) << 7) |
                        (isSrgb ? 2048 : 0) |
                        (hasSubrect ? 4096 : 0);
        PushUnpack pc = {
            static_cast<int32_t>(vd->m_nWidth), static_cast<int32_t>(vd->m_nHeight),
            static_cast<int32_t>(outW), static_cast<int32_t>(outH),
            hasSubrect ? srcX : 0,
            hasSubrect ? srcY : 0,
            hasSubrect ? static_cast<int32_t>(eyeInW) : static_cast<int32_t>(outW),
            hasSubrect ? static_cast<int32_t>(eyeInH) : static_cast<int32_t>(outH),
            0, 0, 0, flags,
            eg.tanL, eg.tanR, tanY0, tanY1,
            eg.R[0], eg.R[1], eg.R[2],
            eg.R[3], eg.R[4], eg.R[5],
            eg.R[6], eg.R[7], eg.R[8],
            roiHalfTan, gSt.sharpness
        };
        v.CmdPushConstants(cb, gSt.plGfx, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
        v.CmdDraw(cb, 3, 1, 0, 0);
        v.CmdEndRenderPass(cb);

        if (!isMsaa) {
            VkImageMemoryBarrier backToSrc = {};
            backToSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            backToSrc.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            backToSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            backToSrc.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            backToSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            backToSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            backToSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            backToSrc.image = srcVkImg;
            backToSrc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
            v.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &backToSrc);
        }

        v.EndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
        v.QueueSubmit(vd->m_pQueue, 1, &si, fence);

        gSt.eyeDrawMsAcc += (nowMs() - tDraw0);
        gSt.upscaledEyes++;
    }

    VRVulkanTextureData_t outVd = *vd;
    outVd.m_nImage = reinterpret_cast<uint64_t>(outVkImg);
    outVd.m_nWidth = outW;
    outVd.m_nHeight = outH;
    outVd.m_nSampleCount = 1;

    uint8_t modTexStorage[256] = {};
    size_t copyBytes = sizeof(Texture_t);
    if ((nSubmitFlags & kSubmitTextureWithPose) && (nSubmitFlags & kSubmitTextureWithDepth)) copyBytes = 144;
    else if (nSubmitFlags & kSubmitTextureWithDepth) copyBytes = 96;
    else if (nSubmitFlags & kSubmitTextureWithPose)  copyBytes = 64;
    memcpy(modTexStorage, pTexture, copyBytes);
    auto* modTex = reinterpret_cast<Texture_t*>(modTexStorage);
    modTex->handle = &outVd;

    int cleanFlags = nSubmitFlags & ~(kSubmitVulkanTextureWithArrayData | kSubmitTextureWithDepth);
    VRTextureBounds_t outBounds = {};
    const VRTextureBounds_t* passBounds = pBounds;
    if (pBounds && hasSubrect) {
        outBounds.uMin = uFlipped ? 1.0f : 0.0f;
        outBounds.uMax = uFlipped ? 0.0f : 1.0f;
        outBounds.vMin = vFlipped ? 1.0f : 0.0f;
        outBounds.vMax = vFlipped ? 0.0f : 1.0f;
        passBounds = &outBounds;
    }
    int rc = origSubmit(self, eEye, modTex, passBounds, cleanFlags);

    if (eEye == 1) {
        double tNow = nowMs();
        SpinGuard lk;
        gSt.frames++;
        gSt.lastUnpackMs = gSt.eyeDrawMsAcc;
        gSt.eyeDrawMsAcc = 0.0;
        gSt.lastEndframeMs = tNow - tCall0;
        flushTelemetry(tNow);
    }
    return rc;
}

static int hook_CoreInit(void* self, int eAppType, const char* pStartupInfo) {
    using PFN_Init = int (*)(void*, int, const char*);
    auto orig = reinterpret_cast<PFN_Init>(gSt.origCoreVtbl[0]);
    int rc = orig(self, eAppType, pStartupInfo);
    const char* en = getenv("ENABLE_SF_VR_UPSCALE");
    const char* dis = getenv("DISABLE_SF_VR_UPSCALE");
    bool enabled = (en && strcmp(en, "1") == 0) && (!dis || strcmp(dis, "1") != 0);
    // EVRApplicationType_VRApplication_Scene == 1
    gSt.sceneActive = (rc == 0 && enabled && eAppType == 1);
    logMsg("CoreInit appType=%d rc=%d sceneActive=%d", eAppType, rc, gSt.sceneActive ? 1 : 0);
    return rc;
}

static void hook_CoreCleanup(void* self) {
    {
        SpinGuard lk;
        destroyVulkanState();
        gSt.sceneActive = false;
    }
    using PFN_Cleanup = void (*)(void*);
    auto orig = reinterpret_cast<PFN_Cleanup>(gSt.origCoreVtbl[1]);
    orig(self);
}

static void* hook_CoreGetGenericInterface(void* self, const char* pchNameAndVersion, int* peError) {
    using PFN_GetIface = void* (*)(void*, const char*, int*);
    auto orig = reinterpret_cast<PFN_GetIface>(gSt.origCoreVtbl[3]);
    void* iface = orig(self, pchNameAndVersion, peError);
    if (!gSt.sceneActive || !iface || !pchNameAndVersion) return iface;

    SpinGuard lk;
    if (strncmp(pchNameAndVersion, "IVRSystem_", 10) == 0) {
        void** vptr = *reinterpret_cast<void***>(iface);
        if (vptr && vptr != gSt.hookSysVtbl) {
            gSt.sysObj = iface;
            memcpy(gSt.origSysVtbl, vptr, sizeof(gSt.origSysVtbl));
            memcpy(gSt.hookSysVtbl, vptr, sizeof(gSt.hookSysVtbl));
            gSt.hookSysVtbl[0] = reinterpret_cast<void*>(&hook_SysGetRecommendedRenderTargetSize);
            *reinterpret_cast<void***>(iface) = gSt.hookSysVtbl;
            logMsg("Hooked %s (%p)", pchNameAndVersion, iface);
        }
    } else if (strncmp(pchNameAndVersion, "IVRCompositor_", 14) == 0) {
        int ver = atoi(pchNameAndVersion + 14);
        if (ver >= 15) {
            void** vptr = *reinterpret_cast<void***>(iface);
            if (vptr && vptr != gSt.hookCompVtbl) {
                gSt.compObj = iface;
                gSt.compSubmitSlot = (ver >= 29) ? 6 : 5;
                memcpy(gSt.origCompVtbl, vptr, sizeof(gSt.origCompVtbl));
                memcpy(gSt.hookCompVtbl, vptr, sizeof(gSt.hookCompVtbl));
                gSt.hookCompVtbl[gSt.compSubmitSlot] = reinterpret_cast<void*>(&hook_CompositorSubmit);
                *reinterpret_cast<void***>(iface) = gSt.hookCompVtbl;
                logMsg("Hooked %s (%p) submitSlot=%d", pchNameAndVersion, iface, gSt.compSubmitSlot);
            }
        }
    }
    return iface;
}

using PFN_VRClientCoreFactory = void* (*)(const char*, int*);
static PFN_VRClientCoreFactory gRealCoreFactory = nullptr;
static PFN_VRClientCoreFactory gRealHmdFactory = nullptr;

static void* wrapClientCore(const char* pInterfaceName, int* pReturnCode) {
    if (!gRealCoreFactory) return nullptr;
    void* core = gRealCoreFactory(pInterfaceName, pReturnCode);
    if (!core || !pInterfaceName || strncmp(pInterfaceName, "IVRClientCore_", 14) != 0) return core;

    SpinGuard lk;
    void** vptr = *reinterpret_cast<void***>(core);
    if (vptr && vptr != gSt.hookCoreVtbl) {
        gSt.coreObj = core;
        memcpy(gSt.origCoreVtbl, vptr, sizeof(gSt.origCoreVtbl));
        memcpy(gSt.hookCoreVtbl, vptr, sizeof(gSt.hookCoreVtbl));
        gSt.hookCoreVtbl[0] = reinterpret_cast<void*>(&hook_CoreInit);
        gSt.hookCoreVtbl[1] = reinterpret_cast<void*>(&hook_CoreCleanup);
        gSt.hookCoreVtbl[3] = reinterpret_cast<void*>(&hook_CoreGetGenericInterface);
        *reinterpret_cast<void***>(core) = gSt.hookCoreVtbl;
    }
    return core;
}

} // namespace

extern "C" {

__attribute__((visibility("default")))
void* VRClientCoreFactory(const char* pInterfaceName, int* pReturnCode) {
    if (!gRealCoreFactory) {
        gRealCoreFactory = reinterpret_cast<PFN_VRClientCoreFactory>(dlsym(RTLD_NEXT, "VRClientCoreFactory"));
    }
    return wrapClientCore(pInterfaceName, pReturnCode);
}

__attribute__((visibility("default")))
void* HmdSystemFactory(const char* pInterfaceName, int* pReturnCode) {
    if (!gRealHmdFactory) {
        gRealHmdFactory = reinterpret_cast<PFN_VRClientCoreFactory>(dlsym(RTLD_NEXT, "HmdSystemFactory"));
    }
    return gRealHmdFactory ? gRealHmdFactory(pInterfaceName, pReturnCode) : nullptr;
}

// Intercept dlopen (leaving dlsym 100% untouched so Steam's gameoverlayrenderer.so, bash,
// and pressure-vessel never hit RTLD_NEXT caller-PC collisions). When Proton's vrclient or
// native libopenvr_api opens SteamVR's vrclient.so (identified by exporting VRClientCoreFactory),
// stash the real factories and return this module's own dlopen handle.
__attribute__((visibility("default")))
void* dlopen(const char* filename, int flags) {
    using PFN_dlopen_fn = void* (*)(const char*, int);
    static PFN_dlopen_fn sNextDlopen = nullptr;
    if (!sNextDlopen) {
        sNextDlopen = reinterpret_cast<PFN_dlopen_fn>(dlsym(RTLD_NEXT, "dlopen"));
        if (!sNextDlopen) sNextDlopen = reinterpret_cast<PFN_dlopen_fn>(dlvsym(RTLD_NEXT, "dlopen", "GLIBC_2.34"));
        if (!sNextDlopen) sNextDlopen = reinterpret_cast<PFN_dlopen_fn>(dlvsym(RTLD_NEXT, "dlopen", "GLIBC_2.17"));
    }
    void* realHandle = sNextDlopen ? sNextDlopen(filename, flags) : nullptr;
    if (!realHandle || !filename || !strstr(filename, "vrclient")) {
        return realHandle;
    }

    const char* en = getenv("ENABLE_SF_VR_UPSCALE");
    const char* dis = getenv("DISABLE_SF_VR_UPSCALE");
    if (!en || strcmp(en, "1") != 0 || (dis && strcmp(dis, "1") == 0)) {
        return realHandle;
    }

    void* realFactory = dlsym(realHandle, "VRClientCoreFactory");
    if (!realFactory || realFactory == reinterpret_cast<void*>(&VRClientCoreFactory)) {
        return realHandle;
    }

    gRealCoreFactory = reinterpret_cast<PFN_VRClientCoreFactory>(realFactory);
    void* realHmd = dlsym(realHandle, "HmdSystemFactory");
    if (realHmd && realHmd != reinterpret_cast<void*>(&HmdSystemFactory)) {
        gRealHmdFactory = reinterpret_cast<PFN_VRClientCoreFactory>(realHmd);
    }

    Dl_info selfInfo = {};
    if (dladdr(reinterpret_cast<void*>(&VRClientCoreFactory), &selfInfo) && selfInfo.dli_fname) {
        void* selfHandle = sNextDlopen(selfInfo.dli_fname, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
        if (selfHandle) {
            return selfHandle;
        }
    }
    return realHandle;
}

} // extern "C"
