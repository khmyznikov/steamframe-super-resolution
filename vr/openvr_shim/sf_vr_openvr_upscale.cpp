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

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "sf_vr_shared_gaze.h"
#include "sgsr1_hold_frag_spv.h"
#include "sgsr2_convert_frag_spv.h"
#include "sgsr2_upscale_frag_spv.h"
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
    DISP_SGSR2       = 9,
    DISP_SGSR2_SPLIT = 10,
    DISP_OFF         = 11,
    DISP_PASSTHRU    = 12,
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

// --- Minimal ABI-exact OpenVR structs (verified against linuxarm64 openvr.h & Proton vrclient.so) ---

struct HmdMatrix34_t {
    float m[3][4];
};

struct HmdMatrix44_t {
    float m[4][4];
};

struct HmdVector2_t {
    float v[2];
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

struct VRTextureWithPose_t : Texture_t {
    HmdMatrix34_t mDeviceToAbsoluteTracking;
};

struct VRTextureDepthInfo_t {
    void*         handle;
    HmdMatrix44_t mProjection;
    HmdVector2_t  vRange;
};

struct VRTextureWithDepth_t : Texture_t {
    VRTextureDepthInfo_t depth;
};

struct VRTextureWithPoseAndDepth_t : VRTextureWithPose_t {
    VRTextureDepthInfo_t depth;
};

struct TrackedDevicePose_t {
    HmdMatrix34_t mDeviceToAbsoluteTracking;
    float         vVelocity[3];
    float         vAngularVelocity[3];
    int32_t       eTrackingResult;
    bool          bPoseIsValid;
    bool          bDeviceIsConnected;
    char          pad[2];
};

static_assert(sizeof(Texture_t) == 16, "Texture_t ABI mismatch");
static_assert(sizeof(VRTextureWithPose_t) == 64, "VRTextureWithPose_t ABI mismatch");
static_assert(sizeof(VRTextureDepthInfo_t) == 80, "VRTextureDepthInfo_t ABI mismatch");
static_assert(sizeof(VRTextureWithDepth_t) == 96, "VRTextureWithDepth_t ABI mismatch");
static_assert(sizeof(VRTextureWithPoseAndDepth_t) == 144, "VRTextureWithPoseAndDepth_t ABI mismatch");
static_assert(sizeof(TrackedDevicePose_t) == 80, "TrackedDevicePose_t ABI mismatch");

struct InputDigitalActionData_t {
    bool     bActive;
    uint8_t  pad0[7];
    uint64_t activeOrigin;
    bool     bState;
    bool     bChanged;
    uint8_t  pad1[2];
    float    fUpdateTime;
};
static_assert(sizeof(InputDigitalActionData_t) == 24, "InputDigitalActionData_t ABI mismatch");

struct InputAnalogActionData_t {
    bool     bActive;
    uint8_t  pad0[7];
    uint64_t activeOrigin;
    float    x;
    float    y;
    float    z;
    float    deltaX;
    float    deltaY;
    float    deltaZ;
    float    fUpdateTime;
    uint8_t  pad1[4];
};
static_assert(sizeof(InputAnalogActionData_t) == 48, "InputAnalogActionData_t ABI mismatch");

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
static constexpr int32_t kSubmitFrameDiscontinuity           = 32;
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
    float   gazeHeadTanX;
    float   gazeHeadTanY;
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

struct Sgsr2ConvertPush {
    float   uvToPrevUv[16];
    int32_t depthTexW;
    int32_t depthTexH;
    int32_t subX;
    int32_t subY;
    int32_t subW;
    int32_t subH;
    float   cameraFovHor;
    int32_t flags;
    float   unjitOffX;
    float   unjitOffY;
    int32_t outMdaW;
    int32_t outMdaH;
};
static_assert(sizeof(Sgsr2ConvertPush) == 112, "Sgsr2ConvertPush ABI mismatch");

struct Sgsr2UpscalePush {
    int32_t texW;
    int32_t texH;
    int32_t subX;
    int32_t subY;
    int32_t subW;
    int32_t subH;
    int32_t outW;
    int32_t outH;
    float   jitterX;
    float   jitterY;
    float   scaleRatioX;
    float   scaleRatioY;
    float   minLerp;
    float   reset;
    float   sharpness;
    int32_t modeFlags;
    float   tanL;
    float   tanR;
    float   tanY0;
    float   tanY1;
    float   r00, r01, r02;
    float   r10, r11, r12;
    float   r20, r21, r22;
    float   roiHalfTan;
};
static_assert(sizeof(Sgsr2UpscalePush) == 120, "Sgsr2UpscalePush ABI mismatch");

struct Sgsr1HoldPush {
    float   rowU[4];
    float   rowV[4];
    float   rowW[4];
    int32_t subRect[4];
    int32_t sizes[4];
    float   tangents[4];
    float   forwardRoi[4];
    float   invZ0;
    float   invZ1;
    float   sharpness;
    int32_t modeFlags;
};
static_assert(sizeof(Sgsr1HoldPush) == 128, "Sgsr1HoldPush ABI mismatch");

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
static constexpr uint32_t kMaxDepthCache = 16u;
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

static constexpr uint32_t kMaxZcCache    = 16u;

struct ZcTargetEntry {
    uint64_t      imageHandle = 0;
    uint32_t      arrayLayer = 0;
    uint32_t      w = 0;
    uint32_t      h = 0;
    VkFormat      fmt = VK_FORMAT_UNDEFINED;
    VkImageView   view = VK_NULL_HANDLE;
    VkFramebuffer fbo = VK_NULL_HANDLE;
};

struct DepthCacheEntry {
    uint64_t    imageHandle = 0;
    uint32_t    arrayLayer = 0;
    uint32_t    w = 0;
    uint32_t    h = 0;
    VkFormat    fmt = VK_FORMAT_UNDEFINED;
    VkImageView view = VK_NULL_HANDLE;
};

struct EyeGeometry {
    bool          valid = false;
    float         tanL = -1.0f, tanR = 1.0f, tanU = 1.0f, tanD = -1.0f;
    float         R[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    HmdMatrix34_t e2h = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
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
    bool        fxaaOn = true;
    bool        farSmoothOn = false;
    bool        holdOn = false;
    bool        zeroCopyOn = false;
    bool        zeroCopyActive = false;
    bool        loggedZeroCopy = false;
    uint64_t    zeroCopyEyes = 0;
    bool        affinityOn = true;
    bool        affinityApplied = false;
    bool        affinityPinnedSubmit = false;
    uint32_t    affinityScanCount = 0;
    double      lastAffinityScanMs = 0.0;
    int32_t     mainTid = 0;
    int32_t     submitTid = 0;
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
    bool        sgsr2DepthActive = false;
    bool        sgsr2JitterActive = false;
    bool        loggedDepthInfo = false;

    struct HmdVector2 { float v[2]; };

    int32_t     eyeTrackMode = 0;       // 0 = off, 1 = live IVRSystem_026 slot 35, 2 = synthetic override
    float       synthGazeX = 0.0f;      // [-1..1] clip NDC override when eyetrack=2
    float       synthGazeY = 0.0f;
    bool        eyeTrackHwValid = false;
    bool        eyeTrackActive = false;
    int32_t     eyeBlinkHoldFrames = 0;
    HmdVector2  gazeNdc[2] = {{{0.0f, 0.0f}}, {{0.0f, 0.0f}}};
    float       curGazeHeadTanX[2] = {0.0f, 0.0f};
    float       curGazeHeadTanY[2] = {0.0f, 0.0f};
    void*       sys026Obj = nullptr;
    void*       sys026EyeTrackFn = nullptr;
    bool        triedSys026 = false;
    uint64_t    lastGazeWaitSeq = 0;

    void*       coreObj = nullptr;
    void*       origCoreVtbl[kMaxVtblSlots] = {};
    void*       hookCoreVtbl[kMaxVtblSlots] = {};

    void*       sysObj = nullptr;
    int         sysVer = 0;
    void*       origSysVtbl[kMaxVtblSlots] = {};
    void*       hookSysVtbl[kMaxVtblSlots] = {};

    void*       compObj = nullptr;
    int         compVer = 0;
    int         compSubmitSlot = 6;
    void*       origCompVtbl[kMaxVtblSlots] = {};
    void*       hookCompVtbl[kMaxVtblSlots] = {};

    void*       inputObj = nullptr;
    void*       origInputVtbl[kMaxVtblSlots] = {};
    void*       hookInputVtbl[kMaxVtblSlots] = {};
    uint64_t    locoHandles[32] = {};
    uint32_t    locoHandleCount = 0;
    int32_t     locoCooldownFrames = 0;

    struct PoseJitterEntry {
        bool          valid = false;
        HmdMatrix34_t renderPose = {};
        bool          hasGamePose = false;
        HmdMatrix34_t gamePose = {};
        float         jx = 0.0f;
        float         jy = 0.0f;
    };
    EyeGeometry     eyeGeom[2] = {};
    HmdMatrix34_t   lastWaitHmdPose = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    bool            hasWaitHmdPose = false;
    float           appNearZ = 0.07f;
    float           appFarZ = 500.0f;
    uint64_t        sgsr2Submits[2] = {};
    uint32_t        haltonPhaseIdx = 0;
    float           curFrameJx = 0.0f;
    float           curFrameJy = 0.0f;
    bool            curJitterConsumed = true;
    float           jitterSignX = 1.0f;
    float           jitterSignY = 1.0f;
    int             jitterRingOff = 0;
    PoseJitterEntry poseRing[32] = {};
    uint32_t        poseRingNext = 0;
    uint64_t        waitPoseCalls = 0;
    uint64_t        projMatCalls = 0;
    uint64_t        jitExactMatches = 0;
    uint64_t        jitMisses = 0;
    uint64_t        jitHeldWaits = 0;
    bool            loggedJitterStatus = false;
    float           activeJitterX[2] = {};
    float           activeJitterY[2] = {};

    // Per-eye temporal state for SGSR v2
    bool          prevEyeValid[2] = {};
    float         prevEyeToWorld[2][12] = {};
    float         prevTanX0[2] = {}, prevTanX1[2] = {}, prevTanY0[2] = {}, prevTanY1[2] = {};
    uint32_t      histParity[2] = {};
    uint32_t      holdQuietFrames = 0;
    int32_t       holdRecoveryStage = 0;

    // Vulkan pipeline & ring-buffered output resources
    VkDispatch            vk = {};
    VkDevice              vkDevice = VK_NULL_HANDLE;
    VkPhysicalDevice      vkPhys = VK_NULL_HANDLE;
    uint32_t              queueFamily = 0;
    VkFormat              outAppFmt = VK_FORMAT_UNDEFINED;
    VkFormat              sampleUnormFmt = VK_FORMAT_UNDEFINED;
    bool                  isSrgb = false;
    uint32_t              inW = 0, inH = 0;
    uint32_t              inSamples = 1;
    uint32_t              outW = 0, outH = 0;
    uint32_t              submittedW = 0, submittedH = 0;

    VkSampler             linearSampler = VK_NULL_HANDLE;
    VkSampler             nearestSampler = VK_NULL_HANDLE;
    VkShaderModule        modVert = VK_NULL_HANDLE;
    VkShaderModule        modFrag = VK_NULL_HANDLE;
    VkShaderModule        modSgsr1Hold = VK_NULL_HANDLE;
    VkShaderModule        modSgsr2Conv = VK_NULL_HANDLE;
    VkShaderModule        modSgsr2Up = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslGfx = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslSgsr2Conv = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslSgsr2Up = VK_NULL_HANDLE;
    VkPipelineLayout      plGfx = VK_NULL_HANDLE;
    VkPipelineLayout      plSgsr1Hold = VK_NULL_HANDLE;
    VkPipelineLayout      plSgsr2Conv = VK_NULL_HANDLE;
    VkPipelineLayout      plSgsr2Up = VK_NULL_HANDLE;
    VkRenderPass          renderPass = VK_NULL_HANDLE;
    VkRenderPass          zcRenderPass = VK_NULL_HANDLE;
    VkRenderPass          rpSgsr2Conv = VK_NULL_HANDLE;
    VkRenderPass          rpSgsr2Up = VK_NULL_HANDLE;
    VkPipeline            pipeline = VK_NULL_HANDLE;
    VkPipeline            pipeSgsr1Hold = VK_NULL_HANDLE;
    VkPipeline            pipeSgsr2Conv = VK_NULL_HANDLE;
    VkPipeline            pipeSgsr2Up = VK_NULL_HANDLE;
    VkDescriptorPool      descPool = VK_NULL_HANDLE;
    VkCommandPool         cmdPool = VK_NULL_HANDLE;

    VkImage               outImgs[2][kRing] = {};
    VkDeviceMemory        outMems[2][kRing] = {};
    VkImageView           outViews[2][kRing] = {};
    VkFramebuffer         outFbos[2][kRing] = {};
    VkFramebuffer         outFbosSgsr2[2][kRing][2] = {};
    VkCommandBuffer       cmdBufs[2][kRing] = {};
    VkFence               fences[2][kRing] = {};
    VkDescriptorSet       dsSgsr2Conv[2][kRing] = {};
    VkDescriptorSet       dsSgsr2Up[2][kRing] = {};
    uint32_t              eyeRingIdx[2] = {};

    // SGSR v2 ping-pong display-res history + render-res MotionDepthClip targets
    VkImage               histImgs[2][2] = {};
    VkDeviceMemory        histMems[2][2] = {};
    VkImageView           histViews[2][2] = {};
    VkImage               mdaImgs[2] = {};
    VkDeviceMemory        mdaMems[2] = {};
    VkImageView           mdaViews[2] = {};
    VkFramebuffer         mdaFbos[2] = {};
    uint32_t              mdaW[2] = {};
    uint32_t              mdaH[2] = {};

    // Optional per-eye 1x MSAA resolve target when game submits m_nSampleCount > 1
    VkImage               msaaResImg[2] = {};
    VkDeviceMemory        msaaResMem[2] = {};
    VkImageView           msaaResView[2] = {};
    VkDescriptorSet       msaaResDs[2] = {};
    uint32_t              msaaW[2] = {};
    uint32_t              msaaH[2] = {};

    SrcCacheEntry         srcCache[kMaxSrcCache] = {};
    uint32_t              srcCacheNext = 0;
    DepthCacheEntry       depthCache[kMaxDepthCache] = {};
    uint32_t              depthCacheNext = 0;
    ZcTargetEntry         zcCache[kMaxZcCache] = {};
    uint32_t              zcCacheNext = 0;
    uint64_t              lastEyeZcImg[2] = {0, 0};
    bool                  zcIsStereoArray = false;
    uint32_t              zcWarmupFrames = 4;
    bool                  internalOutReady = false;
};

static OpenVrState gSt = {};
static SfVrSharedGazeState gSharedGaze = {
    kSfVrSharedGazeMagic, 0u, {0.5f, 0.5f}, {0.5f, 0.5f}, 0.30f, 0u, 0u, {0u, 0u}
};

__attribute__((constructor))
static void initSharedGazeEnv() {
    char addrBuf[32] = {};
    snprintf(addrBuf, sizeof(addrBuf), "0x%llx",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&gSharedGaze)));
    setenv("SF_VR_GAZE_ADDR", addrBuf, 1);
}

static void parseMode(const char* val) {
    if (strncmp(val, "off", 3) == 0)               gSt.dispMode = DISP_OFF;
    else if (strncmp(val, "passthru", 8) == 0)     gSt.dispMode = DISP_PASSTHRU;
    else if (strncmp(val, "sgsr2_split", 11) == 0) gSt.dispMode = DISP_SGSR2_SPLIT;
    else if (strncmp(val, "sgsr2", 5) == 0)        gSt.dispMode = DISP_SGSR2;
    else if (strncmp(val, "sgsr1_split", 11) == 0) gSt.dispMode = DISP_SGSR1_SPLIT;
    else if (strncmp(val, "sgsr1", 5) == 0)        gSt.dispMode = DISP_SGSR1;
    else if (strncmp(val, "fgpu_split", 10) == 0)  gSt.dispMode = DISP_FGPU_SPLIT;
    else if (strncmp(val, "fgpu", 4) == 0)         gSt.dispMode = DISP_FGPU;
    else if (strncmp(val, "bilinear", 8) == 0)     gSt.dispMode = DISP_BILINEAR;
    else if (strncmp(val, "nearest", 7) == 0)      gSt.dispMode = DISP_NEAREST;
    else if (strncmp(val, "gpu", 3) == 0)          gSt.dispMode = DISP_GPU;
    else if (strncmp(val, "split", 5) == 0)        gSt.dispMode = DISP_SGSR1_SPLIT;
    else if (strncmp(val, "npu", 3) == 0)          gSt.dispMode = DISP_SGSR1;
}

static void parseCompare(const char* val) {
    if (strncmp(val, "fgpu", 4) == 0)         gSt.compareMode = COMPARE_FGPU;
    else if (strncmp(val, "bilinear", 8) == 0) gSt.compareMode = COMPARE_BILINEAR;
    else if (strncmp(val, "catmull", 7) == 0)  gSt.compareMode = COMPARE_CATMULL;
    else                                       gSt.compareMode = COMPARE_NEAREST;
}

static const char* modeLabel() {
    switch (gSt.dispMode) {
        case DISP_OFF:         return "off";
        case DISP_PASSTHRU:    return "passthru";
        case DISP_SGSR2_SPLIT: return "sgsr2_split";
        case DISP_SGSR2:       return "sgsr2";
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
    if (const char* ea = getenv("SF_VR_AFFINITY"); ea && ea[0]) {
        gSt.affinityOn = (atoi(ea) != 0);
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
                    } else if (strncmp(p, "fxaa=", 5) == 0) {
                        gSt.fxaaOn = (atoi(p + 5) != 0);
                    } else if (strncmp(p, "farsmooth=", 10) == 0) {
                        gSt.farSmoothOn = (atoi(p + 10) != 0);
                    } else if (strncmp(p, "hold=", 5) == 0) {
                        gSt.holdOn = (atoi(p + 5) != 0);
                    } else if (strncmp(p, "zerocopy=", 9) == 0) {
                        gSt.zeroCopyOn = (atoi(p + 9) != 0);
                    } else if (strncmp(p, "affinity=", 9) == 0) {
                        gSt.affinityOn = (atoi(p + 9) != 0);
                    } else if (strncmp(p, "eyetrack=", 9) == 0) {
                        int et = atoi(p + 9);
                        gSt.eyeTrackMode = (et < 0) ? 0 : ((et > 2) ? 2 : et);
                    } else if (strncmp(p, "gaze_x=", 7) == 0) {
                        float gx = parseFloatSimple(p + 7);
                        if (gx >= -1.0f && gx <= 1.0f) gSt.synthGazeX = gx;
                    } else if (strncmp(p, "gaze_y=", 7) == 0) {
                        float gy = parseFloatSimple(p + 7);
                        if (gy >= -1.0f && gy <= 1.0f) gSt.synthGazeY = gy;
                    } else if (strncmp(p, "sharpness=", 10) == 0) {
                        float sh = parseFloatSimple(p + 10);
                        if (sh >= 0.0f && sh <= 1.5f) gSt.sharpness = sh;
                    } else if (strncmp(p, "jitter_sx=", 10) == 0) {
                        gSt.jitterSignX = static_cast<float>(atoi(p + 10));
                    } else if (strncmp(p, "jitter_sy=", 10) == 0) {
                        gSt.jitterSignY = static_cast<float>(atoi(p + 10));
                    } else if (strncmp(p, "jitter_ring_off=", 16) == 0) {
                        gSt.jitterRingOff = atoi(p + 16);
                    }
                    p = (*end) ? (end + 1) : end;
                }
            }
        }
    }
    if (const char* envZc = getenv("SF_VR_ZEROCOPY"); envZc && envZc[0]) {
        gSt.zeroCopyOn = (atoi(envZc) != 0);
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
    int prevDispMode = gSt.dispMode;
    float prevSx = gSt.jitterSignX, prevSy = gSt.jitterSignY;
    int prevOff = gSt.jitterRingOff;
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
        } else if (strncmp(p, "fxaa=", 5) == 0) {
            gSt.fxaaOn = (atoi(p + 5) != 0);
        } else if (strncmp(p, "farsmooth=", 10) == 0) {
            gSt.farSmoothOn = (atoi(p + 10) != 0);
        } else if (strncmp(p, "hold=", 5) == 0) {
            gSt.holdOn = (atoi(p + 5) != 0);
        } else if (strncmp(p, "zerocopy=", 9) == 0) {
            bool wantZc = (atoi(p + 9) != 0);
            if (wantZc != gSt.zeroCopyOn) {
                gSt.zeroCopyOn = wantZc;
                gSt.loggedZeroCopy = false;
                if (wantZc) gSt.zcWarmupFrames = 4;
            }
        } else if (strncmp(p, "affinity=", 9) == 0) {
            bool want = (atoi(p + 9) != 0);
            if (want != gSt.affinityOn) {
                gSt.affinityOn = want;
                if (want) {
                    gSt.affinityApplied = false;
                    gSt.affinityPinnedSubmit = false;
                    gSt.affinityScanCount = 0;
                }
            }
        } else if (strncmp(p, "eyetrack=", 9) == 0) {
            int et = atoi(p + 9);
            et = (et < 0) ? 0 : ((et > 2) ? 2 : et);
            if (et != gSt.eyeTrackMode) {
                gSt.eyeTrackMode = et;
                gSt.lastGazeWaitSeq = ~0ull;
            }
        } else if (strncmp(p, "gaze_x=", 7) == 0) {
            float gx = parseFloatSimple(p + 7);
            if (gx >= -1.0f && gx <= 1.0f) gSt.synthGazeX = gx;
        } else if (strncmp(p, "gaze_y=", 7) == 0) {
            float gy = parseFloatSimple(p + 7);
            if (gy >= -1.0f && gy <= 1.0f) gSt.synthGazeY = gy;
        } else if (strncmp(p, "sharpness=", 10) == 0) {
            float sh = parseFloatSimple(p + 10);
            if (sh >= 0.0f && sh <= 1.5f) gSt.sharpness = sh;
        } else if (strncmp(p, "jitter_sx=", 10) == 0) {
            gSt.jitterSignX = static_cast<float>(atoi(p + 10));
        } else if (strncmp(p, "jitter_sy=", 10) == 0) {
            gSt.jitterSignY = static_cast<float>(atoi(p + 10));
        } else if (strncmp(p, "jitter_ring_off=", 16) == 0) {
            gSt.jitterRingOff = atoi(p + 16);
        }
        p = (*end) ? (end + 1) : end;
    }
    if (gSt.dispMode != prevDispMode || gSt.jitterSignX != prevSx || gSt.jitterSignY != prevSy || gSt.jitterRingOff != prevOff) {
        gSt.loggedJitterStatus = false;
        gSt.prevEyeValid[0] = false;
        gSt.prevEyeValid[1] = false;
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
    char out[1024] = {};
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
        "  \"sgsr2_depth\": %s,\n"
        "  \"sgsr2_jitter\": %s,\n"
        "  \"eyetrack_mode\": %d,\n"
        "  \"eyetrack_active\": %s,\n"
        "  \"eyetrack_hw\": %s,\n"
        "  \"zerocopy_on\": %s,\n"
        "  \"zerocopy_active\": %s,\n"
        "  \"zerocopy_eyes\": %llu,\n"
        "  \"jit_exact\": %llu,\n"
        "  \"jit_miss\": %llu,\n"
        "  \"jit_held\": %llu,\n"
        "  \"render_scale\": %.4f,\n"
        "  \"app_eye\": [%u, %u],\n"
        "  \"compositor_eye\": [%u, %u],\n"
        "  \"msaa\": %u,\n"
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
        gSt.sgsr2DepthActive ? "true" : "false",
        gSt.sgsr2JitterActive ? "true" : "false",
        static_cast<int>(gSt.eyeTrackMode),
        gSt.eyeTrackActive ? "true" : "false",
        gSt.eyeTrackHwValid ? "true" : "false",
        gSt.zeroCopyOn ? "true" : "false",
        gSt.zeroCopyActive ? "true" : "false",
        static_cast<unsigned long long>(gSt.zeroCopyEyes),
        static_cast<unsigned long long>(gSt.jitExactMatches),
        static_cast<unsigned long long>(gSt.jitMisses),
        static_cast<unsigned long long>(gSt.jitHeldWaits),
        (gSt.submittedW > 0) ? (static_cast<double>(gSt.inW) / static_cast<double>(gSt.submittedW)) : 0.5,
        gSt.inW, gSt.inH,
        gSt.submittedW, gSt.submittedH,
        gSt.inSamples,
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

static bool classifyDepthVkFmt(uint32_t rawFmt, VkFormat& depthFmt, VkImageAspectFlags& barrierAspect) {
    VkFormat fmt = static_cast<VkFormat>(rawFmt);
    depthFmt = fmt;
    switch (fmt) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
            barrierAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            return true;
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            barrierAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            return true;
        default:
            return false;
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
    for (uint32_t i = 0; i < kMaxDepthCache; i++) {
        if (gSt.depthCache[i].view) v.DestroyImageView(gSt.vkDevice, gSt.depthCache[i].view, nullptr);
        gSt.depthCache[i] = DepthCacheEntry{};
    }
    for (uint32_t i = 0; i < kMaxZcCache; i++) {
        if (gSt.zcCache[i].fbo)  v.DestroyFramebuffer(gSt.vkDevice, gSt.zcCache[i].fbo, nullptr);
        if (gSt.zcCache[i].view) v.DestroyImageView(gSt.vkDevice, gSt.zcCache[i].view, nullptr);
        gSt.zcCache[i] = ZcTargetEntry{};
    }
    gSt.lastEyeZcImg[0] = gSt.lastEyeZcImg[1] = 0;
    gSt.zcIsStereoArray = false;
    gSt.zcWarmupFrames = 4;
    gSt.internalOutReady = false;
    for (int e = 0; e < 2; e++) {
        if (gSt.msaaResView[e]) v.DestroyImageView(gSt.vkDevice, gSt.msaaResView[e], nullptr);
        if (gSt.msaaResImg[e])  v.DestroyImage(gSt.vkDevice, gSt.msaaResImg[e], nullptr);
        if (gSt.msaaResMem[e])  v.FreeMemory(gSt.vkDevice, gSt.msaaResMem[e], nullptr);
        gSt.msaaResView[e] = VK_NULL_HANDLE;
        gSt.msaaResImg[e]  = VK_NULL_HANDLE;
        gSt.msaaResMem[e]  = VK_NULL_HANDLE;
        gSt.msaaResDs[e]   = VK_NULL_HANDLE;
        gSt.msaaW[e] = gSt.msaaH[e] = 0;

        if (gSt.mdaFbos[e])  v.DestroyFramebuffer(gSt.vkDevice, gSt.mdaFbos[e], nullptr);
        if (gSt.mdaViews[e]) v.DestroyImageView(gSt.vkDevice, gSt.mdaViews[e], nullptr);
        if (gSt.mdaImgs[e])  v.DestroyImage(gSt.vkDevice, gSt.mdaImgs[e], nullptr);
        if (gSt.mdaMems[e])  v.FreeMemory(gSt.vkDevice, gSt.mdaMems[e], nullptr);
        gSt.mdaFbos[e]  = VK_NULL_HANDLE;
        gSt.mdaViews[e] = VK_NULL_HANDLE;
        gSt.mdaImgs[e]  = VK_NULL_HANDLE;
        gSt.mdaMems[e]  = VK_NULL_HANDLE;
        gSt.mdaW[e] = gSt.mdaH[e] = 0;
        gSt.prevEyeValid[e] = false;

        for (uint32_t s = 0; s < kRing; s++) {
            for (int h = 0; h < 2; h++) {
                if (gSt.outFbosSgsr2[e][s][h]) v.DestroyFramebuffer(gSt.vkDevice, gSt.outFbosSgsr2[e][s][h], nullptr);
                gSt.outFbosSgsr2[e][s][h] = VK_NULL_HANDLE;
            }
            if (gSt.outFbos[e][s])  v.DestroyFramebuffer(gSt.vkDevice, gSt.outFbos[e][s], nullptr);
            if (gSt.outViews[e][s]) v.DestroyImageView(gSt.vkDevice, gSt.outViews[e][s], nullptr);
            if (gSt.outImgs[e][s])  v.DestroyImage(gSt.vkDevice, gSt.outImgs[e][s], nullptr);
            if (gSt.outMems[e][s])  v.FreeMemory(gSt.vkDevice, gSt.outMems[e][s], nullptr);
            if (gSt.fences[e][s])   v.DestroyFence(gSt.vkDevice, gSt.fences[e][s], nullptr);
            gSt.outFbos[e][s]      = VK_NULL_HANDLE;
            gSt.outViews[e][s]     = VK_NULL_HANDLE;
            gSt.outImgs[e][s]      = VK_NULL_HANDLE;
            gSt.outMems[e][s]      = VK_NULL_HANDLE;
            gSt.fences[e][s]       = VK_NULL_HANDLE;
            gSt.cmdBufs[e][s]      = VK_NULL_HANDLE;
            gSt.dsSgsr2Conv[e][s]  = VK_NULL_HANDLE;
            gSt.dsSgsr2Up[e][s]    = VK_NULL_HANDLE;
        }
        for (int h = 0; h < 2; h++) {
            if (gSt.histViews[e][h]) v.DestroyImageView(gSt.vkDevice, gSt.histViews[e][h], nullptr);
            if (gSt.histImgs[e][h])  v.DestroyImage(gSt.vkDevice, gSt.histImgs[e][h], nullptr);
            if (gSt.histMems[e][h])  v.FreeMemory(gSt.vkDevice, gSt.histMems[e][h], nullptr);
            gSt.histViews[e][h] = VK_NULL_HANDLE;
            gSt.histImgs[e][h]  = VK_NULL_HANDLE;
            gSt.histMems[e][h]  = VK_NULL_HANDLE;
        }
    }
    if (gSt.cmdPool)        v.DestroyCommandPool(gSt.vkDevice, gSt.cmdPool, nullptr);
    if (gSt.descPool)       v.DestroyDescriptorPool(gSt.vkDevice, gSt.descPool, nullptr);
    if (gSt.pipeSgsr2Up)    v.DestroyPipeline(gSt.vkDevice, gSt.pipeSgsr2Up, nullptr);
    if (gSt.pipeSgsr2Conv)  v.DestroyPipeline(gSt.vkDevice, gSt.pipeSgsr2Conv, nullptr);
    if (gSt.pipeSgsr1Hold)  v.DestroyPipeline(gSt.vkDevice, gSt.pipeSgsr1Hold, nullptr);
    if (gSt.pipeline)       v.DestroyPipeline(gSt.vkDevice, gSt.pipeline, nullptr);
    if (gSt.rpSgsr2Up)      v.DestroyRenderPass(gSt.vkDevice, gSt.rpSgsr2Up, nullptr);
    if (gSt.rpSgsr2Conv)    v.DestroyRenderPass(gSt.vkDevice, gSt.rpSgsr2Conv, nullptr);
    if (gSt.zcRenderPass)   v.DestroyRenderPass(gSt.vkDevice, gSt.zcRenderPass, nullptr);
    if (gSt.renderPass)     v.DestroyRenderPass(gSt.vkDevice, gSt.renderPass, nullptr);
    if (gSt.plSgsr2Up)      v.DestroyPipelineLayout(gSt.vkDevice, gSt.plSgsr2Up, nullptr);
    if (gSt.plSgsr2Conv)    v.DestroyPipelineLayout(gSt.vkDevice, gSt.plSgsr2Conv, nullptr);
    if (gSt.plSgsr1Hold)    v.DestroyPipelineLayout(gSt.vkDevice, gSt.plSgsr1Hold, nullptr);
    if (gSt.plGfx)          v.DestroyPipelineLayout(gSt.vkDevice, gSt.plGfx, nullptr);
    if (gSt.dslSgsr2Up)     v.DestroyDescriptorSetLayout(gSt.vkDevice, gSt.dslSgsr2Up, nullptr);
    if (gSt.dslSgsr2Conv)   v.DestroyDescriptorSetLayout(gSt.vkDevice, gSt.dslSgsr2Conv, nullptr);
    if (gSt.dslGfx)         v.DestroyDescriptorSetLayout(gSt.vkDevice, gSt.dslGfx, nullptr);
    if (gSt.modSgsr2Up)     v.DestroyShaderModule(gSt.vkDevice, gSt.modSgsr2Up, nullptr);
    if (gSt.modSgsr2Conv)   v.DestroyShaderModule(gSt.vkDevice, gSt.modSgsr2Conv, nullptr);
    if (gSt.modSgsr1Hold)   v.DestroyShaderModule(gSt.vkDevice, gSt.modSgsr1Hold, nullptr);
    if (gSt.modVert)        v.DestroyShaderModule(gSt.vkDevice, gSt.modVert, nullptr);
    if (gSt.modFrag)        v.DestroyShaderModule(gSt.vkDevice, gSt.modFrag, nullptr);
    if (gSt.nearestSampler) v.DestroySampler(gSt.vkDevice, gSt.nearestSampler, nullptr);
    if (gSt.linearSampler)  v.DestroySampler(gSt.vkDevice, gSt.linearSampler, nullptr);

    gSt.cmdPool = VK_NULL_HANDLE;
    gSt.descPool = VK_NULL_HANDLE;
    gSt.pipeSgsr2Up = gSt.pipeSgsr2Conv = gSt.pipeSgsr1Hold = gSt.pipeline = VK_NULL_HANDLE;
    gSt.rpSgsr2Up = gSt.rpSgsr2Conv = gSt.zcRenderPass = gSt.renderPass = VK_NULL_HANDLE;
    gSt.plSgsr2Up = gSt.plSgsr2Conv = gSt.plSgsr1Hold = gSt.plGfx = VK_NULL_HANDLE;
    gSt.dslSgsr2Up = gSt.dslSgsr2Conv = gSt.dslGfx = VK_NULL_HANDLE;
    gSt.modSgsr2Up = gSt.modSgsr2Conv = gSt.modSgsr1Hold = gSt.modVert = gSt.modFrag = VK_NULL_HANDLE;
    gSt.nearestSampler = gSt.linearSampler = VK_NULL_HANDLE;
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

    sampCi.magFilter = VK_FILTER_NEAREST;
    sampCi.minFilter = VK_FILTER_NEAREST;
    if (v.CreateSampler(gSt.vkDevice, &sampCi, nullptr, &gSt.nearestSampler) != VK_SUCCESS) return false;

    VkShaderModuleCreateInfo smV  = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kUpscaleVertSpv),  kUpscaleVertSpv};
    VkShaderModuleCreateInfo smF  = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kUpscaleFragSpv),  kUpscaleFragSpv};
    VkShaderModuleCreateInfo smH1 = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kSgsr1HoldSpv),    kSgsr1HoldSpv};
    VkShaderModuleCreateInfo smC2 = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kSgsr2ConvertSpv), kSgsr2ConvertSpv};
    VkShaderModuleCreateInfo smU2 = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kSgsr2UpscaleSpv), kSgsr2UpscaleSpv};
    if (v.CreateShaderModule(gSt.vkDevice, &smV,  nullptr, &gSt.modVert)      != VK_SUCCESS ||
        v.CreateShaderModule(gSt.vkDevice, &smF,  nullptr, &gSt.modFrag)      != VK_SUCCESS ||
        v.CreateShaderModule(gSt.vkDevice, &smH1, nullptr, &gSt.modSgsr1Hold) != VK_SUCCESS ||
        v.CreateShaderModule(gSt.vkDevice, &smC2, nullptr, &gSt.modSgsr2Conv) != VK_SUCCESS ||
        v.CreateShaderModule(gSt.vkDevice, &smU2, nullptr, &gSt.modSgsr2Up)   != VK_SUCCESS) return false;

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

    // Zero-Copy GetSubmitTexture RenderPass: CVRSharedVulkanTexture expects VK_IMAGE_LAYOUT_GENERAL (1)
    // (Vulkan §8.2: attachment initialLayout/finalLayout differences remain 100% pipeline-compatible!)
    VkAttachmentDescription attZc = att;
    attZc.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkSubpassDependency depsZc[2] = {deps[0], deps[1]};
    depsZc[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    depsZc[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    depsZc[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo rpZcCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &attZc, 1, &sub, 2, depsZc};
    if (v.CreateRenderPass(gSt.vkDevice, &rpZcCi, nullptr, &gSt.zcRenderPass) != VK_SUCCESS) return false;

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

    // --- SGSR v2 (2-pass-fs) layouts, render passes & pipelines ---
    if (v.CreateDescriptorSetLayout(gSt.vkDevice, &dslCi, nullptr, &gSt.dslSgsr2Conv) != VK_SUCCESS) return false;
    VkPushConstantRange pcrC2 = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Sgsr2ConvertPush)};
    VkPipelineLayoutCreateInfo plC2Ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &gSt.dslSgsr2Conv, 1, &pcrC2};
    if (v.CreatePipelineLayout(gSt.vkDevice, &plC2Ci, nullptr, &gSt.plSgsr2Conv) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding bUp[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslUpCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, bUp};
    if (v.CreateDescriptorSetLayout(gSt.vkDevice, &dslUpCi, nullptr, &gSt.dslSgsr2Up) != VK_SUCCESS) return false;
    VkPushConstantRange pcrU2 = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Sgsr2UpscalePush)};
    VkPipelineLayoutCreateInfo plU2Ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &gSt.dslSgsr2Up, 1, &pcrU2};
    if (v.CreatePipelineLayout(gSt.vkDevice, &plU2Ci, nullptr, &gSt.plSgsr2Up) != VK_SUCCESS) return false;

    VkPushConstantRange pcrHold = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Sgsr1HoldPush)};
    VkPipelineLayoutCreateInfo plHoldCi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &gSt.dslSgsr2Up, 1, &pcrHold};
    if (v.CreatePipelineLayout(gSt.vkDevice, &plHoldCi, nullptr, &gSt.plSgsr1Hold) != VK_SUCCESS) return false;

    // Pass 1 RenderPass: RGBA16F MotionDepthClip -> SHADER_READ_ONLY_OPTIMAL
    VkAttachmentDescription attConv = att;
    attConv.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    attConv.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkSubpassDependency depsConv[2] = {deps[0], deps[1]};
    depsConv[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    depsConv[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    VkRenderPassCreateInfo rpConvCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &attConv, 1, &sub, 2, depsConv};
    if (v.CreateRenderPass(gSt.vkDevice, &rpConvCi, nullptr, &gSt.rpSgsr2Conv) != VK_SUCCESS) return false;

    // Pass 2 uses the single-attachment gSt.renderPass (4 B/px full Adreno GMEM tiles, reusing outImgs[prevSlot] as history!)
    stages[1].module = gSt.modSgsr2Conv;
    gpCi.layout = gSt.plSgsr2Conv;
    gpCi.renderPass = gSt.rpSgsr2Conv;
    if (v.CreateGraphicsPipelines(gSt.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &gSt.pipeSgsr2Conv) != VK_SUCCESS) return false;

    stages[1].module = gSt.modSgsr2Up;
    gpCi.layout = gSt.plSgsr2Up;
    gpCi.renderPass = gSt.renderPass;
    if (v.CreateGraphicsPipelines(gSt.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &gSt.pipeSgsr2Up) != VK_SUCCESS) return false;

    stages[1].module = gSt.modSgsr1Hold;
    gpCi.layout = gSt.plSgsr1Hold;
    gpCi.renderPass = gSt.renderPass;
    if (v.CreateGraphicsPipelines(gSt.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &gSt.pipeSgsr1Hold) != VK_SUCCESS) return false;

    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 384};
    VkDescriptorPoolCreateInfo dpCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 256, 1, &ps};
    if (v.CreateDescriptorPool(gSt.vkDevice, &dpCi, nullptr, &gSt.descPool) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo cpCi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, gSt.queueFamily};
    if (v.CreateCommandPool(gSt.vkDevice, &cpCi, nullptr, &gSt.cmdPool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbAi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, gSt.cmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkFenceCreateInfo fenceCi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};

    for (int e = 0; e < 2; e++) {
        gSt.prevEyeValid[e] = false;
        gSt.histParity[e] = 0;

        for (uint32_t s = 0; s < kRing; s++) {
            VkDescriptorSetAllocateInfo dsConvAi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, gSt.descPool, 1, &gSt.dslSgsr2Conv};
            VkDescriptorSetAllocateInfo dsUpAi   = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, gSt.descPool, 1, &gSt.dslSgsr2Up};
            if (v.AllocateDescriptorSets(gSt.vkDevice, &dsConvAi, &gSt.dsSgsr2Conv[e][s]) != VK_SUCCESS ||
                v.AllocateDescriptorSets(gSt.vkDevice, &dsUpAi,   &gSt.dsSgsr2Up[e][s])   != VK_SUCCESS) return false;

            if (v.AllocateCommandBuffers(gSt.vkDevice, &cbAi, &gSt.cmdBufs[e][s]) != VK_SUCCESS) return false;
            if (v.CreateFence(gSt.vkDevice, &fenceCi, nullptr, &gSt.fences[e][s]) != VK_SUCCESS) return false;
        }
    }
    logMsg("Initialized OpenVR zero-copy SGSRv1 + SGSRv2 pipelines: -> %ux%u fmt=%d", outW, outH, static_cast<int>(appFmt));
    return true;
}

static bool ensureInternalOutImages() {
    if (gSt.internalOutReady) return true;
    auto& v = gSt.vk;
    for (int e = 0; e < 2; e++) {
        for (uint32_t s = 0; s < kRing; s++) {
            VkImageCreateInfo imCi = {};
            imCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            imCi.imageType = VK_IMAGE_TYPE_2D;
            imCi.format = gSt.outAppFmt;
            imCi.extent = {gSt.outW, gSt.outH, 1};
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
            ivCi.format = gSt.outAppFmt;
            ivCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (v.CreateImageView(gSt.vkDevice, &ivCi, nullptr, &gSt.outViews[e][s]) != VK_SUCCESS) return false;

            VkFramebufferCreateInfo fbCi = {
                VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0,
                gSt.renderPass, 1, &gSt.outViews[e][s], gSt.outW, gSt.outH, 1
            };
            if (v.CreateFramebuffer(gSt.vkDevice, &fbCi, nullptr, &gSt.outFbos[e][s]) != VK_SUCCESS) return false;
        }
    }
    gSt.internalOutReady = true;
    logMsg("Allocated internal %ux%u ring output images (8x)", gSt.outW, gSt.outH);
    return true;
}

static bool getOrCreateZcTarget(uint64_t imgHandle, uint32_t arrayLayer, uint32_t w, uint32_t h, VkFormat fmt, VkFramebuffer& outFbo) {
    outFbo = VK_NULL_HANDLE;
    if (imgHandle == 0 || gSt.zcRenderPass == VK_NULL_HANDLE) return false;
    auto& v = gSt.vk;
    for (uint32_t i = 0; i < kMaxZcCache; i++) {
        const auto& c = gSt.zcCache[i];
        if (c.imageHandle == imgHandle && c.arrayLayer == arrayLayer &&
            c.w == w && c.h == h && c.fmt == fmt && c.fbo != VK_NULL_HANDLE) {
            outFbo = c.fbo;
            return true;
        }
    }

    uint32_t idx = gSt.zcCacheNext % kMaxZcCache;
    gSt.zcCacheNext++;
    if (gSt.zcCache[idx].fbo || gSt.zcCache[idx].view) {
        v.DeviceWaitIdle(gSt.vkDevice);
        if (gSt.zcCache[idx].fbo)  v.DestroyFramebuffer(gSt.vkDevice, gSt.zcCache[idx].fbo, nullptr);
        if (gSt.zcCache[idx].view) v.DestroyImageView(gSt.vkDevice, gSt.zcCache[idx].view, nullptr);
        gSt.zcCache[idx] = ZcTargetEntry{};
    }

    VkImageView view = VK_NULL_HANDLE;
    VkImageViewCreateInfo ivCi = {};
    ivCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivCi.image = reinterpret_cast<VkImage>(imgHandle);
    ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivCi.format = fmt;
    ivCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
    if (v.CreateImageView(gSt.vkDevice, &ivCi, nullptr, &view) != VK_SUCCESS) return false;

    VkFramebuffer fbo = VK_NULL_HANDLE;
    VkFramebufferCreateInfo fbCi = {
        VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0,
        gSt.zcRenderPass, 1, &view, w, h, 1
    };
    if (v.CreateFramebuffer(gSt.vkDevice, &fbCi, nullptr, &fbo) != VK_SUCCESS) {
        v.DestroyImageView(gSt.vkDevice, view, nullptr);
        return false;
    }

    gSt.zcCache[idx] = {imgHandle, arrayLayer, w, h, fmt, view, fbo};
    outFbo = fbo;
    return true;
}

static VkDescriptorSet getOrCreateSrcDescriptor(uint64_t imgHandle, uint32_t arrayLayer, uint32_t w, uint32_t h, VkImageView* outView) {
    auto& v = gSt.vk;
    for (uint32_t i = 0; i < kMaxSrcCache; i++) {
        const auto& c = gSt.srcCache[i];
        if (c.imageHandle == imgHandle && c.arrayLayer == arrayLayer && c.w == w && c.h == h && c.ds != VK_NULL_HANDLE) {
            if (outView) *outView = c.view;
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
    if (outView) *outView = view;
    return ds;
}

static VkImageView getOrCreateDepthView(uint64_t imgHandle, uint32_t arrayLayer, uint32_t w, uint32_t h, VkFormat depthFmt) {
    auto& v = gSt.vk;
    for (uint32_t i = 0; i < kMaxDepthCache; i++) {
        const auto& c = gSt.depthCache[i];
        if (c.imageHandle == imgHandle && c.arrayLayer == arrayLayer && c.w == w && c.h == h &&
            c.fmt == depthFmt && c.view != VK_NULL_HANDLE) {
            return c.view;
        }
    }
    uint32_t idx = gSt.depthCacheNext % kMaxDepthCache;
    gSt.depthCacheNext++;
    if (gSt.depthCache[idx].view) {
        v.DeviceWaitIdle(gSt.vkDevice);
        v.DestroyImageView(gSt.vkDevice, gSt.depthCache[idx].view, nullptr);
        gSt.depthCache[idx].view = VK_NULL_HANDLE;
    }

    VkImageView view = VK_NULL_HANDLE;
    VkImageViewCreateInfo ivCi = {};
    ivCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivCi.image = reinterpret_cast<VkImage>(imgHandle);
    ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivCi.format = depthFmt;
    ivCi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, arrayLayer, 1};
    if (v.CreateImageView(gSt.vkDevice, &ivCi, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;

    gSt.depthCache[idx] = {imgHandle, arrayLayer, w, h, depthFmt, view};
    return view;
}

static bool ensureSgsr2MdaTarget(int eye, uint32_t w, uint32_t h) {
    if (gSt.mdaImgs[eye] != VK_NULL_HANDLE && gSt.mdaW[eye] == w && gSt.mdaH[eye] == h) return true;
    auto& v = gSt.vk;
    if (gSt.mdaImgs[eye]) {
        v.DeviceWaitIdle(gSt.vkDevice);
        if (gSt.mdaFbos[eye])  v.DestroyFramebuffer(gSt.vkDevice, gSt.mdaFbos[eye], nullptr);
        if (gSt.mdaViews[eye]) v.DestroyImageView(gSt.vkDevice, gSt.mdaViews[eye], nullptr);
        v.DestroyImage(gSt.vkDevice, gSt.mdaImgs[eye], nullptr);
        v.FreeMemory(gSt.vkDevice, gSt.mdaMems[eye], nullptr);
        gSt.mdaFbos[eye] = VK_NULL_HANDLE;
        gSt.mdaViews[eye] = VK_NULL_HANDLE;
        gSt.mdaImgs[eye] = VK_NULL_HANDLE;
        gSt.mdaMems[eye] = VK_NULL_HANDLE;
    }
    VkImageCreateInfo imCi = {};
    imCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imCi.imageType = VK_IMAGE_TYPE_2D;
    imCi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    imCi.extent = {w, h, 1};
    imCi.mipLevels = 1;
    imCi.arrayLayers = 1;
    imCi.samples = VK_SAMPLE_COUNT_1_BIT;
    imCi.tiling = VK_IMAGE_TILING_OPTIMAL;
    imCi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (v.CreateImage(gSt.vkDevice, &imCi, nullptr, &gSt.mdaImgs[eye]) != VK_SUCCESS) return false;

    VkMemoryRequirements mreq = {};
    v.GetImageMemoryRequirements(gSt.vkDevice, gSt.mdaImgs[eye], &mreq);
    uint32_t mt = findMemType(mreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mreq.size, mt};
    if (v.AllocateMemory(gSt.vkDevice, &mai, nullptr, &gSt.mdaMems[eye]) != VK_SUCCESS) return false;
    v.BindImageMemory(gSt.vkDevice, gSt.mdaImgs[eye], gSt.mdaMems[eye], 0);

    VkImageViewCreateInfo ivCi = {};
    ivCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivCi.image = gSt.mdaImgs[eye];
    ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivCi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ivCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (v.CreateImageView(gSt.vkDevice, &ivCi, nullptr, &gSt.mdaViews[eye]) != VK_SUCCESS) return false;

    VkFramebufferCreateInfo fbCi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, gSt.rpSgsr2Conv, 1, &gSt.mdaViews[eye], w, h, 1};
    if (v.CreateFramebuffer(gSt.vkDevice, &fbCi, nullptr, &gSt.mdaFbos[eye]) != VK_SUCCESS) return false;

    gSt.mdaW[eye] = w;
    gSt.mdaH[eye] = h;
    gSt.prevEyeValid[eye] = false;
    return true;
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

static bool isRigidPose34(const HmdMatrix34_t& m, float maxTrans, float* outDet = nullptr) {
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 4; c++) {
            if (!__builtin_isfinite(m.m[r][c])) {
                if (outDet) *outDet = -999.0f;
                return false;
            }
        }
    }
    float n0 = m.m[0][0] * m.m[0][0] + m.m[1][0] * m.m[1][0] + m.m[2][0] * m.m[2][0];
    float n1 = m.m[0][1] * m.m[0][1] + m.m[1][1] * m.m[1][1] + m.m[2][1] * m.m[2][1];
    float n2 = m.m[0][2] * m.m[0][2] + m.m[1][2] * m.m[1][2] + m.m[2][2] * m.m[2][2];
    float det = m.m[0][0] * (m.m[1][1] * m.m[2][2] - m.m[1][2] * m.m[2][1]) -
                m.m[0][1] * (m.m[1][0] * m.m[2][2] - m.m[1][2] * m.m[2][0]) +
                m.m[0][2] * (m.m[1][0] * m.m[2][1] - m.m[1][1] * m.m[2][0]);
    if (outDet) *outDet = det;
    if (fabsf(n0 - 1.0f) > 0.05f || fabsf(n1 - 1.0f) > 0.05f || fabsf(n2 - 1.0f) > 0.05f || fabsf(det - 1.0f) > 0.05f) {
        return false;
    }
    float t2 = m.m[0][3] * m.m[0][3] + m.m[1][3] * m.m[1][3] + m.m[2][3] * m.m[2][3];
    return t2 <= (maxTrans * maxTrans);
}

static void refreshEyeGeometryIfNeeded(int eye) {
    int e2hSlot = (gSt.sysVer >= 26) ? 5 : 4;
    if (gSt.eyeGeom[eye].valid || !gSt.sysObj || !gSt.origSysVtbl[2] || !gSt.origSysVtbl[e2hSlot]) return;
    using PFN_GetProjMat = HmdMatrix44_t (*)(void*, int, float, float);
    using PFN_GetProjRaw = void (*)(void*, int, float*, float*, float*, float*);
    using PFN_GetEyeToHead = HmdMatrix34_t (*)(void*, int);

    auto getProjMat = reinterpret_cast<PFN_GetProjMat>(gSt.origSysVtbl[1]);
    auto getProj    = reinterpret_cast<PFN_GetProjRaw>(gSt.origSysVtbl[2]);
    auto getE2H     = reinterpret_cast<PFN_GetEyeToHead>(gSt.origSysVtbl[e2hSlot]);

    float pfL = -1.0f, pfR = 1.0f, pfTop = -1.0f, pfBot = 1.0f;
    getProj(gSt.sysObj, eye, &pfL, &pfR, &pfTop, &pfBot);
    HmdMatrix34_t m = getE2H(gSt.sysObj, eye);
    float e2hDet = 0.0f;
    bool e2hOk = isRigidPose34(m, 2.0f, &e2hDet);
    logMsg("EyeToHead[%d]: sysVer=%d slot=%d valid=%d det=%.4f ipdX=%.4f",
           eye, gSt.sysVer, e2hSlot, e2hOk ? 1 : 0, e2hDet, m.m[0][3]);

    auto& g = gSt.eyeGeom[eye];
    g.tanL = pfL;
    g.tanR = pfR;
    // Valve OpenVR GetProjectionRaw convention: pfBottom is +Y (top edge), pfTop is -Y (bottom edge).
    // Cross-check against GetProjectionMatrix so asymmetric vertical frusta always match exact P11/P12!
    if (getProjMat) {
        HmdMatrix44_t pm = getProjMat(gSt.sysObj, eye, 0.1f, 100.0f);
        if (fabsf(pm.m[0][0]) > 1e-4f && fabsf(pm.m[1][1]) > 1e-4f && pm.m[3][2] < -0.5f) {
            float mTanL = (-1.0f + pm.m[0][2]) / pm.m[0][0];
            float mTanR = ( 1.0f + pm.m[0][2]) / pm.m[0][0];
            float mTanU = ( 1.0f + pm.m[1][2]) / pm.m[1][1];
            float mTanD = (-1.0f + pm.m[1][2]) / pm.m[1][1];
            g.tanL = mTanL;
            g.tanR = mTanR;
            g.tanU = mTanU;
            g.tanD = mTanD;
            logMsg("EyeGeom[%d]: raw=(%.4f,%.4f,top=%.4f,bot=%.4f) mat=(L=%.4f,R=%.4f,U=%.4f,D=%.4f)",
                   eye, pfL, pfR, pfTop, pfBot, mTanL, mTanR, mTanU, mTanD);
        } else {
            g.tanU = (pfBot > pfTop) ? pfBot : -pfTop;
            g.tanD = (pfBot > pfTop) ? pfTop : -pfBot;
        }
    } else {
        g.tanU = (pfBot > pfTop) ? pfBot : -pfTop;
        g.tanD = (pfBot > pfTop) ? pfTop : -pfBot;
    }
    if (!isRigidPose34(m, 2.0f)) {
        m = {{{1, 0, 0, (eye == 0) ? -0.032f : 0.032f}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    }
    g.R[0] = m.m[0][0]; g.R[1] = m.m[0][1]; g.R[2] = m.m[0][2];
    g.R[3] = m.m[1][0]; g.R[4] = m.m[1][1]; g.R[5] = m.m[1][2];
    g.R[6] = m.m[2][0]; g.R[7] = m.m[2][1]; g.R[8] = m.m[2][2];
    g.e2h = m;
    g.valid = true;
}

static void pollEyeGazeLocked() {
    if (gSt.eyeTrackMode == 0) {
        gSt.eyeTrackHwValid = false;
        gSt.eyeTrackActive = false;
        gSt.eyeBlinkHoldFrames = 0;
        gSt.curGazeHeadTanX[0] = gSt.curGazeHeadTanX[1] = 0.0f;
        gSt.curGazeHeadTanY[0] = gSt.curGazeHeadTanY[1] = 0.0f;
        return;
    }
    if (gSt.eyeTrackMode == 2) {
        gSt.eyeTrackHwValid = false;
        gSt.eyeTrackActive = true;
        gSt.gazeNdc[0] = {{gSt.synthGazeX, gSt.synthGazeY}};
        gSt.gazeNdc[1] = {{gSt.synthGazeX, gSt.synthGazeY}};
        return;
    }

    // Live hardware gaze via IVRSystem_026 slot 35:
    // bool GetEyeTrackedFoveationCenter(void* self, HmdVector2_t* pLeftNdc, HmdVector2_t* pRightNdc)
    void* targetObj = nullptr;
    void* targetFn  = nullptr;
    if (gSt.sysVer >= 26 && gSt.sysObj && gSt.origSysVtbl[35]) {
        targetObj = gSt.sysObj;
        targetFn  = gSt.origSysVtbl[35];
    } else {
        if (!gSt.triedSys026 && gSt.coreObj && gSt.origCoreVtbl[3]) {
            gSt.triedSys026 = true;
            using PFN_GetGen = void* (*)(void*, const char*, int*);
            int err = 0;
            void* s26 = reinterpret_cast<PFN_GetGen>(gSt.origCoreVtbl[3])(gSt.coreObj, "IVRSystem_026", &err);
            if (s26 && err == 0) {
                void** vt26 = *reinterpret_cast<void***>(s26);
                if (vt26) {
                    gSt.sys026Obj = s26;
                    gSt.sys026EyeTrackFn = (vt26 == gSt.hookSysVtbl) ? gSt.origSysVtbl[35] : vt26[35];
                }
            }
        }
        targetObj = gSt.sys026Obj;
        targetFn  = gSt.sys026EyeTrackFn;
    }

    bool hwOk = false;
    OpenVrState::HmdVector2 lNdc = {{0.0f, 0.0f}}, rNdc = {{0.0f, 0.0f}};
    if (targetObj && targetFn) {
        using PFN_GetEyeFovCenter = bool (*)(void*, OpenVrState::HmdVector2*, OpenVrState::HmdVector2*);
        hwOk = reinterpret_cast<PFN_GetEyeFovCenter>(targetFn)(targetObj, &lNdc, &rNdc);
        if (hwOk) {
            if (!isfinite(lNdc.v[0]) || !isfinite(lNdc.v[1]) || !isfinite(rNdc.v[0]) || !isfinite(rNdc.v[1]) ||
                fabsf(lNdc.v[0]) > 1.5f || fabsf(lNdc.v[1]) > 1.5f ||
                fabsf(rNdc.v[0]) > 1.5f || fabsf(rNdc.v[1]) > 1.5f) {
                hwOk = false;
            }
        }
    }

    gSt.eyeTrackHwValid = hwOk;
    if (hwOk) {
        gSt.gazeNdc[0] = lNdc;
        gSt.gazeNdc[1] = rNdc;
        gSt.eyeTrackActive = true;
        gSt.eyeBlinkHoldFrames = 18;
    } else if (gSt.eyeBlinkHoldFrames > 0) {
        gSt.eyeBlinkHoldFrames--;
        gSt.eyeTrackActive = true;
    } else {
        gSt.eyeTrackActive = false;
    }
}

static void updateEyeGazeAndPublishLocked(
    int eEye, uint32_t eyeInW, bool uFlipped, bool vFlipped,
    float& outGazeHeadTanX, float& outGazeHeadTanY
) {
    const EyeGeometry& eg = gSt.eyeGeom[eEye];
    float spanX = (eg.tanR - eg.tanL > 1e-3f) ? (eg.tanR - eg.tanL) : 2.0f;
    float spanY = (eg.tanU - eg.tanD > 1e-3f) ? (eg.tanU - eg.tanD) : 2.0f;
    float ndcOptX = -(eg.tanR + eg.tanL) / spanX;
    float ndcOptY = -(eg.tanU + eg.tanD) / spanY;

    float nx = ndcOptX;
    float ny = ndcOptY;
    if (gSt.eyeTrackActive) {
        nx = fmaxf(-1.0f, fminf(1.0f, gSt.gazeNdc[eEye].v[0]));
        ny = fmaxf(-1.0f, fminf(1.0f, gSt.gazeNdc[eEye].v[1]));
        float gx = 0.5f * (eg.tanL + eg.tanR) + 0.5f * nx * spanX;
        float gy = 0.5f * (eg.tanD + eg.tanU) + 0.5f * ny * spanY;
        float gz = -1.0f;
        float hx = eg.R[0] * gx + eg.R[1] * gy + eg.R[2] * gz;
        float hy = eg.R[3] * gx + eg.R[4] * gy + eg.R[5] * gz;
        float hz = eg.R[6] * gx + eg.R[7] * gy + eg.R[8] * gz;
        float denom = (-hz > 1e-4f) ? (-hz) : 1e-4f;
        gSt.curGazeHeadTanX[eEye] = hx / denom;
        gSt.curGazeHeadTanY[eEye] = hy / denom;
    } else {
        gSt.curGazeHeadTanX[eEye] *= (gSt.eyeTrackMode == 0) ? 0.0f : 0.88f;
        gSt.curGazeHeadTanY[eEye] *= (gSt.eyeTrackMode == 0) ? 0.0f : 0.88f;
        if (fabsf(gSt.curGazeHeadTanX[eEye]) < 1e-4f) gSt.curGazeHeadTanX[eEye] = 0.0f;
        if (fabsf(gSt.curGazeHeadTanY[eEye]) < 1e-4f) gSt.curGazeHeadTanY[eEye] = 0.0f;
    }
    outGazeHeadTanX = gSt.curGazeHeadTanX[eEye];
    outGazeHeadTanY = gSt.curGazeHeadTanY[eEye];

    float uvX = uFlipped ? (0.5f - 0.5f * nx) : (0.5f + 0.5f * nx);
    float uvY = vFlipped ? (0.5f + 0.5f * ny) : (0.5f - 0.5f * ny);
    uvX = fmaxf(0.0f, fminf(1.0f, uvX));
    uvY = fmaxf(0.0f, fminf(1.0f, uvY));

    float effInW = (eyeInW >= 128u) ? static_cast<float>(eyeInW) : 1536.0f;
    float radFrac = (0.5f * static_cast<float>(gSt.roiLowPx) * 1.25f) / effInW;
    radFrac = fmaxf(0.12f, fminf(0.75f, radFrac));

    __atomic_fetch_add(&gSharedGaze.seq, 1u, __ATOMIC_ACQ_REL);
    gSharedGaze.srcUvX[eEye]    = uvX;
    gSharedGaze.srcUvY[eEye]    = uvY;
    gSharedGaze.roiRadiusFrac   = radFrac;
    gSharedGaze.eyeTrackActive  = gSt.eyeTrackActive ? 1u : 0u;
    gSharedGaze.eyeTrackHwValid = gSt.eyeTrackHwValid ? 1u : 0u;
    __atomic_fetch_add(&gSharedGaze.seq, 1u, __ATOMIC_RELEASE);
}

static float haltonSeq(uint32_t idx, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    uint32_t i = idx;
    while (i > 0u) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
        i /= base;
    }
    return r - 0.5f;
}

static void mulAffine34(const HmdMatrix34_t& a, const HmdMatrix34_t& b, float out[12]) {
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            out[r * 4 + c] = a.m[r][0] * b.m[0][c] + a.m[r][1] * b.m[1][c] + a.m[r][2] * b.m[2][c];
        }
        out[r * 4 + 3] = a.m[r][0] * b.m[0][3] + a.m[r][1] * b.m[1][3] + a.m[r][2] * b.m[2][3] + a.m[r][3];
    }
}

static void computeUvToPrevUv(
    int eye, const HmdMatrix34_t& hmdPose, const VRTextureDepthInfo_t& depthInfo,
    float tx0, float tx1, float ty0, float ty1,
    float jx, float jy, uint32_t subW, uint32_t subH,
    bool forceReset, float outCols[16], bool& outReverseZ, float& outReset,
    float* outInvZ0 = nullptr, float* outInvZ1 = nullptr, float* outRotPx = nullptr
) {
    float curE2W[12] = {};
    mulAffine34(hmdPose, gSt.eyeGeom[eye].e2h, curE2W);

    bool cut = forceReset || !gSt.prevEyeValid[eye];
    if (!cut) {
        const float* p = gSt.prevEyeToWorld[eye];
        float dx = curE2W[3] - p[3], dy = curE2W[7] - p[7], dz = curE2W[11] - p[11];
        float dist2 = dx * dx + dy * dy + dz * dz;
        // Forward in OpenVR eye-space is -Z (column 2 negated)
        float fDot = curE2W[2] * p[2] + curE2W[6] * p[6] + curE2W[10] * p[10];
        if (dist2 > 0.25f || fDot < 0.70f) cut = true;
    }

    const float* prevE2W = cut ? curE2W : gSt.prevEyeToWorld[eye];
    float tx0p = cut ? tx0 : gSt.prevTanX0[eye];
    float tx1p = cut ? tx1 : gSt.prevTanX1[eye];
    float ty0p = cut ? ty0 : gSt.prevTanY0[eye];
    float ty1p = cut ? ty1 : gSt.prevTanY1[eye];

    // Orthonormal inverse of upper-left 3x3 of prevE2W via transpose (zero division blow-up!)
    float ptx = prevE2W[3], pty = prevE2W[7], ptz = prevE2W[11];
    float invP[9] = {
        prevE2W[0], prevE2W[4], prevE2W[8],
        prevE2W[1], prevE2W[5], prevE2W[9],
        prevE2W[2], prevE2W[6], prevE2W[10],
    };

    // T = prevE2W^-1 * curE2W = [A | b]
    float A[9] = {};
    float b[3] = {};
    float dtx = curE2W[3] - ptx, dty = curE2W[7] - pty, dtz = curE2W[11] - ptz;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            A[r * 3 + c] = invP[r * 3 + 0] * curE2W[0 * 4 + c] +
                           invP[r * 3 + 1] * curE2W[1 * 4 + c] +
                           invP[r * 3 + 2] * curE2W[2 * 4 + c];
        }
        b[r] = invP[r * 3 + 0] * dtx + invP[r * 3 + 1] * dty + invP[r * 3 + 2] * dtz;
    }

    // Extract near/far in meters and Z-range convention
    float dNear = depthInfo.vRange.v[0];
    float dFar  = depthInfo.vRange.v[1];
    if (fabsf(dFar - dNear) < 1e-4f) { dNear = 0.0f; dFar = 1.0f; }
    outReverseZ = (dNear > dFar);
    float zNormNear = outReverseZ ? (1.0f - dNear) : dNear;
    float zNormFar  = outReverseZ ? (1.0f - dFar)  : dFar;
    if (fabsf(zNormFar - zNormNear) < 1e-4f) { zNormNear = 0.0f; zNormFar = 1.0f; }

    float nearZ = (gSt.appNearZ > 0.005f) ? gSt.appNearZ : 0.07f;
    float farZ  = (gSt.appFarZ  > nearZ + 1.0f) ? gSt.appFarZ : 500.0f;
    if (nearZ > 0.5f) {
        nearZ /= 43.0f;
        farZ  /= 43.0f;
    }
    float invNear = 1.0f / nearZ;
    float invFar  = (farZ > nearZ * 2.0f) ? (1.0f / farZ) : 0.0f;
    const auto& P = depthInfo.mProjection;
    if (fabsf(P.m[2][2]) > 1e-4f && fabsf(P.m[2][3]) > 1e-4f && P.m[3][2] < -0.5f) {
        // Derive both near and far metric inverse-Z directly from depthInfo.mProjection:
        // for z_depth = -P22 + P23 / d_meters, 1 / d_meters = (z_depth + P22) / P23!
        float candInvNear = P.m[2][2] / P.m[2][3];
        float candInvFar  = (1.0f + P.m[2][2]) / P.m[2][3];
        if (candInvNear > 0.01f && candInvNear < 500.0f && candInvFar >= 0.0f && candInvFar < candInvNear) {
            invNear = candInvNear;
            invFar  = candInvFar;
        }
    }
    float c1 = (invFar - invNear) / (zNormFar - zNormNear);
    float c0 = invNear - c1 * zNormNear;
    if (outInvZ0) *outInvZ0 = outReverseZ ? (c0 + c1) : c0;
    if (outInvZ1) *outInvZ1 = outReverseZ ? -c1 : c1;

    float dx = tx1 - tx0;
    float dy = ty1 - ty0;
    if (outRotPx) {
        if (cut) {
            *outRotPx = 999.0f;
        } else {
            // Cancellation-free bounded rotation angle from A = prevR^T * curR via atan2(2*sin, 2*cos)
            float rx = A[7] - A[5];
            float ry = A[2] - A[6];
            float rz = A[3] - A[1];
            float s2 = sqrtf(rx * rx + ry * ry + rz * rz);
            float c2 = A[0] + A[4] + A[8] - 1.0f;
            float thetaRad = atan2f(s2, c2);
            float rpx = thetaRad * (static_cast<float>(subW) / fmaxf(fabsf(dx), 0.1f));
            if (!__builtin_isfinite(rpx) || rpx < 0.0f) {
                cut = true;
                *outRotPx = 999.0f;
            } else {
                *outRotPx = (rpx > 999.0f) ? 999.0f : rpx;
            }
        }
    }
    float tx0Eff = tx0 - (jx / static_cast<float>(subW)) * dx;
    float ty0Eff = ty0 - (jy / static_cast<float>(subH)) * dy;

    // p_prev_i = pU[i]*u + pV[i]*v + pD[i]*d + pK[i]
    float pU[3], pV[3], pD[3], pK[3];
    for (int i = 0; i < 3; i++) {
        pU[i] = A[i * 3 + 0] * dx;
        pV[i] = A[i * 3 + 1] * dy;
        pD[i] = b[i] * c1;
        pK[i] = A[i * 3 + 0] * tx0Eff + A[i * 3 + 1] * ty0Eff - A[i * 3 + 2] + b[i] * c0;
    }

    float invDxP = 1.0f / ((fabsf(tx1p - tx0p) > 1e-5f) ? (tx1p - tx0p) : 1.0f);
    float invDyP = 1.0f / ((fabsf(ty1p - ty0p) > 1e-5f) ? (ty1p - ty0p) : 1.0f);

    // Pack into GLSL column-major vec4 columns (col 0 = u, col 1 = v, col 2 = d, col 3 = 1)
    auto setCol = [&](int col, float px, float py, float pz) {
        outCols[col * 4 + 0] = (px + tx0p * pz) * invDxP;
        outCols[col * 4 + 1] = (py + ty0p * pz) * invDyP;
        outCols[col * 4 + 2] = 0.0f;
        outCols[col * 4 + 3] = -pz;
    };
    setCol(0, pU[0], pU[1], pU[2]);
    setCol(1, pV[0], pV[1], pV[2]);
    setCol(2, pD[0], pD[1], pD[2]);
    setCol(3, pK[0], pK[1], pK[2]);

    memcpy(gSt.prevEyeToWorld[eye], curE2W, sizeof(curE2W));
    gSt.prevTanX0[eye] = tx0;
    gSt.prevTanX1[eye] = tx1;
    gSt.prevTanY0[eye] = ty0;
    gSt.prevTanY1[eye] = ty1;
    gSt.prevEyeValid[eye] = true;
    outReset = cut ? 1.0f : 0.0f;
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
    if (gSt.dispMode == DISP_OFF) {
        sw = ow;
        sh = oh;
    } else if (gSt.renderPx > 0u && gSt.renderPx <= ow) {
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

static bool wantFullSgsr2Jitter() {
    const char* fullEnv = getenv("SF_VR_SGSR2_FULL");
    return (fullEnv && strcmp(fullEnv, "1") == 0);
}

static bool shouldApplyJitter(int eEye, uint32_t& outW, uint32_t& outH) {
    if (eEye != 0 && eEye != 1) return false;
    if (!wantFullSgsr2Jitter()) return false;
    const char* jitEnv = getenv("SF_VR_SGSR2_JITTER");
    if (jitEnv && strcmp(jitEnv, "0") == 0) return false;
    if (gSt.dispMode != DISP_SGSR2 && gSt.dispMode != DISP_SGSR2_SPLIT) return false;
    // Start jittering only once 8 steady-state 3D depth frames have been submitted (skips startup/init calls)
    if (!gSt.sgsr2DepthActive || gSt.sgsr2Submits[0] < 8) return false;
    outW = (gSt.inW > 0) ? gSt.inW : ((gSt.scaledRecW > 0) ? gSt.scaledRecW : 1536u);
    outH = (gSt.inH > 0) ? gSt.inH : ((gSt.scaledRecH > 0) ? gSt.scaledRecH : 1536u);
    return outW >= 64 && outH >= 64;
}

static float poseMaxDiff(const HmdMatrix34_t& a, const HmdMatrix34_t& b) {
    float maxD = 0.0f;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 4; c++) {
            float d = fabsf(a.m[r][c] - b.m[r][c]);
            if (d > maxD) maxD = d;
        }
    }
    return maxD;
}

static HmdMatrix44_t hook_SysGetProjectionMatrix(void* self, int eEye, float fNearZ, float fFarZ) {
    using PFN_Orig = HmdMatrix44_t (*)(void*, int, float, float);
    auto orig = reinterpret_cast<PFN_Orig>(gSt.origSysVtbl[1]);
    HmdMatrix44_t mat = orig(self, eEye, fNearZ, fFarZ);
    if (!gSt.sceneActive || (eEye != 0 && eEye != 1)) return mat;

    SpinGuard lk;
    gSt.projMatCalls++;
    if (fNearZ > 0.001f) gSt.appNearZ = fNearZ;
    if (fFarZ > fNearZ)  gSt.appFarZ  = fFarZ;
    uint32_t w = 0, h = 0;
    if (shouldApplyJitter(eEye, w, h)) {
        gSt.curJitterConsumed = true;
        float jx = gSt.curFrameJx * gSt.jitterSignX;
        float jy = gSt.curFrameJy * gSt.jitterSignY;
        float p32 = (fabsf(mat.m[3][2]) > 0.1f) ? mat.m[3][2] : -1.0f;
        mat.m[0][2] += p32 * (2.0f * jx) / static_cast<float>(w);
        mat.m[1][2] -= p32 * (2.0f * jy) / static_cast<float>(h);
    }
    return mat;
}

static void hook_SysGetProjectionRaw(void* self, int eEye, float* pfLeft, float* pfRight, float* pfTop, float* pfBottom) {
    using PFN_Orig = void (*)(void*, int, float*, float*, float*, float*);
    auto orig = reinterpret_cast<PFN_Orig>(gSt.origSysVtbl[2]);
    orig(self, eEye, pfLeft, pfRight, pfTop, pfBottom);
}

static int detectSoftapCore() {
    DIR* pd = opendir("/proc");
    if (!pd) return -1;
    int softapCore = -1;
    while (dirent* pe = readdir(pd)) {
        if (pe->d_name[0] < '1' || pe->d_name[0] > '9') continue;
        char cpath[96] = {};
        snprintf(cpath, sizeof(cpath), "/proc/%s/comm", pe->d_name);
        int fd = open(cpath, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char comm[32] = {};
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n <= 0) continue;
        while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == '\r')) comm[--n] = '\0';
        if (strcmp(comm, "softapmanager") != 0 && strcmp(comm, "Main") != 0) continue;
        if (strcmp(comm, "Main") == 0) {
            char cmdp[96] = {};
            snprintf(cmdp, sizeof(cmdp), "/proc/%s/cmdline", pe->d_name);
            int cfd = open(cmdp, O_RDONLY | O_CLOEXEC);
            if (cfd < 0) continue;
            char cmd[128] = {};
            ssize_t cn = read(cfd, cmd, sizeof(cmd) - 1);
            close(cfd);
            if (cn <= 0 || strstr(cmd, "softapmanager") == nullptr) continue;
        }
        char tdir[96] = {};
        snprintf(tdir, sizeof(tdir), "/proc/%s/task", pe->d_name);
        DIR* td = opendir(tdir);
        if (!td) break;
        unsigned long long bestTicks = 0;
        while (dirent* te = readdir(td)) {
            if (te->d_name[0] < '1' || te->d_name[0] > '9') continue;
            char spath[128] = {};
            snprintf(spath, sizeof(spath), "/proc/%s/task/%s/stat", pe->d_name, te->d_name);
            int sfd = open(spath, O_RDONLY | O_CLOEXEC);
            if (sfd < 0) continue;
            char sbuf[512] = {};
            ssize_t sn = read(sfd, sbuf, sizeof(sbuf) - 1);
            close(sfd);
            if (sn <= 0) continue;
            const char* rp = strrchr(sbuf, ')');
            if (!rp || !rp[1]) continue;
            const char* q = rp + 2;
            unsigned long long ut = 0, st = 0;
            int psr = -1;
            for (int fi = 0; fi <= 36 && *q; fi++) {
                while (*q == ' ') q++;
                if (!*q) break;
                if (fi == 11) ut = strtoull(q, nullptr, 10);
                else if (fi == 12) st = strtoull(q, nullptr, 10);
                else if (fi == 36) psr = atoi(q);
                while (*q && *q != ' ') q++;
            }
            if ((ut + st) >= bestTicks && psr >= 2 && psr <= 4) {
                bestTicks = ut + st;
                softapCore = psr;
            }
        }
        closedir(td);
        break;
    }
    closedir(pd);
    return softapCore;
}

static void syncThreadAffinitiesLocked(double now) {
    if (sysconf(_SC_NPROCESSORS_CONF) < 8) return;
    if (!gSt.affinityOn) {
        if (!gSt.affinityApplied) return;
        DIR* td = opendir("/proc/self/task");
        if (td) {
            cpu_set_t all;
            CPU_ZERO(&all);
            for (int c = 0; c < 8; c++) CPU_SET(c, &all);
            while (dirent* te = readdir(td)) {
                int tid = atoi(te->d_name);
                if (tid > 0) sched_setaffinity(tid, sizeof(all), &all);
            }
            closedir(td);
        }
        gSt.affinityApplied = false;
        gSt.affinityPinnedSubmit = false;
        logMsg("CPU affinity disabled -> restored cores 0-7");
        return;
    }

    bool needSubmitPin = (gSt.submitTid > 0 && !gSt.affinityPinnedSubmit);
    if (gSt.affinityApplied && !needSubmitPin &&
        (gSt.affinityScanCount >= 6u || (now - gSt.lastAffinityScanMs) < 3000.0)) {
        return;
    }
    gSt.lastAffinityScanMs = now;
    gSt.affinityScanCount++;

    int softapCore = detectSoftapCore();
    int hiA = 2, hiB = 3;
    if (softapCore == 2)      { hiA = 3; hiB = 4; }
    else if (softapCore == 3) { hiA = 2; hiB = 4; }
    else if (softapCore == 4) { hiA = 2; hiB = 3; }

    int32_t mainT = (gSt.mainTid > 0) ? gSt.mainTid : static_cast<int32_t>(getpid());
    DIR* td = opendir("/proc/self/task");
    if (!td) return;
    while (dirent* te = readdir(td)) {
        int32_t tid = atoi(te->d_name);
        if (tid <= 0) continue;
        char cpath[64] = {};
        snprintf(cpath, sizeof(cpath), "/proc/self/task/%d/comm", tid);
        char comm[32] = {};
        int fd = open(cpath, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t n = read(fd, comm, sizeof(comm) - 1);
            close(fd);
            while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == '\r')) comm[--n] = '\0';
        }
        cpu_set_t set;
        CPU_ZERO(&set);
        if (tid == mainT) {
            CPU_SET(7, &set);
        } else if (gSt.submitTid > 0 && tid == gSt.submitTid) {
            CPU_SET(hiA, &set);
            gSt.affinityPinnedSubmit = true;
        } else if (strcmp(comm, "dxvk-cs") == 0 || strcmp(comm, "vkd3d_queue") == 0) {
            CPU_SET(hiB, &set);
        } else {
            CPU_SET(5, &set);
            CPU_SET(6, &set);
        }
        sched_setaffinity(tid, sizeof(set), &set);
    }
    closedir(td);
    if (!gSt.affinityApplied) {
        logMsg("CPU affinity pinned: main=%d->CPU7 submit=%d->CPU%d dxvk-cs->CPU%d helpers->5-6 (softap=%d)",
               mainT, gSt.submitTid, hiA, hiB, softapCore);
    }
    gSt.affinityApplied = true;
}

static int hook_CompositorWaitGetPoses(
    void* self, TrackedDevicePose_t* pRenderPoseArray, uint32_t unRenderPoseArrayCount,
    TrackedDevicePose_t* pGamePoseArray, uint32_t unGamePoseArrayCount
) {
    using PFN_Wait = int (*)(void*, TrackedDevicePose_t*, uint32_t, TrackedDevicePose_t*, uint32_t);
    auto orig = reinterpret_cast<PFN_Wait>(gSt.origCompVtbl[2]);
    int rc = orig(self, pRenderPoseArray, unRenderPoseArrayCount, pGamePoseArray, unGamePoseArrayCount);
    bool hasRenderPtr = (pRenderPoseArray && unRenderPoseArrayCount > 0);
    bool hasGamePtr   = (pGamePoseArray && unGamePoseArrayCount > 0);
    if (rc == 0 && gSt.sceneActive && (hasRenderPtr || hasGamePtr)) {
        SpinGuard lk;
        if (gSt.mainTid == 0) gSt.mainTid = static_cast<int32_t>(syscall(SYS_gettid));
        loadInitialPathsAndTarget();
        pollLiveConfig(nowMs());
        gSt.waitPoseCalls++;
        pollEyeGazeLocked();
        gSt.lastGazeWaitSeq = gSt.waitPoseCalls;
        if (hasRenderPtr && pRenderPoseArray[0].bPoseIsValid &&
            isRigidPose34(pRenderPoseArray[0].mDeviceToAbsoluteTracking, 10000.0f)) {
            gSt.lastWaitHmdPose = pRenderPoseArray[0].mDeviceToAbsoluteTracking;
            gSt.hasWaitHmdPose = true;
        } else if (hasGamePtr && pGamePoseArray[0].bPoseIsValid &&
                   isRigidPose34(pGamePoseArray[0].mDeviceToAbsoluteTracking, 10000.0f)) {
            gSt.lastWaitHmdPose = pGamePoseArray[0].mDeviceToAbsoluteTracking;
            gSt.hasWaitHmdPose = true;
        }

        uint32_t w = 0, h = 0;
        float jx = 0.0f, jy = 0.0f;
        if (shouldApplyJitter(0, w, h)) {
            if (!gSt.curJitterConsumed) {
                jx = gSt.curFrameJx;
                jy = gSt.curFrameJy;
                gSt.jitHeldWaits++;
            } else {
                uint32_t phase = (gSt.haltonPhaseIdx++ & 7u) + 1u;
                jx = haltonSeq(phase, 2u);
                jy = haltonSeq(phase, 3u);
                gSt.curJitterConsumed = false;
            }
        } else {
            gSt.curJitterConsumed = true;
        }
        gSt.curFrameJx = jx;
        gSt.curFrameJy = jy;
        uint32_t idx = gSt.poseRingNext++ & 31u;
        OpenVrState::PoseJitterEntry ent = {};
        ent.valid = true;
        ent.renderPose = hasRenderPtr ? pRenderPoseArray[0].mDeviceToAbsoluteTracking : pGamePoseArray[0].mDeviceToAbsoluteTracking;
        ent.hasGamePose = hasGamePtr;
        if (hasGamePtr) ent.gamePose = pGamePoseArray[0].mDeviceToAbsoluteTracking;
        ent.jx = jx;
        ent.jy = jy;
        gSt.poseRing[idx] = ent;
    }
    return rc;
}

static bool containsSubstrCI(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return false;
    for (const char* h = hay; *h; h++) {
        const char* p = h;
        const char* n = needle;
        while (*p && *n) {
            char cp = (*p >= 'A' && *p <= 'Z') ? static_cast<char>(*p + 32) : *p;
            char cn = (*n >= 'A' && *n <= 'Z') ? static_cast<char>(*n + 32) : *n;
            if (cp != cn) break;
            p++;
            n++;
        }
        if (*n == '\0') return true;
    }
    return false;
}

static bool isLocomotionActionName(const char* name) {
    if (!name || !name[0]) return false;
    if (containsSubstrCI(name, "handpose") || containsSubstrCI(name, "pointer") ||
        containsSubstrCI(name, "skeleton") || containsSubstrCI(name, "curl") ||
        containsSubstrCI(name, "trigger")  || containsSubstrCI(name, "attack") ||
        containsSubstrCI(name, "eject")    || containsSubstrCI(name, "bugbait") ||
        containsSubstrCI(name, "menu")     || containsSubstrCI(name, "haptic") ||
        containsSubstrCI(name, "handbrake")|| containsSubstrCI(name, "lights") ||
        containsSubstrCI(name, "squad")) {
        return false;
    }
    return containsSubstrCI(name, "/move")      || containsSubstrCI(name, "locomotion") ||
           containsSubstrCI(name, "walk")       || containsSubstrCI(name, "strafe")     ||
           containsSubstrCI(name, "turn")       || containsSubstrCI(name, "/jump")      ||
           containsSubstrCI(name, "accelerate") || containsSubstrCI(name, "/brake")     ||
           containsSubstrCI(name, "/boost")     || containsSubstrCI(name, "steer")      ||
           containsSubstrCI(name, "drive")      || containsSubstrCI(name, "teleport")   ||
           containsSubstrCI(name, "dash");
}

static bool isLocomotionHandleLocked(uint64_t handle) {
    if (handle == 0) return false;
    for (uint32_t i = 0; i < gSt.locoHandleCount; i++) {
        if (gSt.locoHandles[i] == handle) return true;
    }
    return false;
}

static int hook_InputGetActionHandle(void* self, const char* pchActionName, uint64_t* pHandle) {
    using PFN_Orig = int (*)(void*, const char*, uint64_t*);
    auto orig = reinterpret_cast<PFN_Orig>(gSt.origInputVtbl[2]);
    int rc = orig(self, pchActionName, pHandle);
    if (rc == 0 && pchActionName && pHandle && *pHandle != 0 && isLocomotionActionName(pchActionName)) {
        SpinGuard lk;
        if (!isLocomotionHandleLocked(*pHandle) && gSt.locoHandleCount < 32u) {
            gSt.locoHandles[gSt.locoHandleCount++] = *pHandle;
            logMsg("Registered locomotion action '%s' -> 0x%llx",
                   pchActionName, static_cast<unsigned long long>(*pHandle));
        }
    }
    return rc;
}

static int hook_InputGetDigitalActionData(
    void* self, uint64_t action, InputDigitalActionData_t* pActionData,
    uint32_t unActionDataSize, uint64_t ulRestrictToDevice
) {
    using PFN_Orig = int (*)(void*, uint64_t, InputDigitalActionData_t*, uint32_t, uint64_t);
    auto orig = reinterpret_cast<PFN_Orig>(gSt.origInputVtbl[5]);
    int rc = orig(self, action, pActionData, unActionDataSize, ulRestrictToDevice);
    if (rc == 0 && pActionData && unActionDataSize >= 18u && pActionData->bActive && pActionData->bState) {
        SpinGuard lk;
        if (isLocomotionHandleLocked(action) && gSt.locoCooldownFrames < 18) {
            gSt.locoCooldownFrames = 18;
        }
    }
    return rc;
}

static int hook_InputGetAnalogActionData(
    void* self, uint64_t action, InputAnalogActionData_t* pActionData,
    uint32_t unActionDataSize, uint64_t ulRestrictToDevice
) {
    using PFN_Orig = int (*)(void*, uint64_t, InputAnalogActionData_t*, uint32_t, uint64_t);
    auto orig = reinterpret_cast<PFN_Orig>(gSt.origInputVtbl[6]);
    int rc = orig(self, action, pActionData, unActionDataSize, ulRestrictToDevice);
    if (rc == 0 && pActionData && unActionDataSize >= 24u && pActionData->bActive) {
        float x = pActionData->x;
        float y = pActionData->y;
        if ((x * x + y * y) >= (0.08f * 0.08f)) {
            SpinGuard lk;
            bool isLoco = isLocomotionHandleLocked(action) ||
                          (gSt.locoHandleCount == 0u && (fabsf(y) >= 0.08f || x <= -0.08f));
            if (isLoco) {
                gSt.locoCooldownFrames = 24; // ~266 ms at 90 Hz covers Source Engine stop-friction coasting
            }
        }
    }
    return rc;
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
    float eyeGazeTanX = 0.0f, eyeGazeTanY = 0.0f;
    void* getSubmitTexPtr = nullptr;
    {
        SpinGuard lk;
        int32_t curTid = static_cast<int32_t>(syscall(SYS_gettid));
        if (gSt.mainTid != 0 && curTid != gSt.mainTid) gSt.submitTid = curTid;
        loadInitialPathsAndTarget();
        if (eEye == 0) {
            pollLiveConfig(tCall0);
        }
        syncThreadAffinitiesLocked(tCall0);
        refreshEyeGeometryIfNeeded(eEye);
        if (eEye == 0 && (gSt.waitPoseCalls == 0 || gSt.lastGazeWaitSeq != gSt.waitPoseCalls)) {
            pollEyeGazeLocked();
            gSt.lastGazeWaitSeq = gSt.waitPoseCalls;
        }
        updateEyeGazeAndPublishLocked(eEye, eyeInW, uFlipped, vFlipped, eyeGazeTanX, eyeGazeTanY);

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

        gSt.inW = eyeInW;
        gSt.inH = eyeInH;
        gSt.inSamples = vd->m_nSampleCount > 0 ? vd->m_nSampleCount : 1u;

        if (gSt.dispMode == DISP_OFF || gSt.dispMode == DISP_PASSTHRU || outW <= eyeInW ||
            !ensureVulkanPipeline(*vd, appFmt, unormFmt, isSrgb, outW, outH)) {
            outW = 0;
        }
        gSt.submittedW = (outW > 0) ? outW : eyeInW;
        gSt.submittedH = (outW > 0) ? outH : eyeInH;
        if (outW > 0 && gSt.zeroCopyOn && gSt.zcWarmupFrames == 0 &&
            gSt.compVer >= 29 && self == gSt.compObj &&
            gSt.origCompVtbl[5] != nullptr &&
            gSt.dispMode != DISP_SGSR2 && gSt.dispMode != DISP_SGSR2_SPLIT && !gSt.holdOn) {
            getSubmitTexPtr = gSt.origCompVtbl[5];
        }
    }
    if (outW == 0) {
        int rcPassthru = origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
        {
            SpinGuard lk;
            gSt.zcWarmupFrames = 4;
            gSt.lastEyeZcImg[0] = gSt.lastEyeZcImg[1] = 0;
            gSt.zcIsStereoArray = false;
            if (eEye == 1) {
                double tNow = nowMs();
                gSt.frames++;
                gSt.sgsr2DepthActive = false;
                gSt.sgsr2JitterActive = false;
                gSt.zeroCopyActive = false;
                gSt.lastUnpackMs = 0.0;
                gSt.eyeDrawMsAcc = 0.0;
                gSt.lastEndframeMs = tNow - tCall0;
                flushTelemetry(tNow);
            }
        }
        return rcPassthru;
    }

    size_t copyBytes = sizeof(Texture_t);
    if ((nSubmitFlags & kSubmitTextureWithPose) && (nSubmitFlags & kSubmitTextureWithDepth)) copyBytes = 144;
    else if (nSubmitFlags & kSubmitTextureWithDepth) copyBytes = 96;
    else if (nSubmitFlags & kSubmitTextureWithPose)  copyBytes = 64;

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

    // Phase 3 Zero-Copy: acquire SteamVR's shared CVRSharedVulkanTexture outside SpinGuard
    uint64_t zcBorrowedImg = 0;
    if (getSubmitTexPtr != nullptr) {
        VRVulkanTextureData_t descVd = *vd;
        descVd.m_nWidth = outW;
        descVd.m_nHeight = outH;
        descVd.m_nSampleCount = 1;
        uint8_t descStorage[256] = {};
        memcpy(descStorage, pTexture, copyBytes);
        auto* descTex = reinterpret_cast<Texture_t*>(descStorage);
        descTex->handle = &descVd;
        descTex->eType = 2;

        VRVulkanTextureData_t borrowedVd = descVd;
        Texture_t borrowedTex = *descTex;
        borrowedTex.handle = &borrowedVd;
        bool needsFlush = false;
        using PFN_GetSubmitTex = int (*)(void*, Texture_t*, bool*, int, const Texture_t*, const VRTextureBounds_t*, int);
        int zcRc = reinterpret_cast<PFN_GetSubmitTex>(getSubmitTexPtr)(
            self, &borrowedTex, &needsFlush, eEye, descTex, passBounds, cleanFlags);
        if (zcRc == 0 && borrowedVd.m_nImage != 0 && borrowedVd.m_nImage != vd->m_nImage &&
            borrowedVd.m_pDevice == vd->m_pDevice &&
            borrowedVd.m_nWidth == outW && borrowedVd.m_nHeight == outH &&
            static_cast<VkFormat>(borrowedVd.m_nFormat) == appFmt) {
            zcBorrowedImg = borrowedVd.m_nImage;
        }
    }

    {
        SpinGuard lk;

        VkImageView srcColorView = VK_NULL_HANDLE;
        VkDescriptorSet srcDs = VK_NULL_HANDLE;
        bool isMsaa = vd->m_nSampleCount > 1;
        if (isMsaa) {
            // Resolve ONLY this eye's sub-rectangle (eyeInW x eyeInH) instead of resolving the 2WxH stereo atlas twice!
            if (!ensureMsaaResolveTarget(eEye, eyeInW, eyeInH)) {
                return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
            }
            srcDs = gSt.msaaResDs[eEye];
            srcColorView = gSt.msaaResView[eEye];
        } else {
            srcDs = getOrCreateSrcDescriptor(vd->m_nImage, arrayLayer, vd->m_nWidth, vd->m_nHeight, &srcColorView);
            if (srcDs == VK_NULL_HANDLE || srcColorView == VK_NULL_HANDLE) {
                return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
            }
        }

        // Check if depth-guided temporal hold (SGSR v1 or v2) or 2-pass SGSR v2 is active
        bool wantSgsr2 = (gSt.dispMode == DISP_SGSR2 || gSt.dispMode == DISP_SGSR2_SPLIT);
        bool wantDepthHold = wantSgsr2 ||
                             ((gSt.dispMode == DISP_SGSR1 || gSt.dispMode == DISP_SGSR1_SPLIT) && gSt.holdOn);
        const VRTextureDepthInfo_t* depthInfo = nullptr;
        const VRVulkanTextureData_t* depthVd = nullptr;
        uint32_t depthLayer = 0;
        VkFormat depthVkFmt = VK_FORMAT_UNDEFINED;
        VkImageAspectFlags depthBarrierAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        VkImageView depthView = VK_NULL_HANDLE;

        if (wantDepthHold && (nSubmitFlags & kSubmitTextureWithDepth) != 0) {
            if ((nSubmitFlags & kSubmitTextureWithPose) != 0) {
                depthInfo = &reinterpret_cast<const VRTextureWithPoseAndDepth_t*>(pTexture)->depth;
            } else {
                depthInfo = &reinterpret_cast<const VRTextureWithDepth_t*>(pTexture)->depth;
            }
            if (depthInfo && depthInfo->handle) {
                depthVd = reinterpret_cast<const VRVulkanTextureData_t*>(depthInfo->handle);
                if ((nSubmitFlags & kSubmitVulkanTextureWithArrayData) != 0) {
                    const auto* dad = reinterpret_cast<const VRVulkanTextureArrayData_t*>(depthInfo->handle);
                    if (dad->m_unArrayIndex < dad->m_unArraySize) depthLayer = dad->m_unArrayIndex;
                }
                if (depthVd->m_nImage != 0 && depthVd->m_pDevice == vd->m_pDevice &&
                    depthVd->m_nSampleCount <= 1 && depthVd->m_nWidth >= 64 && depthVd->m_nHeight >= 64 &&
                    classifyDepthVkFmt(depthVd->m_nFormat, depthVkFmt, depthBarrierAspect)) {
                    depthView = getOrCreateDepthView(depthVd->m_nImage, depthLayer, depthVd->m_nWidth, depthVd->m_nHeight, depthVkFmt);
                    if (!gSt.loggedDepthInfo && depthView != VK_NULL_HANDLE) {
                        gSt.loggedDepthInfo = true;
                        logMsg("SGSRv2 depth attached: %ux%u fmt=%u flags=0x%x vRange=[%.3f, %.3f] P22=%.4f P23=%.4f",
                               depthVd->m_nWidth, depthVd->m_nHeight, depthVd->m_nFormat, nSubmitFlags,
                               depthInfo->vRange.v[0], depthInfo->vRange.v[1],
                               depthInfo->mProjection.m[2][2], depthInfo->mProjection.m[2][3]);
                    }
                }
            }
        }

        uint32_t mdaTargetW = (eyeInW / 2u >= 64u) ? (eyeInW / 2u) : eyeInW;
        uint32_t mdaTargetH = (eyeInH / 2u >= 64u) ? (eyeInH / 2u) : eyeInH;
        bool fullSgsr2 = wantFullSgsr2Jitter();
        bool useSgsr2 = wantSgsr2 && fullSgsr2 && (depthView != VK_NULL_HANDLE) && ensureSgsr2MdaTarget(eEye, mdaTargetW, mdaTargetH);
        bool useHold = wantDepthHold && !useSgsr2 && !isMsaa && (depthView != VK_NULL_HANDLE) &&
                       (depthVd->m_nWidth == vd->m_nWidth) && (depthVd->m_nHeight == vd->m_nHeight);
        if (!useHold && !useSgsr2) {
            gSt.prevEyeValid[eEye] = false;
        }
        gSt.sgsr2DepthActive = (useHold || useSgsr2);
        if (!useSgsr2) {
            gSt.sgsr2JitterActive = false;
        }

        auto& v = gSt.vk;
        uint32_t slot = gSt.eyeRingIdx[eEye]++ & (kRing - 1u);
        VkCommandBuffer cb = gSt.cmdBufs[eEye][slot];
        VkFence fence = gSt.fences[eEye][slot];
        VkFramebuffer zcFbo = VK_NULL_HANDLE;
        bool useZeroCopy = false;
        uint32_t zcLayer = 0u;
        if (zcBorrowedImg != 0 && !useHold && !useSgsr2) {
            gSt.lastEyeZcImg[eEye] = zcBorrowedImg;
            if (gSt.lastEyeZcImg[0] != 0 && gSt.lastEyeZcImg[0] == gSt.lastEyeZcImg[1]) {
                gSt.zcIsStereoArray = true;
            }
            zcLayer = gSt.zcIsStereoArray ? static_cast<uint32_t>(eEye) : 0u;
            if (getOrCreateZcTarget(zcBorrowedImg, zcLayer, outW, outH, appFmt, zcFbo)) {
                useZeroCopy = true;
                outVkImg = reinterpret_cast<VkImage>(zcBorrowedImg);
                gSt.zeroCopyEyes++;
                if (!gSt.loggedZeroCopy) {
                    gSt.loggedZeroCopy = true;
                    logMsg("Zero-Copy GetSubmitTexture active: direct render into CVRSharedVulkanTexture 0x%llx layer=%u (%ux%u)",
                           static_cast<unsigned long long>(zcBorrowedImg), zcLayer, outW, outH);
                }
            }
        }
        if (!useZeroCopy) {
            if (useHold || useSgsr2 || !gSt.zeroCopyOn) {
                gSt.zcWarmupFrames = 4;
                gSt.lastEyeZcImg[0] = gSt.lastEyeZcImg[1] = 0;
                gSt.zcIsStereoArray = false;
            } else if (eEye == 1 && gSt.zcWarmupFrames > 0) {
                gSt.zcWarmupFrames--;
            }
            if (!ensureInternalOutImages()) {
                return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
            }
            outVkImg = gSt.outImgs[eEye][slot];
        }
        gSt.zeroCopyActive = useZeroCopy;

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
            reg.srcOffset = {hasSubrect ? srcX : 0, hasSubrect ? srcY : 0, 0};
            reg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            reg.dstOffset = {0, 0, 0};
            reg.extent = {eyeInW, eyeInH, 1};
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

        const auto& eg = gSt.eyeGeom[eEye];
        float tanX0 = uFlipped ? eg.tanR : eg.tanL;
        float tanX1 = uFlipped ? eg.tanL : eg.tanR;
        // OpenVR VRTextureBounds_t defines (0,0) at top-left: when vMin=1, vMax=0 (vFlipped=true, e.g. HL2VR),
        // VkImage row 0 (eyeUV.y=0) is bottom (eg.tanD) and row H-1 (eyeUV.y=1) is top (eg.tanU).
        float tanY0 = vFlipped ? eg.tanD : eg.tanU;
        float tanY1 = vFlipped ? eg.tanU : eg.tanD;
        // Angularly constant foveal ROI radius across all render_px choices (1344..2160)
        float roiNorm = fminf(static_cast<float>((gSt.roiLowPx / 4) * 4) / 1536.0f, 1.0f);
        float roiHalfTan = 0.42f * roiNorm * (eg.tanR - eg.tanL);

        if (useHold) {
            // 1-pass Foveated Thin-Feature Persistence + Calm SGSR v1:
            // Zero intermediate MDA pass, zero camera jitter, and reads depth/history ONLY inside the fovea!
            uint32_t prevSlot = (slot + kRing - 1u) & (kRing - 1u);
            VkImage prevOutImg = gSt.outImgs[eEye][prevSlot];
            VkImage depthVkImg = reinterpret_cast<VkImage>(depthVd->m_nImage);

            VkImageMemoryBarrier preBarriers[2] = {};
            preBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            preBarriers[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            preBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            preBarriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            preBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            preBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[0].image = depthVkImg;
            preBarriers[0].subresourceRange = {depthBarrierAspect, 0, 1, depthLayer, 1};

            preBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            preBarriers[1].srcAccessMask = gSt.prevEyeValid[eEye] ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : 0;
            preBarriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            preBarriers[1].oldLayout = gSt.prevEyeValid[eEye] ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            preBarriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            preBarriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[1].image = prevOutImg;
            preBarriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            v.CmdPipelineBarrier(cb,
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, preBarriers);

            VkDescriptorImageInfo diHold[3] = {
                {gSt.linearSampler,  srcColorView,                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {gSt.nearestSampler, depthView,                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {gSt.linearSampler,  gSt.outViews[eEye][prevSlot], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            };
            VkWriteDescriptorSet wrHold = {
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, gSt.dsSgsr2Up[eEye][slot],
                0, 0, 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, diHold, nullptr, nullptr
            };
            v.UpdateDescriptorSets(gSt.vkDevice, 1, &wrHold, 0, nullptr);

            HmdMatrix34_t hmdPose = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
            bool poseValid = false;
            int poseSrc = 0;
            float subDet = 0.0f, waitDet = 0.0f;
            if ((nSubmitFlags & kSubmitTextureWithPose) != 0) {
                const HmdMatrix34_t& cand = reinterpret_cast<const VRTextureWithPose_t*>(pTexture)->mDeviceToAbsoluteTracking;
                if (isRigidPose34(cand, 10000.0f, &subDet)) {
                    hmdPose = cand;
                    poseValid = true;
                    poseSrc = 1;
                }
            }
            if (!poseValid && gSt.hasWaitHmdPose && isRigidPose34(gSt.lastWaitHmdPose, 10000.0f, &waitDet)) {
                hmdPose = gSt.lastWaitHmdPose;
                poseValid = true;
                poseSrc = 2;
            }

            bool activeHold = wantSgsr2 || gSt.holdOn;
            bool forceReset = !activeHold || ((nSubmitFlags & kSubmitFrameDiscontinuity) != 0) || !poseValid;
            float uvCols[16] = {};
            bool revZ = false;
            float resetVal = 0.0f, invZ0 = 0.0f, invZ1 = 0.0f, rotPx = 0.0f;
            computeUvToPrevUv(eEye, hmdPose, *depthInfo, tanX0, tanX1, tanY0, tanY1,
                              0.0f, 0.0f, eyeInW, eyeInH, forceReset, uvCols, revZ, resetVal, &invZ0, &invZ1, &rotPx);

            // Experiment 18 binocular head-turn + controller stick locomotion/strafe veto:
            // Keep hold active across standing VR sway (< 3.4 px/frame); cut instantly on stick or deliberate head turns!
            bool locoMoving = (gSt.locoCooldownFrames > 0);
            if (eEye == 0) {
                if (forceReset || resetVal > 0.5f || rotPx >= 3.40f || locoMoving) {
                    gSt.holdQuietFrames = 0;
                } else if (gSt.holdQuietFrames < 1000u) {
                    gSt.holdQuietFrames++;
                }
                if (gSt.holdQuietFrames == 0u)      gSt.holdRecoveryStage = 0;
                else if (gSt.holdQuietFrames == 1u) gSt.holdRecoveryStage = 2;
                else                                gSt.holdRecoveryStage = 3;
                if ((gSt.frames % 450u) == 60u) {
                    logMsg("HoldPose frame=%llu src=%d subDet=%.4f rotPx=%.3f loco=%d quiet=%u stage=%d",
                           static_cast<unsigned long long>(gSt.frames), poseSrc, subDet, rotPx,
                           gSt.locoCooldownFrames, gSt.holdQuietFrames, gSt.holdRecoveryStage);
                }
            } else {
                if (forceReset || resetVal > 0.5f || rotPx >= 3.40f || locoMoving) {
                    gSt.holdQuietFrames = 0;
                    gSt.holdRecoveryStage = 0;
                }
                if (gSt.locoCooldownFrames > 0) gSt.locoCooldownFrames--;
            }

            Sgsr1HoldPush pcHold = {};
            auto packRow = [&](float dst[4], int row) {
                dst[0] = uvCols[row];
                dst[1] = uvCols[4 + row];
                dst[2] = uvCols[8 + row];
                dst[3] = uvCols[12 + row];
                if (revZ) {
                    dst[3] += dst[2];
                    dst[2] = -dst[2];
                }
            };
            packRow(pcHold.rowU, 0);
            packRow(pcHold.rowV, 1);
            packRow(pcHold.rowW, 3);
            pcHold.subRect[0] = hasSubrect ? srcX : 0;
            pcHold.subRect[1] = hasSubrect ? srcY : 0;
            pcHold.subRect[2] = static_cast<int32_t>(eyeInW);
            pcHold.subRect[3] = static_cast<int32_t>(eyeInH);
            pcHold.sizes[0]   = static_cast<int32_t>(vd->m_nWidth);
            pcHold.sizes[1]   = static_cast<int32_t>(vd->m_nHeight);
            pcHold.sizes[2]   = static_cast<int32_t>(outW);
            pcHold.sizes[3]   = static_cast<int32_t>(outH);
            pcHold.tangents[0] = tanX0;
            pcHold.tangents[1] = tanX1;
            pcHold.tangents[2] = tanY0;
            pcHold.tangents[3] = tanY1;
            float egx = eg.R[0] * eyeGazeTanX + eg.R[3] * eyeGazeTanY - eg.R[6];
            float egy = eg.R[1] * eyeGazeTanX + eg.R[4] * eyeGazeTanY - eg.R[7];
            float egz = eg.R[2] * eyeGazeTanX + eg.R[5] * eyeGazeTanY - eg.R[8];
            float invGazeLen = 1.0f / sqrtf(fmaxf(egx * egx + egy * egy + egz * egz, 1e-8f));
            pcHold.forwardRoi[0] = -egx * invGazeLen;
            pcHold.forwardRoi[1] = -egy * invGazeLen;
            pcHold.forwardRoi[2] = -egz * invGazeLen;
            pcHold.forwardRoi[3] = roiHalfTan;
            pcHold.invZ0 = invZ0;
            pcHold.invZ1 = invZ1;
            pcHold.sharpness = gSt.sharpness;
            int holdStageBits = activeHold ? (gSt.holdRecoveryStage & 3) : 0;
            bool isSplitHold = (gSt.dispMode == DISP_SGSR1_SPLIT || gSt.dispMode == DISP_SGSR2_SPLIT);
            pcHold.modeFlags = (gSt.hudOn ? 16 : 0) |
                               (isSplitHold ? 512 : 0) |
                               (isSrgb ? 2048 : 0) |
                               (hasSubrect ? 4096 : 0) |
                               (gSt.fxaaOn ? 8192 : 0) |
                               ((resetVal > 0.5f) ? 16384 : 0) |
                               (wantSgsr2 ? 32768 : 0) |
                               (holdStageBits << 16);

            VkRenderPassBeginInfo rpHoldBi = {
                VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
                gSt.renderPass, gSt.outFbos[eEye][slot], {{0, 0}, {outW, outH}}, 0, nullptr
            };
            v.CmdBeginRenderPass(cb, &rpHoldBi, VK_SUBPASS_CONTENTS_INLINE);
            v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.pipeSgsr1Hold);
            v.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.plSgsr1Hold, 0, 1, &gSt.dsSgsr2Up[eEye][slot], 0, nullptr);
            VkViewport vpHold = {0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
            VkRect2D scHold = {{0, 0}, {outW, outH}};
            v.CmdSetViewport(cb, 0, 1, &vpHold);
            v.CmdSetScissor(cb, 0, 1, &scHold);
            v.CmdPushConstants(cb, gSt.plSgsr1Hold, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pcHold), &pcHold);
            v.CmdDraw(cb, 3, 1, 0, 0);
            v.CmdEndRenderPass(cb);

            VkImageMemoryBarrier postBarriers[2] = {preBarriers[0], preBarriers[1]};
            postBarriers[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            postBarriers[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            postBarriers[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            postBarriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

            postBarriers[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            postBarriers[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            postBarriers[1].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            postBarriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            v.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, postBarriers);
        } else if (useSgsr2) {
            uint32_t prevSlot = (slot + kRing - 1u) & (kRing - 1u);
            VkImage prevOutImg = gSt.outImgs[eEye][prevSlot];
            VkImage depthVkImg = reinterpret_cast<VkImage>(depthVd->m_nImage);

            VkImageMemoryBarrier preBarriers[2] = {};
            preBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            preBarriers[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            preBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            preBarriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            preBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            preBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[0].image = depthVkImg;
            preBarriers[0].subresourceRange = {depthBarrierAspect, 0, 1, depthLayer, 1};

            preBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            preBarriers[1].srcAccessMask = gSt.prevEyeValid[eEye] ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : 0;
            preBarriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            preBarriers[1].oldLayout = gSt.prevEyeValid[eEye] ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            preBarriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            preBarriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[1].image = prevOutImg;
            preBarriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            v.CmdPipelineBarrier(cb,
                                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, preBarriers);

            // Update fence-protected descriptor sets for Pass 1 (half-res Convert) and Pass 2 (single-MRT Upscale)
            VkDescriptorImageInfo diDepth = {gSt.nearestSampler, depthView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo diUp[3] = {
                {gSt.linearSampler, srcColorView,                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {gSt.linearSampler, gSt.mdaViews[eEye],            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {gSt.linearSampler, gSt.outViews[eEye][prevSlot],  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            };
            VkWriteDescriptorSet writes[2] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, gSt.dsSgsr2Conv[eEye][slot], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diDepth, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, gSt.dsSgsr2Up[eEye][slot],   0, 0, 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, diUp,     nullptr, nullptr},
            };
            v.UpdateDescriptorSets(gSt.vkDevice, 2, writes, 0, nullptr);

            HmdMatrix34_t hmdPose = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
            bool sgsr2PoseOk = false;
            if ((nSubmitFlags & kSubmitTextureWithPose) != 0) {
                const HmdMatrix34_t& cand = reinterpret_cast<const VRTextureWithPose_t*>(pTexture)->mDeviceToAbsoluteTracking;
                if (isRigidPose34(cand, 10000.0f)) {
                    hmdPose = cand;
                    sgsr2PoseOk = true;
                }
            }
            if (!sgsr2PoseOk && gSt.hasWaitHmdPose && isRigidPose34(gSt.lastWaitHmdPose, 10000.0f)) {
                hmdPose = gSt.lastWaitHmdPose;
            }

            // Match submitted pTexture->mDeviceToAbsoluteTracking against BOTH renderPose and gamePose
            // (Source Engine mat_queue_mode 2 submits pGamePoseArray[0], while immediate apps submit pRenderPoseArray[0]!)
            float jx = 0.0f, jy = 0.0f;
            float bestPoseErr = 1e9f;
            int bestRingIdx = -1;
            bool matchedGame = false;
            for (int step = 0; step < 32; step++) {
                int i = (static_cast<int>(gSt.poseRingNext) - 1 - step) & 31;
                if (!gSt.poseRing[i].valid) continue;
                float errR = poseMaxDiff(hmdPose, gSt.poseRing[i].renderPose);
                if (errR < bestPoseErr) {
                    bestPoseErr = errR;
                    bestRingIdx = i;
                    matchedGame = false;
                }
                if (gSt.poseRing[i].hasGamePose) {
                    float errG = poseMaxDiff(hmdPose, gSt.poseRing[i].gamePose);
                    if (errG < bestPoseErr) {
                        bestPoseErr = errG;
                        bestRingIdx = i;
                        matchedGame = true;
                    }
                }
            }
            if (bestRingIdx >= 0 && bestPoseErr < 1e-6f) {
                int useIdx = (bestRingIdx + gSt.jitterRingOff) & 31;
                if (!gSt.poseRing[useIdx].valid) useIdx = bestRingIdx;
                jx = (uFlipped ? -1.0f : 1.0f) * gSt.poseRing[useIdx].jx * gSt.jitterSignX;
                jy = (vFlipped ? -1.0f : 1.0f) * gSt.poseRing[useIdx].jy * gSt.jitterSignY;
                gSt.sgsr2JitterActive = (fabsf(jx) + fabsf(jy) > 1e-4f);
                if (eEye == 0 && gSt.sgsr2Submits[0] >= 8) gSt.jitExactMatches++;
                if (!gSt.loggedJitterStatus && gSt.sgsr2Submits[eEye] >= 14 &&
                    (gSt.sgsr2JitterActive || (gSt.jitterSignX == 0.0f && gSt.jitterSignY == 0.0f))) {
                    gSt.loggedJitterStatus = true;
                    logMsg("SGSRv2 pose-matched jitter active: matchedGame=%d poseErr=%.6f ringOff=%d sx=%.0f sy=%.0f waitCalls=%llu projMatCalls=%llu submits=%llu held=%llu jx=%.3f jy=%.3f",
                           matchedGame ? 1 : 0, bestPoseErr, gSt.jitterRingOff, gSt.jitterSignX, gSt.jitterSignY,
                           static_cast<unsigned long long>(gSt.waitPoseCalls),
                           static_cast<unsigned long long>(gSt.projMatCalls),
                           static_cast<unsigned long long>(gSt.sgsr2Submits[0]),
                           static_cast<unsigned long long>(gSt.jitHeldWaits), jx, jy);
                }
            } else {
                gSt.sgsr2JitterActive = false;
                if (eEye == 0 && gSt.sgsr2Submits[0] >= 8) gSt.jitMisses++;
                if (!gSt.loggedJitterStatus && gSt.sgsr2Submits[eEye] >= 14) {
                    gSt.loggedJitterStatus = true;
                    logMsg("SGSRv2 pose-match missed: bestPoseErr=%.6f waitCalls=%llu projMatCalls=%llu",
                           bestPoseErr,
                           static_cast<unsigned long long>(gSt.waitPoseCalls),
                           static_cast<unsigned long long>(gSt.projMatCalls));
                }
            }
            gSt.sgsr2Submits[eEye]++;
            gSt.activeJitterX[eEye] = jx;
            gSt.activeJitterY[eEye] = jy;

            bool forceReset = ((nSubmitFlags & kSubmitFrameDiscontinuity) != 0);
            float uvCols[16] = {};
            bool revZ = false;
            float resetVal = 0.0f;
            computeUvToPrevUv(eEye, hmdPose, *depthInfo, tanX0, tanX1, tanY0, tanY1,
                              jx, jy, eyeInW, eyeInH, forceReset, uvCols, revZ, resetVal);

            // Depth sub-rectangle: match stereo-atlas crop if depth has same 2WxH layout, else full per-eye depth
            int32_t dSubX = 0, dSubY = 0;
            uint32_t dSubW = depthVd->m_nWidth, dSubH = depthVd->m_nHeight;
            if (hasSubrect && depthVd->m_nWidth == vd->m_nWidth && depthVd->m_nHeight == vd->m_nHeight) {
                dSubX = srcX;
                dSubY = srcY;
                dSubW = eyeInW;
                dSubH = eyeInH;
            }

            // Pass 1: half-res sgsr2_convert.frag -> mdaImgs[eEye] (mdaTargetW x mdaTargetH RGBA16F)
            VkRenderPassBeginInfo rpConvBi = {
                VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
                gSt.rpSgsr2Conv, gSt.mdaFbos[eEye], {{0, 0}, {mdaTargetW, mdaTargetH}}, 0, nullptr
            };
            v.CmdBeginRenderPass(cb, &rpConvBi, VK_SUBPASS_CONTENTS_INLINE);
            v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.pipeSgsr2Conv);
            v.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.plSgsr2Conv, 0, 1, &gSt.dsSgsr2Conv[eEye][slot], 0, nullptr);
            VkViewport vpConv = {0.0f, 0.0f, static_cast<float>(mdaTargetW), static_cast<float>(mdaTargetH), 0.0f, 1.0f};
            VkRect2D scConv = {{0, 0}, {mdaTargetW, mdaTargetH}};
            v.CmdSetViewport(cb, 0, 1, &vpConv);
            v.CmdSetScissor(cb, 0, 1, &scConv);

            Sgsr2ConvertPush pcConv = {};
            memcpy(pcConv.uvToPrevUv, uvCols, sizeof(uvCols));
            pcConv.depthTexW = static_cast<int32_t>(depthVd->m_nWidth);
            pcConv.depthTexH = static_cast<int32_t>(depthVd->m_nHeight);
            pcConv.subX = dSubX;
            pcConv.subY = dSubY;
            pcConv.subW = static_cast<int32_t>(dSubW);
            pcConv.subH = static_cast<int32_t>(dSubH);
            pcConv.cameraFovHor = 0.5f * fabsf(eg.tanR - eg.tanL);
            pcConv.flags = revZ ? 1 : 0;
            pcConv.unjitOffX = -jx / static_cast<float>(eyeInW);
            pcConv.unjitOffY = -jy / static_cast<float>(eyeInH);
            pcConv.outMdaW = static_cast<int32_t>(mdaTargetW);
            pcConv.outMdaH = static_cast<int32_t>(mdaTargetH);
            v.CmdPushConstants(cb, gSt.plSgsr2Conv, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pcConv), &pcConv);
            v.CmdDraw(cb, 3, 1, 0, 0);
            v.CmdEndRenderPass(cb);

            // Pass 2: single-attachment sgsr2_upscale.frag -> outImgs[eEye][slot] (full Adreno GMEM tiles!)
            VkRenderPassBeginInfo rpUpBi = {
                VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
                gSt.renderPass, gSt.outFbos[eEye][slot], {{0, 0}, {outW, outH}}, 0, nullptr
            };
            v.CmdBeginRenderPass(cb, &rpUpBi, VK_SUBPASS_CONTENTS_INLINE);
            v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.pipeSgsr2Up);
            v.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.plSgsr2Up, 0, 1, &gSt.dsSgsr2Up[eEye][slot], 0, nullptr);
            VkViewport vpUp = {0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
            VkRect2D scUp = {{0, 0}, {outW, outH}};
            v.CmdSetViewport(cb, 0, 1, &vpUp);
            v.CmdSetScissor(cb, 0, 1, &scUp);

            float sx = static_cast<float>(outW) / static_cast<float>(eyeInW);
            float areaScale = (static_cast<float>(outW) * static_cast<float>(outH)) /
                              (static_cast<float>(eyeInW) * static_cast<float>(eyeInH));
            float sy = powf(areaScale, 3.0f);
            if (sy > 20.0f) sy = 20.0f;

            Sgsr2UpscalePush pcUp = {
                isMsaa ? static_cast<int32_t>(eyeInW) : static_cast<int32_t>(vd->m_nWidth),
                isMsaa ? static_cast<int32_t>(eyeInH) : static_cast<int32_t>(vd->m_nHeight),
                (hasSubrect && !isMsaa) ? srcX : 0,
                (hasSubrect && !isMsaa) ? srcY : 0,
                static_cast<int32_t>(eyeInW), static_cast<int32_t>(eyeInH),
                static_cast<int32_t>(outW), static_cast<int32_t>(outH),
                jx, jy, sx, sy,
                0.15f, resetVal, gSt.sharpness,
                (gSt.hudOn ? 16 : 0) |
                ((gSt.compareMode & 3) << 7) |
                ((gSt.dispMode == DISP_SGSR2_SPLIT) ? 512 : 0) |
                (isSrgb ? 2048 : 0),
                tanX0, tanX1, tanY0, tanY1,
                eg.R[0], eg.R[1], eg.R[2],
                eg.R[3], eg.R[4], eg.R[5],
                eg.R[6], eg.R[7], eg.R[8],
                roiHalfTan
            };
            v.CmdPushConstants(cb, gSt.plSgsr2Up, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pcUp), &pcUp);
            v.CmdDraw(cb, 3, 1, 0, 0);
            v.CmdEndRenderPass(cb);

            VkImageMemoryBarrier postBarriers[2] = {preBarriers[0], preBarriers[1]};
            postBarriers[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            postBarriers[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            postBarriers[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            postBarriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

            postBarriers[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            postBarriers[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            postBarriers[1].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            postBarriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            v.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, postBarriers);
        } else {
            int32_t effMode = wantSgsr2 ? ((gSt.dispMode == DISP_SGSR2_SPLIT) ? DISP_SGSR1_SPLIT : DISP_SGSR1)
                                        : gSt.dispMode;
            VkRenderPass activeRp   = useZeroCopy ? gSt.zcRenderPass : gSt.renderPass;
            VkFramebuffer activeFbo = useZeroCopy ? zcFbo            : gSt.outFbos[eEye][slot];
            VkRenderPassBeginInfo rpBi = {
                VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
                activeRp, activeFbo, {{0, 0}, {outW, outH}}, 0, nullptr
            };
            v.CmdBeginRenderPass(cb, &rpBi, VK_SUBPASS_CONTENTS_INLINE);
            v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.pipeline);
            v.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.plGfx, 0, 1, &srcDs, 0, nullptr);

            VkViewport vp = {0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
            VkRect2D scis = {{0, 0}, {outW, outH}};
            v.CmdSetViewport(cb, 0, 1, &vp);
            v.CmdSetScissor(cb, 0, 1, &scis);

            bool shaderSubrect = hasSubrect && !isMsaa;
            int32_t shaderInW = isMsaa ? static_cast<int32_t>(eyeInW) : static_cast<int32_t>(vd->m_nWidth);
            int32_t shaderInH = isMsaa ? static_cast<int32_t>(eyeInH) : static_cast<int32_t>(vd->m_nHeight);
            int32_t flags = (effMode & 15) |
                            (gSt.hudOn ? 16 : 0) |
                            ((gSt.compareMode & 3) << 7) |
                            (isSrgb ? 2048 : 0) |
                            (shaderSubrect ? 4096 : 0) |
                            (gSt.fxaaOn ? 8192 : 0) |
                            (gSt.eyeTrackActive ? 16384 : 0);
            PushUnpack pc = {
                shaderInW, shaderInH,
                static_cast<int32_t>(outW), static_cast<int32_t>(outH),
                shaderSubrect ? srcX : 0,
                shaderSubrect ? srcY : 0,
                shaderSubrect ? static_cast<int32_t>(eyeInW) : static_cast<int32_t>(outW),
                shaderSubrect ? static_cast<int32_t>(eyeInH) : static_cast<int32_t>(outH),
                eyeGazeTanX, eyeGazeTanY, 0, flags,
                tanX0, tanX1, tanY0, tanY1,
                eg.R[0], eg.R[1], eg.R[2],
                eg.R[3], eg.R[4], eg.R[5],
                eg.R[6], eg.R[7], eg.R[8],
                roiHalfTan, gSt.sharpness
            };
            v.CmdPushConstants(cb, gSt.plGfx, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
            v.CmdDraw(cb, 3, 1, 0, 0);
            v.CmdEndRenderPass(cb);
        }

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
    memcpy(modTexStorage, pTexture, copyBytes);
    auto* modTex = reinterpret_cast<Texture_t*>(modTexStorage);
    modTex->handle = &outVd;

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
        gSt.sysObj = nullptr;
        gSt.sysVer = 0;
        gSt.sys026Obj = nullptr;
        gSt.sys026EyeTrackFn = nullptr;
        gSt.triedSys026 = false;
        gSt.eyeTrackHwValid = false;
        gSt.eyeTrackActive = false;
        gSt.eyeBlinkHoldFrames = 0;
        gSt.compObj = nullptr;
        gSt.compVer = 0;
        gSt.inputObj = nullptr;
        gSt.locoHandleCount = 0;
        gSt.locoCooldownFrames = 0;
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
        int ver = atoi(pchNameAndVersion + 10);
        void** vptr = *reinterpret_cast<void***>(iface);
        if (vptr && vptr != gSt.hookSysVtbl && ver >= gSt.sysVer) {
            gSt.sysObj = iface;
            gSt.sysVer = ver;
            gSt.eyeGeom[0].valid = false;
            gSt.eyeGeom[1].valid = false;
            memcpy(gSt.origSysVtbl, vptr, sizeof(gSt.origSysVtbl));
            memcpy(gSt.hookSysVtbl, vptr, sizeof(gSt.hookSysVtbl));
            gSt.hookSysVtbl[0] = reinterpret_cast<void*>(&hook_SysGetRecommendedRenderTargetSize);
            gSt.hookSysVtbl[1] = reinterpret_cast<void*>(&hook_SysGetProjectionMatrix);
            gSt.hookSysVtbl[2] = reinterpret_cast<void*>(&hook_SysGetProjectionRaw);
            *reinterpret_cast<void***>(iface) = gSt.hookSysVtbl;
            logMsg("Hooked %s (%p) sysVer=%d", pchNameAndVersion, iface, gSt.sysVer);
        }
    } else if (strncmp(pchNameAndVersion, "IVRCompositor_", 14) == 0) {
        int ver = atoi(pchNameAndVersion + 14);
        if (ver >= 15) {
            void** vptr = *reinterpret_cast<void***>(iface);
            if (vptr && vptr != gSt.hookCompVtbl) {
                gSt.compObj = iface;
                gSt.compVer = ver;
                gSt.compSubmitSlot = (ver >= 29) ? 6 : 5;
                memcpy(gSt.origCompVtbl, vptr, sizeof(gSt.origCompVtbl));
                memcpy(gSt.hookCompVtbl, vptr, sizeof(gSt.hookCompVtbl));
                gSt.hookCompVtbl[2] = reinterpret_cast<void*>(&hook_CompositorWaitGetPoses);
                gSt.hookCompVtbl[gSt.compSubmitSlot] = reinterpret_cast<void*>(&hook_CompositorSubmit);
                *reinterpret_cast<void***>(iface) = gSt.hookCompVtbl;
                logMsg("Hooked %s (%p) submitSlot=%d", pchNameAndVersion, iface, gSt.compSubmitSlot);
            }
        }
    } else if (strncmp(pchNameAndVersion, "IVRInput_", 9) == 0) {
        int ver = atoi(pchNameAndVersion + 9);
        if (ver >= 4) {
            void** vptr = *reinterpret_cast<void***>(iface);
            if (vptr && vptr != gSt.hookInputVtbl) {
                gSt.inputObj = iface;
                size_t nSlots = (ver >= 11) ? 36u : ((ver == 10) ? 32u : 28u);
                memset(gSt.origInputVtbl, 0, sizeof(gSt.origInputVtbl));
                memset(gSt.hookInputVtbl, 0, sizeof(gSt.hookInputVtbl));
                memcpy(gSt.origInputVtbl, vptr, nSlots * sizeof(void*));
                memcpy(gSt.hookInputVtbl, vptr, nSlots * sizeof(void*));
                gSt.hookInputVtbl[2] = reinterpret_cast<void*>(&hook_InputGetActionHandle);
                gSt.hookInputVtbl[5] = reinterpret_cast<void*>(&hook_InputGetDigitalActionData);
                gSt.hookInputVtbl[6] = reinterpret_cast<void*>(&hook_InputGetAnalogActionData);
                *reinterpret_cast<void***>(iface) = gSt.hookInputVtbl;
                logMsg("Hooked %s (%p) slots=%zu", pchNameAndVersion, iface, nSlots);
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
