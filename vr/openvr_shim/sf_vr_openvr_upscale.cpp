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
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "../core/config_schema.h"
#include "../core/eye_geometry.h"
#include "../core/gaze_filter.h"
#include "../core/upscale_params.h"
#include "sf_vr_shared_gaze.h"
#include "sgsr2_composite_frag_spv.h"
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
    DISP_CRISP       = 13,
    DISP_CRISP_SPLIT = 14,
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

static uint64_t nowMonoNs() {
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static double nowMs() {
    return static_cast<double>(nowMonoNs()) * 1e-6;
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

#pragma pack(push, 4)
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
#pragma pack(pop)

static_assert(sizeof(VRVulkanTextureData_t) == 60, "VRVulkanTextureData_t Linux #pragma pack(4) ABI mismatch");
static_assert(sizeof(VRVulkanTextureArrayData_t) == 68, "VRVulkanTextureArrayData_t Linux #pragma pack(4) ABI mismatch");

static constexpr int32_t kSubmitLensDistortionAlreadyApplied = 1;
static constexpr int32_t kSubmitTextureWithPose              = 8;
static constexpr int32_t kSubmitTextureWithDepth             = 16;
static constexpr int32_t kSubmitFrameDiscontinuity           = 32;
static constexpr int32_t kSubmitVulkanTextureWithArrayData   = 64;

// Shared compile-time-checked push-constant layouts from vr/core/upscale_params.h
using PushUnpack         = SfPushUpscaleGfx;
using Sgsr2ConvertPush   = SfSgsr2ConvertPush;
using Sgsr2UpscalePush   = SfSgsr2UpscalePush;
using Sgsr2CompositePush = SfSgsr2CompositePush;

// --- Dynamic Vulkan function table ---

struct VkDispatch {
    bool ready = false;
    PFN_vkGetInstanceProcAddr               GetInstanceProcAddr = nullptr;
    PFN_vkGetDeviceProcAddr                 GetDeviceProcAddr = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties = nullptr;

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
    v.GetPhysicalDeviceFormatProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(
        v.GetInstanceProcAddr(inst, "vkGetPhysicalDeviceFormatProperties"));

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

static float parseFloatSimple(const char* s) { return sfParseFloat(s); }
static float normalizeRenderScale(float s) { return sfNormalizeRenderScale(s); }

static bool detectCmdlineContains(const char* needle) {
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[1024] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    for (ssize_t i = 0; i < n; ++i) {
        if (buf[i] == '\0') buf[i] = ' ';
    }
    buf[n] = '\0';
    return strstr(buf, needle) != nullptr;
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
    int32_t     engineProfile = SF_ENGINE_GENERIC;
    bool        sgsr2PipesReady = false;
    bool        sgsr2PipesFailed = false;
    bool        hudOn = false;
    bool        fxaaOn = true;
    bool        zeroCopyOn = false;
    bool        zeroCopyActive = false;
    bool        loggedZeroCopy = false;
    uint64_t    zeroCopyEyes = 0;
    bool        affinityOn = true;
    bool        affinityApplied = false;
    int32_t     pinnedSubmitTid = 0;
    int32_t     uclampOverride = -1;  // -1 = default 0 (avoids 95 C Qualcomm LMH thermal throttle), 0..1024 = explicit override
    uint32_t    affinityScanCount = 0;
    double      lastAffinityScanMs = 0.0;
    int32_t     mainTid = 0;
    int32_t     submitTid = 0;
    int32_t     roiLowPx = 616;
    float       sharpness = 0.45f;
    char        liveFilePath[256] = {};
    char        telemetryFilePath[256] = {};
    char        gazeBrokerPath[256] = {};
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

    int32_t     eyeTrackMode = 0;       // 0 = off, 1 = live trusted broker / IVRSystem_026 slot 35, 2 = synthetic override
    float       synthGazeX = 0.0f;      // [-1..1] clip NDC override when eyetrack=2
    float       synthGazeY = 0.0f;
    bool        eyeTrackHwValid = false;
    bool        eyeTrackActive = false;
    bool        gazeForceNeutral = false;
    float       gazeProtectTanBonus = 0.0f;
    uint8_t     lastBrokerEpochLo = 0u;
    bool        hasBrokerEpoch = false;
    int32_t     eyeBlinkHoldFrames = 0;
    HmdVector2  gazeNdc[2] = {{{0.0f, 0.0f}}, {{0.0f, 0.0f}}};
    float       curGazeHeadTanX[2] = {0.0f, 0.0f};
    float       curGazeHeadTanY[2] = {0.0f, 0.0f};
    float       prevGazeHeadTanX[2] = {0.0f, 0.0f};
    float       prevGazeHeadTanY[2] = {0.0f, 0.0f};
    float       filtGazeHeadTanX = 0.0f;
    float       filtGazeHeadTanY = 0.0f;
    bool        hasFiltGaze = false;
    bool        lastEyeUFlip[2] = {false, false};
    bool        lastEyeVFlip[2] = {false, false};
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
    int         compClearSlot = 8;
    int         compHandoffSlot = 9;
    void*       origCompVtbl[kMaxVtblSlots] = {};
    void*       hookCompVtbl[kMaxVtblSlots] = {};
    void*       comp029Obj = nullptr;
    void*       comp029GetSubmitTexFn = nullptr;
    void*       comp029SubmitFn = nullptr;
    bool        triedComp029 = false;

    struct ProjJitterSlot {
        float         jx = 0.0f;
        float         jy = 0.0f;
        bool          jittered = false;
        bool          valid = false;
        bool          resync = false;
        bool          hasWaitPose = false;
        HmdMatrix34_t waitPose = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    };
    EyeGeometry     eyeGeom[2] = {};
    HmdMatrix34_t   lastWaitHmdPose = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    bool            hasWaitHmdPose = false;
    float           appNearZ = 0.07f;
    float           appFarZ = 500.0f;
    uint64_t        sgsr2Submits[2] = {};
    uint32_t        sgsr2WarmupLeft = 8;
    uint32_t        haltonPhaseIdx = 0;
    float           curFrameJx = 0.0f;
    float           curFrameJy = 0.0f;
    bool            curFrameJittered = false;
    float           jitterSignX = 1.0f;
    float           jitterSignY = 1.0f;
    int             jitterRingOff = 0;
    ProjJitterSlot  projFifo[32] = {};
    ProjJitterSlot  latchedSubmitJit = {};
    uint64_t        projFifoWrite = 0;
    uint64_t        projFifoRead = 0;
    uint64_t        totalStereoSubmits = 0;
    uint64_t        handoffsSinceSubmit = 0;
    uint64_t        lastProjWaitSeq = ~0ull;
    double          lastProjFrameMs = 0.0;
    int             lastProjEye = -1;
    uint64_t        waitPoseCalls = 0;
    uint64_t        projMatCalls = 0;
    uint64_t        jitExactMatches = 0;
    uint64_t        jitMisses = 0;
    uint64_t        jitHeldWaits = 0;
    bool            loggedJitterStatus = false;

    // Per-eye temporal state for SGSR v2
    bool          prevEyeValid[2] = {};
    uint8_t       prevPoseSrc[2] = {};
    float         prevEyeToWorld[2][12] = {};
    float         prevTanX0[2] = {}, prevTanX1[2] = {}, prevTanY0[2] = {}, prevTanY1[2] = {};

    // Vulkan pipeline & ring-buffered output resources
    VkDispatch            vk = {};
    VkDevice              vkDevice = VK_NULL_HANDLE;
    VkPhysicalDevice      vkPhys = VK_NULL_HANDLE;
    uint32_t              queueFamily = 0;
    VkFormat              outAppFmt = VK_FORMAT_UNDEFINED;
    bool                  isSrgb = false;
    uint32_t              inW = 0, inH = 0;
    uint32_t              inSamples = 1;
    uint32_t              outW = 0, outH = 0;
    uint32_t              submittedW = 0, submittedH = 0;

    VkSampler             linearSampler = VK_NULL_HANDLE;
    VkSampler             nearestSampler = VK_NULL_HANDLE;
    VkShaderModule        modVert = VK_NULL_HANDLE;
    VkShaderModule        modFrag = VK_NULL_HANDLE;
    VkShaderModule        modSgsr2Conv = VK_NULL_HANDLE;
    VkShaderModule        modSgsr2Up = VK_NULL_HANDLE;
    VkShaderModule        modSgsr2Comp = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslGfx = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslSgsr2Conv = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslSgsr2Up = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslSgsr2Comp = VK_NULL_HANDLE;
    VkPipelineLayout      plGfx = VK_NULL_HANDLE;
    VkPipelineLayout      plSgsr2Conv = VK_NULL_HANDLE;
    VkPipelineLayout      plSgsr2Up = VK_NULL_HANDLE;
    VkPipelineLayout      plSgsr2Comp = VK_NULL_HANDLE;
    VkRenderPass          renderPass = VK_NULL_HANDLE;
    VkRenderPass          zcRenderPass = VK_NULL_HANDLE;
    VkRenderPass          rpSgsr2Conv = VK_NULL_HANDLE;
    VkRenderPass          rpSgsr2Hist = VK_NULL_HANDLE;
    VkPipeline            pipeline = VK_NULL_HANDLE;
    VkPipeline            pipePeriphBilinear = VK_NULL_HANDLE;
    VkPipeline            pipeFoveaSgsr1 = VK_NULL_HANDLE;
    VkPipeline            pipeFoveaCrisp = VK_NULL_HANDLE;
    VkPipeline            pipeFoveaCatmull = VK_NULL_HANDLE;
    VkPipeline            pipeSgsr2Conv = VK_NULL_HANDLE;
    VkPipeline            pipeSgsr2Up = VK_NULL_HANDLE;
    VkPipeline            pipeSgsr2Periph = VK_NULL_HANDLE;
    VkPipeline            pipeSgsr2Fovea = VK_NULL_HANDLE;
    VkDescriptorPool      descPool = VK_NULL_HANDLE;
    VkCommandPool         cmdPool = VK_NULL_HANDLE;

    VkImage               outImgs[2][kRing] = {};
    VkDeviceMemory        outMems[2][kRing] = {};
    VkImageView           outViews[2][kRing] = {};
    VkFramebuffer         outFbos[2][kRing] = {};
    VkCommandBuffer       cmdBufs[2][kRing] = {};
    VkFence               fences[2][kRing] = {};
    VkDescriptorSet       dsSgsr2Conv[2][kRing] = {};
    VkDescriptorSet       dsSgsr2Up[2][kRing] = {};
    VkDescriptorSet       dsSgsr2Comp[2][kRing] = {};
    uint32_t              eyeRingIdx[2] = {};

    // SGSR v2 10-bit perceptual foveal ping-pong history (rendered only on scFovea) + half-res MotionDepthClip
    VkFormat              histFmt = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    bool                  sgsr2HistReady = false;
    uint32_t              histParity[2] = {};
    bool                  histLayoutReady[2][2] = {};
    VkImage               histImgs[2][2] = {};
    VkDeviceMemory        histMems[2][2] = {};
    VkImageView           histViews[2][2] = {};
    VkFramebuffer         histFbos[2][2] = {};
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
    uint64_t              lastAppSubmitImg[2] = {0, 0};
    uint64_t              submitRingImgs[kSfVrSharedGazeRingSlots] = {};
    uint32_t              submitRingCursor = 0u;
    bool                  lastSubmitIsSbs = false;
    bool                  zcIsStereoArray = false;
    uint32_t              zcWarmupFrames = 4;
    bool                  internalOutReady = false;
};

static OpenVrState gSt = {};
static SfVrSharedGazeState gSharedGaze = {
    kSfVrSharedGazeMagic, 0u, {0.5f, 0.5f}, {0.5f, 0.5f}, 0.30f,
    0u, 0u, kSfVrSharedGazeVersion, 0u, 0ull, 0u, 0u, 0u, {0ull, 0ull}
};

__attribute__((constructor))
static void initSharedGazeEnv() {
    char addrBuf[48] = {};
    sfFormatVrSharedGazeEnv(addrBuf, static_cast<int>(getpid()), &gSharedGaze);
    setenv("SF_VR_GAZE_ADDR", addrBuf, 1);
}

static void parseMode(const char* val) {
    if (strncmp(val, "off", 3) == 0)               gSt.dispMode = DISP_OFF;
    else if (strncmp(val, "passthru", 8) == 0)     gSt.dispMode = DISP_PASSTHRU;
    else if (strncmp(val, "sgsr2_split", 11) == 0) gSt.dispMode = DISP_SGSR2_SPLIT;
    else if (strncmp(val, "sgsr2", 5) == 0)        gSt.dispMode = DISP_SGSR2;
    else if (strncmp(val, "sgsr1_split", 11) == 0) gSt.dispMode = DISP_SGSR1_SPLIT;
    else if (strncmp(val, "sgsr1", 5) == 0)        gSt.dispMode = DISP_SGSR1;
    else if (strncmp(val, "crisp_split", 11) == 0) gSt.dispMode = DISP_CRISP_SPLIT;
    else if (strncmp(val, "crisp", 5) == 0)        gSt.dispMode = DISP_CRISP;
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
        case DISP_CRISP_SPLIT: return "crisp_split";
        case DISP_CRISP:       return "crisp";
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
    gSt.engineProfile = detectCmdlineContains("hl2.exe") ? SF_ENGINE_SOURCE_DXVK9 : SF_ENGINE_GENERIC;
    if (const char* envProf = getenv(kSfEnvEngineProfile); envProf && envProf[0]) {
        gSt.engineProfile = sfParseEngineProfile(envProf);
    }
    if (const char* lf = getenv("SF_VR_LIVE_FILE"); lf && lf[0]) {
        strncpy(gSt.liveFilePath, lf, sizeof(gSt.liveFilePath) - 1);
    }
    if (const char* tf = getenv("SF_VR_TELEMETRY_FILE"); tf && tf[0]) {
        strncpy(gSt.telemetryFilePath, tf, sizeof(gSt.telemetryFilePath) - 1);
    }
    if (const char* gb = getenv("SF_VR_GAZE_BROKER_FILE"); gb && gb[0]) {
        strncpy(gSt.gazeBrokerPath, gb, sizeof(gSt.gazeBrokerPath) - 1);
    } else if (gSt.liveFilePath[0]) {
        const char* slash = strrchr(gSt.liveFilePath, '/');
        if (slash) {
            size_t dirLen = static_cast<size_t>(slash - gSt.liveFilePath + 1);
            if (dirLen + 16 < sizeof(gSt.gazeBrokerPath)) {
                memcpy(gSt.gazeBrokerPath, gSt.liveFilePath, dirLen);
                memcpy(gSt.gazeBrokerPath + dirLen, "gaze_broker.bin", 16);
            }
        }
    }
    if (const char* es = getenv("SF_VR_RENDER_SCALE"); es && es[0]) {
        float v = parseFloatSimple(es);
        if (v >= 0.35f && v <= 1.00f) gSt.renderScale = normalizeRenderScale(v);
    }
    if (const char* ep = getenv("SF_VR_RENDER_PX"); ep && ep[0]) {
        int px = atoi(ep);
        if (px >= 256 && px <= 3024) gSt.renderPx = static_cast<uint32_t>((px / 4) * 4);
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
                        if (v >= 0.35f && v <= 1.00f) gSt.renderScale = normalizeRenderScale(v);
                    } else if (strncmp(p, "render_px=", 10) == 0) {
                        int px = atoi(p + 10);
                        gSt.renderPx = (px >= 256 && px <= 3024) ? static_cast<uint32_t>((px / 4) * 4) : 0u;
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
                    } else if (strncmp(p, "zerocopy=", 9) == 0) {
                        gSt.zeroCopyOn = (atoi(p + 9) != 0);
                    } else if (strncmp(p, "affinity=", 9) == 0) {
                        gSt.affinityOn = (atoi(p + 9) != 0);
                    } else if (strncmp(p, "uclamp=", 7) == 0) {
                        int uc = atoi(p + 7);
                        gSt.uclampOverride = (uc < 0) ? -1 : ((uc > 1024) ? 1024 : uc);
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
                    } else if (strncmp(p, "engine=", 7) == 0) {
                        gSt.engineProfile = sfParseEngineProfile(p + 7);
                    }
                    p = (*end) ? (end + 1) : end;
                }
            }
        }
    }
    if (const char* envZc = getenv("SF_VR_ZEROCOPY"); envZc && envZc[0]) {
        gSt.zeroCopyOn = (atoi(envZc) != 0);
    }
    if (const char* envUc = getenv("SF_VR_UCLAMP_MIN"); envUc && envUc[0]) {
        int uc = atoi(envUc);
        gSt.uclampOverride = (uc < 0) ? -1 : ((uc > 1024) ? 1024 : uc);
    }
    gSt.targetCached = true;
}

static bool claimLivePollPathLocked(double now, char outPath[256]) {
    if (!gSt.liveFilePath[0] || (now - gSt.lastLivePollMs) < 250.0) return false;
    gSt.lastLivePollMs = now;
    memcpy(outPath, gSt.liveFilePath, 256);
    outPath[255] = '\0';
    return true;
}

static ssize_t readLiveConfigFileUnlocked(const char* path, char buf[512]) {
    if (!path || !path[0]) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, 511);
    close(fd);
    if (n > 0) buf[n] = '\0';
    return n;
}

static void applyLiveConfigBufferLocked(const char* buf) {
    if (!buf || !buf[0]) return;
    int prevDispMode = gSt.dispMode;
    bool prevHudOn = gSt.hudOn;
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
            int r = (atoi(p + 4) / 4) * 4;
            if (r >= 128 && r <= 1536 && r != gSt.roiLowPx) {
                gSt.roiLowPx = r;
                gSt.lastGazeWaitSeq = ~0ull;
            }
        } else if (strncmp(p, "hud=", 4) == 0) {
            gSt.hudOn = (atoi(p + 4) != 0);
        } else if (strncmp(p, "fxaa=", 5) == 0) {
            gSt.fxaaOn = (atoi(p + 5) != 0);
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
                    gSt.pinnedSubmitTid = 0;
                    gSt.affinityScanCount = 0;
                }
            }
        } else if (strncmp(p, "uclamp=", 7) == 0) {
            int uc = atoi(p + 7);
            uc = (uc < 0) ? -1 : ((uc > 1024) ? 1024 : uc);
            if (uc != gSt.uclampOverride) {
                gSt.uclampOverride = uc;
                gSt.affinityApplied = false;
                gSt.affinityScanCount = 0;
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
            if (gx >= -1.0f && gx <= 1.0f && fabsf(gx - gSt.synthGazeX) > 1e-5f) {
                gSt.synthGazeX = gx;
                gSt.lastGazeWaitSeq = ~0ull;
            }
        } else if (strncmp(p, "gaze_y=", 7) == 0) {
            float gy = parseFloatSimple(p + 7);
            if (gy >= -1.0f && gy <= 1.0f && fabsf(gy - gSt.synthGazeY) > 1e-5f) {
                gSt.synthGazeY = gy;
                gSt.lastGazeWaitSeq = ~0ull;
            }
        } else if (strncmp(p, "sharpness=", 10) == 0) {
            float sh = parseFloatSimple(p + 10);
            if (sh >= 0.0f && sh <= 1.5f) gSt.sharpness = sh;
        } else if (strncmp(p, "jitter_sx=", 10) == 0) {
            gSt.jitterSignX = static_cast<float>(atoi(p + 10));
        } else if (strncmp(p, "jitter_sy=", 10) == 0) {
            gSt.jitterSignY = static_cast<float>(atoi(p + 10));
        } else if (strncmp(p, "jitter_ring_off=", 16) == 0) {
            gSt.jitterRingOff = atoi(p + 16);
        } else if (strncmp(p, "engine=", 7) == 0) {
            gSt.engineProfile = sfParseEngineProfile(p + 7);
        }
        p = (*end) ? (end + 1) : end;
    }
    if (gSt.dispMode != prevDispMode || (prevHudOn && !gSt.hudOn) ||
        gSt.jitterSignX != prevSx || gSt.jitterSignY != prevSy || gSt.jitterRingOff != prevOff) {
        gSt.loggedJitterStatus = false;
        gSt.prevEyeValid[0] = false;
        gSt.prevEyeValid[1] = false;
        // Keep projFifoWrite / projFifoRead intact so in-flight rendered frames in mat_queue_mode 2 / dxvk-submit
        // never shift by 1-2 slots across mode switches; drain unjittered frames cleanly before re-enabling jitter!
        gSt.sgsr2WarmupLeft = 4;
    }
}

static int formatTelemetryLocked(double now, char dstPath[256], char out[1024]) {
    if (!gSt.telemetryFilePath[0] || (now - gSt.lastTelemetryMs) < 1000.0) return 0;
    double dtSec = (gSt.lastTelemetryMs > 0.0) ? ((now - gSt.lastTelemetryMs) * 1e-3) : 1.0;
    double fps = static_cast<double>(gSt.frames - gSt.lastTelemFrames) / (dtSec > 1e-3 ? dtSec : 1.0);
    gSt.lastTelemetryMs = now;
    gSt.lastTelemFrames = gSt.frames;
    memcpy(dstPath, gSt.telemetryFilePath, 256);
    dstPath[255] = '\0';

    return snprintf(
        out, 1024,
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
}

static void writeTelemetryUnlocked(const char* dstPath, const char* out, int len) {
    if (!dstPath || !dstPath[0] || !out || len <= 0) return;
    char tmpPath[280] = {};
    snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", dstPath);
    int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        (void)write(fd, out, static_cast<size_t>(len));
        close(fd);
        rename(tmpPath, dstPath);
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
    gSt.sgsr2HistReady = false;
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
        gSt.histParity[e] = 0;
        for (int h = 0; h < 2; h++) {
            if (gSt.histFbos[e][h])  v.DestroyFramebuffer(gSt.vkDevice, gSt.histFbos[e][h], nullptr);
            if (gSt.histViews[e][h]) v.DestroyImageView(gSt.vkDevice, gSt.histViews[e][h], nullptr);
            if (gSt.histImgs[e][h])  v.DestroyImage(gSt.vkDevice, gSt.histImgs[e][h], nullptr);
            if (gSt.histMems[e][h])  v.FreeMemory(gSt.vkDevice, gSt.histMems[e][h], nullptr);
            gSt.histFbos[e][h]  = VK_NULL_HANDLE;
            gSt.histViews[e][h] = VK_NULL_HANDLE;
            gSt.histImgs[e][h]  = VK_NULL_HANDLE;
            gSt.histMems[e][h]  = VK_NULL_HANDLE;
            gSt.histLayoutReady[e][h] = false;
        }

        for (uint32_t s = 0; s < kRing; s++) {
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
            gSt.dsSgsr2Comp[e][s]  = VK_NULL_HANDLE;
        }
    }
    if (gSt.cmdPool)         v.DestroyCommandPool(gSt.vkDevice, gSt.cmdPool, nullptr);
    if (gSt.descPool)        v.DestroyDescriptorPool(gSt.vkDevice, gSt.descPool, nullptr);
    if (gSt.pipeSgsr2Fovea)     v.DestroyPipeline(gSt.vkDevice, gSt.pipeSgsr2Fovea, nullptr);
    if (gSt.pipeSgsr2Periph)    v.DestroyPipeline(gSt.vkDevice, gSt.pipeSgsr2Periph, nullptr);
    if (gSt.pipeSgsr2Up)        v.DestroyPipeline(gSt.vkDevice, gSt.pipeSgsr2Up, nullptr);
    if (gSt.pipeSgsr2Conv)      v.DestroyPipeline(gSt.vkDevice, gSt.pipeSgsr2Conv, nullptr);
    if (gSt.pipeFoveaCatmull)   v.DestroyPipeline(gSt.vkDevice, gSt.pipeFoveaCatmull, nullptr);
    if (gSt.pipeFoveaCrisp)     v.DestroyPipeline(gSt.vkDevice, gSt.pipeFoveaCrisp, nullptr);
    if (gSt.pipeFoveaSgsr1)     v.DestroyPipeline(gSt.vkDevice, gSt.pipeFoveaSgsr1, nullptr);
    if (gSt.pipePeriphBilinear) v.DestroyPipeline(gSt.vkDevice, gSt.pipePeriphBilinear, nullptr);
    if (gSt.pipeline)           v.DestroyPipeline(gSt.vkDevice, gSt.pipeline, nullptr);
    if (gSt.rpSgsr2Hist)        v.DestroyRenderPass(gSt.vkDevice, gSt.rpSgsr2Hist, nullptr);
    if (gSt.rpSgsr2Conv)        v.DestroyRenderPass(gSt.vkDevice, gSt.rpSgsr2Conv, nullptr);
    if (gSt.zcRenderPass)       v.DestroyRenderPass(gSt.vkDevice, gSt.zcRenderPass, nullptr);
    if (gSt.renderPass)         v.DestroyRenderPass(gSt.vkDevice, gSt.renderPass, nullptr);
    if (gSt.plSgsr2Comp)        v.DestroyPipelineLayout(gSt.vkDevice, gSt.plSgsr2Comp, nullptr);
    if (gSt.plSgsr2Up)          v.DestroyPipelineLayout(gSt.vkDevice, gSt.plSgsr2Up, nullptr);
    if (gSt.plSgsr2Conv)        v.DestroyPipelineLayout(gSt.vkDevice, gSt.plSgsr2Conv, nullptr);
    if (gSt.plGfx)              v.DestroyPipelineLayout(gSt.vkDevice, gSt.plGfx, nullptr);
    if (gSt.dslSgsr2Comp)       v.DestroyDescriptorSetLayout(gSt.vkDevice, gSt.dslSgsr2Comp, nullptr);
    if (gSt.dslSgsr2Up)         v.DestroyDescriptorSetLayout(gSt.vkDevice, gSt.dslSgsr2Up, nullptr);
    if (gSt.dslSgsr2Conv)       v.DestroyDescriptorSetLayout(gSt.vkDevice, gSt.dslSgsr2Conv, nullptr);
    if (gSt.dslGfx)             v.DestroyDescriptorSetLayout(gSt.vkDevice, gSt.dslGfx, nullptr);
    if (gSt.modSgsr2Comp)       v.DestroyShaderModule(gSt.vkDevice, gSt.modSgsr2Comp, nullptr);
    if (gSt.modSgsr2Up)         v.DestroyShaderModule(gSt.vkDevice, gSt.modSgsr2Up, nullptr);
    if (gSt.modSgsr2Conv)       v.DestroyShaderModule(gSt.vkDevice, gSt.modSgsr2Conv, nullptr);
    if (gSt.modVert)            v.DestroyShaderModule(gSt.vkDevice, gSt.modVert, nullptr);
    if (gSt.modFrag)            v.DestroyShaderModule(gSt.vkDevice, gSt.modFrag, nullptr);
    if (gSt.nearestSampler)     v.DestroySampler(gSt.vkDevice, gSt.nearestSampler, nullptr);
    if (gSt.linearSampler)      v.DestroySampler(gSt.vkDevice, gSt.linearSampler, nullptr);

    gSt.cmdPool = VK_NULL_HANDLE;
    gSt.descPool = VK_NULL_HANDLE;
    gSt.pipeSgsr2Fovea = gSt.pipeSgsr2Periph = gSt.pipeSgsr2Up = gSt.pipeSgsr2Conv = VK_NULL_HANDLE;
    gSt.pipeFoveaCatmull = gSt.pipeFoveaCrisp = gSt.pipeFoveaSgsr1 = gSt.pipePeriphBilinear = gSt.pipeline = VK_NULL_HANDLE;
    gSt.sgsr2PipesReady = false;
    gSt.sgsr2PipesFailed = false;
    gSt.rpSgsr2Hist = gSt.rpSgsr2Conv = gSt.zcRenderPass = gSt.renderPass = VK_NULL_HANDLE;
    gSt.plSgsr2Comp = gSt.plSgsr2Up = gSt.plSgsr2Conv = gSt.plGfx = VK_NULL_HANDLE;
    gSt.dslSgsr2Comp = gSt.dslSgsr2Up = gSt.dslSgsr2Conv = gSt.dslGfx = VK_NULL_HANDLE;
    gSt.modSgsr2Comp = gSt.modSgsr2Up = gSt.modSgsr2Conv = gSt.modVert = gSt.modFrag = VK_NULL_HANDLE;
    gSt.nearestSampler = gSt.linearSampler = VK_NULL_HANDLE;
    gSt.vkDevice = VK_NULL_HANDLE;
}

static bool ensureVulkanPipeline(
    const VRVulkanTextureData_t& vd, VkFormat appFmt, VkFormat /*unormFmt*/, bool isSrgb, uint32_t outW, uint32_t outH
) {
    if (gSt.vkDevice == vd.m_pDevice && gSt.outAppFmt == appFmt &&
        gSt.outW == outW && gSt.outH == outH &&
        gSt.pipeline != VK_NULL_HANDLE &&
        (gSt.sgsr2PipesReady || gSt.sgsr2PipesFailed) &&
        gSt.fences[1][kRing - 1] != VK_NULL_HANDLE) {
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

    VkShaderModuleCreateInfo smV  = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kUpscaleVertSpv),    kUpscaleVertSpv};
    VkShaderModuleCreateInfo smF  = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kUpscaleFragSpv),    kUpscaleFragSpv};
    VkShaderModuleCreateInfo smC2 = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kSgsr2ConvertSpv),   kSgsr2ConvertSpv};
    VkShaderModuleCreateInfo smU2 = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kSgsr2UpscaleSpv),   kSgsr2UpscaleSpv};
    VkShaderModuleCreateInfo smM2 = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kSgsr2CompositeSpv), kSgsr2CompositeSpv};
    if (v.CreateShaderModule(gSt.vkDevice, &smV,  nullptr, &gSt.modVert)      != VK_SUCCESS ||
        v.CreateShaderModule(gSt.vkDevice, &smF,  nullptr, &gSt.modFrag)      != VK_SUCCESS ||
        v.CreateShaderModule(gSt.vkDevice, &smC2, nullptr, &gSt.modSgsr2Conv) != VK_SUCCESS ||
        v.CreateShaderModule(gSt.vkDevice, &smU2, nullptr, &gSt.modSgsr2Up)   != VK_SUCCESS ||
        v.CreateShaderModule(gSt.vkDevice, &smM2, nullptr, &gSt.modSgsr2Comp) != VK_SUCCESS) return false;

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
    deps[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

    VkRenderPassCreateInfo rpCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &att, 1, &sub, 2, deps};
    if (v.CreateRenderPass(gSt.vkDevice, &rpCi, nullptr, &gSt.renderPass) != VK_SUCCESS) return false;

    // Zero-Copy GetSubmitTexture RenderPass: CVRSharedVulkanTexture expects VK_IMAGE_LAYOUT_GENERAL (1).
    // Uses identical subpass dependencies (`deps`) so `renderPass` and `zcRenderPass` differ ONLY in
    // attachment finalLayout (strict Vulkan §8.2 render-pass compatibility!).
    VkAttachmentDescription attZc = att;
    attZc.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkRenderPassCreateInfo rpZcCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &attZc, 1, &sub, 2, deps};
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

    // Specialized 5-scissor spatial pipelines (non-fatal fallback to dynamic uber-shader `gSt.pipeline`):
    //   kSpecMode = 0 -> 4-GPR 1-tap peripheral bilinear (zero 3x3 matrix / upscaler ALU)
    //   kSpecMode = 1 -> foveal SGSR 1
    //   kSpecMode = 2 -> foveal Crisp Vector
    //   kSpecMode = 3 -> foveal Catmull-Rom + RCAS
    {
        int32_t specModes[4] = {0, 1, 2, 3};
        VkSpecializationMapEntry specSpatialEntry = {0u, 0u, sizeof(int32_t)};
        VkSpecializationInfo specSpatialInfos[4] = {};
        VkPipelineShaderStageCreateInfo specSpatialStages[4][2] = {};
        VkGraphicsPipelineCreateInfo specSpatialCis[4] = {};
        for (int i = 0; i < 4; ++i) {
            specSpatialInfos[i] = {1u, &specSpatialEntry, sizeof(int32_t), &specModes[i]};
            specSpatialStages[i][0] = stages[0];
            specSpatialStages[i][1] = stages[1];
            specSpatialStages[i][1].pSpecializationInfo = &specSpatialInfos[i];
            specSpatialCis[i] = gpCi;
            specSpatialCis[i].pStages = specSpatialStages[i];
        }
        VkPipeline specPipes[4] = {};
        if (v.CreateGraphicsPipelines(gSt.vkDevice, VK_NULL_HANDLE, 4, specSpatialCis, nullptr, specPipes) == VK_SUCCESS) {
            gSt.pipePeriphBilinear = specPipes[0];
            gSt.pipeFoveaSgsr1     = specPipes[1];
            gSt.pipeFoveaCrisp     = specPipes[2];
            gSt.pipeFoveaCatmull   = specPipes[3];
        } else {
            for (int i = 0; i < 4; ++i) {
                if (specPipes[i]) v.DestroyPipeline(gSt.vkDevice, specPipes[i], nullptr);
            }
        }
    }

    // --- SGSR v2 (2-pass-fs) layouts, render passes & pipelines (non-fatal: spatial SGSR1/FGPU still work if SGSR2 fails) ---
    bool sgsr2Ok = true;
    if (v.CreateDescriptorSetLayout(gSt.vkDevice, &dslCi, nullptr, &gSt.dslSgsr2Conv) != VK_SUCCESS) sgsr2Ok = false;
    VkPushConstantRange pcrC2 = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Sgsr2ConvertPush)};
    VkPipelineLayoutCreateInfo plC2Ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &gSt.dslSgsr2Conv, 1, &pcrC2};
    if (sgsr2Ok && v.CreatePipelineLayout(gSt.vkDevice, &plC2Ci, nullptr, &gSt.plSgsr2Conv) != VK_SUCCESS) sgsr2Ok = false;

    VkDescriptorSetLayoutBinding bUp[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslUpCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, bUp};
    if (sgsr2Ok && v.CreateDescriptorSetLayout(gSt.vkDevice, &dslUpCi, nullptr, &gSt.dslSgsr2Up) != VK_SUCCESS) sgsr2Ok = false;
    VkPushConstantRange pcrU2 = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Sgsr2UpscalePush)};
    VkPipelineLayoutCreateInfo plU2Ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &gSt.dslSgsr2Up, 1, &pcrU2};
    if (sgsr2Ok && v.CreatePipelineLayout(gSt.vkDevice, &plU2Ci, nullptr, &gSt.plSgsr2Up) != VK_SUCCESS) sgsr2Ok = false;

    VkDescriptorSetLayoutBinding bComp[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslCompCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, bComp};
    if (sgsr2Ok && v.CreateDescriptorSetLayout(gSt.vkDevice, &dslCompCi, nullptr, &gSt.dslSgsr2Comp) != VK_SUCCESS) sgsr2Ok = false;
    VkPushConstantRange pcrM2 = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Sgsr2CompositePush)};
    VkPipelineLayoutCreateInfo plM2Ci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &gSt.dslSgsr2Comp, 1, &pcrM2};
    if (sgsr2Ok && v.CreatePipelineLayout(gSt.vkDevice, &plM2Ci, nullptr, &gSt.plSgsr2Comp) != VK_SUCCESS) sgsr2Ok = false;

    // Select 10-bit perceptual UNORM history (`4 B/px` Adreno UBWC, 4x finer than 8-bit, exact linear-in-perceptual filtering!)
    gSt.histFmt = VK_FORMAT_R16G16B16A16_SFLOAT;
    if (v.GetPhysicalDeviceFormatProperties != nullptr) {
        VkFormatProperties fp10 = {};
        v.GetPhysicalDeviceFormatProperties(gSt.vkPhys, VK_FORMAT_A2B10G10R10_UNORM_PACK32, &fp10);
        constexpr VkFormatFeatureFlags kNeed =
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if ((fp10.optimalTilingFeatures & kNeed) == kNeed) {
            gSt.histFmt = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        }
    }

    // Pass 1 RenderPass: RGBA16F MotionDepthClip -> SHADER_READ_ONLY_OPTIMAL
    VkAttachmentDescription attConv = att;
    attConv.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    attConv.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkSubpassDependency depsConv[2] = {deps[0], deps[1]};
    depsConv[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    depsConv[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    VkRenderPassCreateInfo rpConvCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &attConv, 1, &sub, 2, depsConv};
    if (sgsr2Ok && v.CreateRenderPass(gSt.vkDevice, &rpConvCi, nullptr, &gSt.rpSgsr2Conv) != VK_SUCCESS) sgsr2Ok = false;

    // Pass 2A RenderPass: 10-bit perceptual foveal history (scFovea GMEM tiles only) -> SHADER_READ_ONLY_OPTIMAL
    VkAttachmentDescription attHist = attConv;
    attHist.format = gSt.histFmt;
    VkRenderPassCreateInfo rpHistCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &attHist, 1, &sub, 2, depsConv};
    if (sgsr2Ok && v.CreateRenderPass(gSt.vkDevice, &rpHistCi, nullptr, &gSt.rpSgsr2Hist) != VK_SUCCESS) sgsr2Ok = false;

    stages[1].module = gSt.modSgsr2Conv;
    gpCi.layout = gSt.plSgsr2Conv;
    gpCi.renderPass = gSt.rpSgsr2Conv;
    if (sgsr2Ok && v.CreateGraphicsPipelines(gSt.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &gSt.pipeSgsr2Conv) != VK_SUCCESS) sgsr2Ok = false;

    stages[1].module = gSt.modSgsr2Up;
    gpCi.layout = gSt.plSgsr2Up;
    gpCi.renderPass = gSt.rpSgsr2Hist;
    if (sgsr2Ok && v.CreateGraphicsPipelines(gSt.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &gSt.pipeSgsr2Up) != VK_SUCCESS) sgsr2Ok = false;

    // Pass 2B Zero-Copy Composite pipelines (compatible with both gSt.renderPass and gSt.zcRenderPass):
    //   kFoveaStage = 0 -> ultra-low-GPR fullscreen 1-tap peripheral bilinear into GMEM SRAM
    //   kFoveaStage = 1 -> scissored foveal history composite + non-polluting HUD overlay
    int32_t specStageVal = 0;
    VkSpecializationMapEntry specEntry = {0u, 0u, sizeof(int32_t)};
    VkSpecializationInfo specInfo = {1u, &specEntry, sizeof(int32_t), &specStageVal};
    stages[1].module = gSt.modSgsr2Comp;
    stages[1].pSpecializationInfo = &specInfo;
    gpCi.layout = gSt.plSgsr2Comp;
    gpCi.renderPass = gSt.renderPass;
    if (sgsr2Ok && v.CreateGraphicsPipelines(gSt.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &gSt.pipeSgsr2Periph) != VK_SUCCESS) sgsr2Ok = false;
    specStageVal = 1;
    if (sgsr2Ok && v.CreateGraphicsPipelines(gSt.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &gSt.pipeSgsr2Fovea) != VK_SUCCESS) sgsr2Ok = false;
    stages[1].pSpecializationInfo = nullptr;

    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 512};
    VkDescriptorPoolCreateInfo dpCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 320, 1, &ps};
    if (v.CreateDescriptorPool(gSt.vkDevice, &dpCi, nullptr, &gSt.descPool) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo cpCi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, gSt.queueFamily};
    if (v.CreateCommandPool(gSt.vkDevice, &cpCi, nullptr, &gSt.cmdPool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbAi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, gSt.cmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkFenceCreateInfo fenceCi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};

    for (int e = 0; e < 2; e++) {
        gSt.prevEyeValid[e] = false;
        gSt.histParity[e] = 0;

        for (uint32_t s = 0; s < kRing; s++) {
            if (sgsr2Ok) {
                VkDescriptorSetAllocateInfo dsConvAi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, gSt.descPool, 1, &gSt.dslSgsr2Conv};
                VkDescriptorSetAllocateInfo dsUpAi   = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, gSt.descPool, 1, &gSt.dslSgsr2Up};
                VkDescriptorSetAllocateInfo dsCompAi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, gSt.descPool, 1, &gSt.dslSgsr2Comp};
                if (v.AllocateDescriptorSets(gSt.vkDevice, &dsConvAi, &gSt.dsSgsr2Conv[e][s]) != VK_SUCCESS ||
                    v.AllocateDescriptorSets(gSt.vkDevice, &dsUpAi,   &gSt.dsSgsr2Up[e][s])   != VK_SUCCESS ||
                    v.AllocateDescriptorSets(gSt.vkDevice, &dsCompAi, &gSt.dsSgsr2Comp[e][s]) != VK_SUCCESS) {
                    sgsr2Ok = false;
                }
            }

            if (v.AllocateCommandBuffers(gSt.vkDevice, &cbAi, &gSt.cmdBufs[e][s]) != VK_SUCCESS) return false;
            if (v.CreateFence(gSt.vkDevice, &fenceCi, nullptr, &gSt.fences[e][s]) != VK_SUCCESS) return false;
        }
    }
    gSt.sgsr2PipesReady = sgsr2Ok;
    gSt.sgsr2PipesFailed = !sgsr2Ok;
    logMsg("Initialized OpenVR zero-copy SGSRv1 + SGSRv2(%d) pipelines: -> %ux%u fmt=%d histFmt=%d",
           sgsr2Ok ? 1 : 0, outW, outH, static_cast<int>(appFmt), static_cast<int>(gSt.histFmt));
    return true;
}

static bool ensureSgsr2HistoryTargets() {
    if (gSt.sgsr2HistReady) return true;
    auto& v = gSt.vk;
    for (int e = 0; e < 2; e++) {
        gSt.histParity[e] = 0;
        for (int h = 0; h < 2; h++) {
            VkImageCreateInfo imCi = {};
            imCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            imCi.imageType = VK_IMAGE_TYPE_2D;
            imCi.format = gSt.histFmt;
            imCi.extent = {gSt.outW, gSt.outH, 1};
            imCi.mipLevels = 1;
            imCi.arrayLayers = 1;
            imCi.samples = VK_SAMPLE_COUNT_1_BIT;
            imCi.tiling = VK_IMAGE_TILING_OPTIMAL;
            imCi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            imCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (v.CreateImage(gSt.vkDevice, &imCi, nullptr, &gSt.histImgs[e][h]) != VK_SUCCESS) return false;

            VkMemoryRequirements mreq = {};
            v.GetImageMemoryRequirements(gSt.vkDevice, gSt.histImgs[e][h], &mreq);
            uint32_t mt = findMemType(mreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mreq.size, mt};
            if (v.AllocateMemory(gSt.vkDevice, &mai, nullptr, &gSt.histMems[e][h]) != VK_SUCCESS) return false;
            v.BindImageMemory(gSt.vkDevice, gSt.histImgs[e][h], gSt.histMems[e][h], 0);

            VkImageViewCreateInfo ivCi = {};
            ivCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            ivCi.image = gSt.histImgs[e][h];
            ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivCi.format = gSt.histFmt;
            ivCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (v.CreateImageView(gSt.vkDevice, &ivCi, nullptr, &gSt.histViews[e][h]) != VK_SUCCESS) return false;

            VkFramebufferCreateInfo fbCi = {
                VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0,
                gSt.rpSgsr2Hist, 1, &gSt.histViews[e][h], gSt.outW, gSt.outH, 1
            };
            if (v.CreateFramebuffer(gSt.vkDevice, &fbCi, nullptr, &gSt.histFbos[e][h]) != VK_SUCCESS) return false;
            gSt.histLayoutReady[e][h] = false;
        }
    }
    gSt.sgsr2HistReady = true;
    logMsg("Allocated SGSRv2 10-bit perceptual foveal history targets (%ux%u x4, fmt=%d)",
           gSt.outW, gSt.outH, static_cast<int>(gSt.histFmt));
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

static void releaseIdleInternalOutImages() {
    if (!gSt.internalOutReady || gSt.vkDevice == VK_NULL_HANDLE) return;
    auto& v = gSt.vk;
    for (int e = 0; e < 2; e++) {
        v.WaitForFences(gSt.vkDevice, kRing, gSt.fences[e], VK_TRUE, UINT64_MAX);
        for (uint32_t s = 0; s < kRing; s++) {
            if (gSt.outFbos[e][s])  v.DestroyFramebuffer(gSt.vkDevice, gSt.outFbos[e][s], nullptr);
            if (gSt.outViews[e][s]) v.DestroyImageView(gSt.vkDevice, gSt.outViews[e][s], nullptr);
            if (gSt.outImgs[e][s])  v.DestroyImage(gSt.vkDevice, gSt.outImgs[e][s], nullptr);
            if (gSt.outMems[e][s])  v.FreeMemory(gSt.vkDevice, gSt.outMems[e][s], nullptr);
            gSt.outFbos[e][s]  = VK_NULL_HANDLE;
            gSt.outViews[e][s] = VK_NULL_HANDLE;
            gSt.outImgs[e][s]  = VK_NULL_HANDLE;
            gSt.outMems[e][s]  = VK_NULL_HANDLE;
        }
    }
    gSt.internalOutReady = false;
    logMsg("Reclaimed 8x %ux%u warmup internal output images (Zero-Copy steady-state active)", gSt.outW, gSt.outH);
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

static bool readFreshGazeBrokerUnlocked(const char* brokerPath, SfGazeBrokerPacket& outPkt) {
    if (!brokerPath || !brokerPath[0]) return false;
    const uint64_t nowNs = nowMonoNs();

    static volatile int sBrokerMapLock = 0;
    auto lockB = []() {
        while (__atomic_test_and_set(&sBrokerMapLock, __ATOMIC_ACQUIRE)) {}
    };
    auto unlockB = []() {
        __atomic_clear(&sBrokerMapLock, __ATOMIC_RELEASE);
    };
    static const SfGazeBrokerPacket* sBrokerShm = nullptr;
    static char sBrokerMappedPath[280] = {};
    static uint64_t sLastOpenAttemptNs = 0ULL;

    SfGazeBrokerPacket pkt = {};
    bool haveCached = false;
    lockB();
    if (sBrokerShm != nullptr && strcmp(sBrokerMappedPath, brokerPath) == 0) {
        haveCached = (sfReadGazeBrokerPacket(sBrokerShm, pkt) && sfIsGazeBrokerPacketFresh(pkt, nowNs));
    }
    unlockB();
    if (haveCached) {
        outPkt = pkt;
        return true;
    }

    // Mapping absent or stale (e.g. file not yet created or replaced): throttle VFS reopen attempts to <= 5 Hz
    bool canTryOpen = false;
    lockB();
    if (sLastOpenAttemptNs == 0ULL || nowNs < sLastOpenAttemptNs ||
        (nowNs - sLastOpenAttemptNs) >= 200000000ULL || strcmp(sBrokerMappedPath, brokerPath) != 0) {
        sLastOpenAttemptNs = nowNs;
        canTryOpen = true;
    }
    unlockB();
    if (!canTryOpen) return false;

    int fd = open(brokerPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    off_t fsz = lseek(fd, 0, SEEK_END);
    if (fsz >= static_cast<off_t>(sizeof(SfGazeBrokerPacket))) {
        void* mp = mmap(nullptr, sizeof(SfGazeBrokerPacket), PROT_READ, MAP_SHARED, fd, 0);
        if (mp != MAP_FAILED && mp != nullptr) {
            close(fd);
            auto* newShm = static_cast<const SfGazeBrokerPacket*>(mp);
            const SfGazeBrokerPacket* oldShm = nullptr;
            bool freshNew = false;
            lockB();
            oldShm = sBrokerShm;
            sBrokerShm = newShm;
            strncpy(sBrokerMappedPath, brokerPath, sizeof(sBrokerMappedPath) - 1);
            sBrokerMappedPath[sizeof(sBrokerMappedPath) - 1] = '\0';
            freshNew = (sfReadGazeBrokerPacket(newShm, pkt) && sfIsGazeBrokerPacketFresh(pkt, nowNs));
            unlockB();
            if (oldShm != nullptr) {
                munmap(const_cast<SfGazeBrokerPacket*>(oldShm), sizeof(SfGazeBrokerPacket));
            }
            if (freshNew) {
                outPkt = pkt;
                return true;
            }
            return false;
        }
    }
    (void)lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, &pkt, sizeof(pkt));
    close(fd);
    if (n != static_cast<ssize_t>(sizeof(pkt))) return false;
    if (!sfIsGazeBrokerPacketFresh(pkt, nowNs)) return false;
    outPkt = pkt;
    return true;
}

static void pollEyeGazeLocked(bool haveBroker, const SfGazeBrokerPacket& brokerPkt) {
    if (gSt.eyeTrackMode == 0) {
        gSt.eyeTrackHwValid = false;
        gSt.eyeTrackActive = false;
        gSt.gazeForceNeutral = false;
        gSt.gazeProtectTanBonus = 0.0f;
        gSt.eyeBlinkHoldFrames = 0;
        gSt.curGazeHeadTanX[0] = gSt.curGazeHeadTanX[1] = 0.0f;
        gSt.curGazeHeadTanY[0] = gSt.curGazeHeadTanY[1] = 0.0f;
        return;
    }
    if (gSt.eyeTrackMode == 2) {
        gSt.eyeTrackHwValid = false;
        gSt.eyeTrackActive = true;
        gSt.gazeForceNeutral = false;
        gSt.gazeProtectTanBonus = 0.0f;
        gSt.gazeNdc[0] = {{gSt.synthGazeX, gSt.synthGazeY}};
        gSt.gazeNdc[1] = {{gSt.synthGazeX, gSt.synthGazeY}};
        return;
    }

    // Authoritative Trusted Gaze Broker (`sf_vr_hud` pre-Usercal CDSP reader):
    // When fresh, NEVER fall back to Valve's Usercal-poisoned `IVRSystem_026` slot 35!
    if (haveBroker && (brokerPkt.brokerFlags & SF_GAZE_BROKER_FLAG_TRUSTED_AUTHORITY) != 0u) {
        if (gSt.hasBrokerEpoch && brokerPkt.calibEpochLo != gSt.lastBrokerEpochLo) {
            gSt.hasFiltGaze = false;
            gSt.eyeBlinkHoldFrames = 0;
        }
        gSt.lastBrokerEpochLo = brokerPkt.calibEpochLo;
        gSt.hasBrokerEpoch = true;

        if (brokerPkt.hwValid != 0u && (brokerPkt.brokerFlags & SF_GAZE_BROKER_FLAG_FORCE_NEUTRAL) == 0u &&
            isfinite(brokerPkt.leftNdc[0])  && isfinite(brokerPkt.leftNdc[1]) &&
            isfinite(brokerPkt.rightNdc[0]) && isfinite(brokerPkt.rightNdc[1]) &&
            fabsf(brokerPkt.leftNdc[0])  <= 1.5f && fabsf(brokerPkt.leftNdc[1])  <= 1.5f &&
            fabsf(brokerPkt.rightNdc[0]) <= 1.5f && fabsf(brokerPkt.rightNdc[1]) <= 1.5f) {
            gSt.gazeNdc[0] = {{brokerPkt.leftNdc[0], brokerPkt.leftNdc[1]}};
            gSt.gazeNdc[1] = {{brokerPkt.rightNdc[0], brokerPkt.rightNdc[1]}};
            gSt.eyeTrackHwValid = true;
            gSt.eyeTrackActive = true;
            gSt.gazeForceNeutral = false;
            gSt.eyeBlinkHoldFrames = 18;
            float extraDeg = (brokerPkt.protectionMarginDeg > 1.0f) ? (brokerPkt.protectionMarginDeg - 1.0f) : 0.0f;
            if (extraDeg > 10.0f) extraDeg = 10.0f;
            gSt.gazeProtectTanBonus = extraDeg * 0.01745329f;
            return;
        }

        // Eyes closed (>160 ms) / beyond IR tracker cone / uncalibrated while broker is authoritative:
        // Never fall back to Valve's `IVRSystem_026` slot 35, and NEVER expand `roiHalfTan` to full-frame
        // (which explodes `2880^2 x 2` SGSR 2 temporal upscale ~9x to ~25 ms!). Freeze `curGazeHeadTanX/Y`
        // in place (or `(0,0)` sweet-spot if never seen) at the configured angular ROI.
        gSt.eyeTrackHwValid = false;
        gSt.eyeTrackActive = false;
        gSt.gazeForceNeutral = false;
        gSt.gazeProtectTanBonus = 0.0f;
        gSt.eyeBlinkHoldFrames = 0;
        return;
    }

    gSt.gazeForceNeutral = false;
    gSt.gazeProtectTanBonus = 0.0f;

    // Fallback live hardware gaze via IVRSystem_026 slot 35 ONLY when no fresh trusted broker is running
    // (e.g. standalone conformance tests where `sf_vr_hud` is absent):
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

static void publishSharedGazeLocked() {
    float uvX[2] = {0.5f, 0.5f};
    float uvY[2] = {0.5f, 0.5f};
    for (int e = 0; e < 2; e++) {
        const EyeGeometry& eg = gSt.eyeGeom[e];
        float spanX = (eg.tanR - eg.tanL > 1e-3f) ? (eg.tanR - eg.tanL) : 2.0f;
        float spanY = (eg.tanU - eg.tanD > 1e-3f) ? (eg.tanU - eg.tanD) : 2.0f;
        float nx = 0.0f, ny = 0.0f;
        if (eg.valid) {
            float hx = gSt.curGazeHeadTanX[e];
            float hy = gSt.curGazeHeadTanY[e];
            float hz = -1.0f;
            float ex = eg.R[0] * hx + eg.R[3] * hy + eg.R[6] * hz;
            float ey = eg.R[1] * hx + eg.R[4] * hy + eg.R[7] * hz;
            float ez = eg.R[2] * hx + eg.R[5] * hy + eg.R[8] * hz;
            float invZ = (-ez > 1e-4f) ? (1.0f / (-ez)) : 1.0f;
            nx = ((ex * invZ) - 0.5f * (eg.tanL + eg.tanR)) / (0.5f * spanX);
            ny = ((ey * invZ) - 0.5f * (eg.tanD + eg.tanU)) / (0.5f * spanY);
        } else {
            nx = gSt.curGazeHeadTanX[e];
            ny = gSt.curGazeHeadTanY[e];
        }
        nx = fmaxf(-1.0f, fminf(1.0f, nx));
        ny = fmaxf(-1.0f, fminf(1.0f, ny));
        uvX[e] = gSt.lastEyeUFlip[e] ? (0.5f - 0.5f * nx) : (0.5f + 0.5f * nx);
        uvY[e] = gSt.lastEyeVFlip[e] ? (0.5f + 0.5f * ny) : (0.5f - 0.5f * ny);
        uvX[e] = fmaxf(0.0f, fminf(1.0f, uvX[e]));
        uvY[e] = fmaxf(0.0f, fminf(1.0f, uvY[e]));
    }

    // Match SGSR 2's constant angular ROI (`roiNorm = roiLowPx / 1536.0f`) across all render_px settings
    // so Phase 2 AlphaSS periphery never intrudes inside SGSR 2's foveal ring at render_px >= 1844!
    float radFrac = (0.5f * static_cast<float>((gSt.roiLowPx / 4) * 4) * 1.25f) / 1536.0f
                    + ((gSt.eyeTrackMode == 1) ? (0.5f * gSt.gazeProtectTanBonus) : 0.0f);
    radFrac = fmaxf(0.12f, fminf(0.75f, radFrac));

    uint8_t gazeFlags = 0u;
    if (gSt.gazeForceNeutral) gazeFlags |= SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL;
    if (gSt.lastSubmitIsSbs)  gazeFlags |= SF_VR_SHARED_GAZE_FLAG_SBS_ATLAS;
    if (gSt.lastEyeVFlip[0] || gSt.lastEyeVFlip[1]) gazeFlags |= SF_VR_SHARED_GAZE_FLAG_SUBMIT_BOTTOM_UP;
    uint32_t recW = (gSt.inW > 0u) ? gSt.inW : gSt.scaledRecW;
    uint32_t recH = (gSt.inH > 0u) ? gSt.inH : gSt.scaledRecH;
    uint16_t ew16 = (recW > 65535u) ? 65535u : static_cast<uint16_t>(recW);
    uint16_t eh16 = (recH > 65535u) ? 65535u : static_cast<uint16_t>(recH);
    uint32_t fIdx = static_cast<uint32_t>(gSt.waitPoseCalls > 0u ? gSt.waitPoseCalls : gSt.totalStereoSubmits);

    uint64_t tsNs = nowMonoNs();
    sfBeginVrSharedGazeWrite(gSharedGaze);
    __atomic_store(&gSharedGaze.srcUvX[0], &uvX[0], __ATOMIC_RELAXED);
    __atomic_store(&gSharedGaze.srcUvX[1], &uvX[1], __ATOMIC_RELAXED);
    __atomic_store(&gSharedGaze.srcUvY[0], &uvY[0], __ATOMIC_RELAXED);
    __atomic_store(&gSharedGaze.srcUvY[1], &uvY[1], __ATOMIC_RELAXED);
    __atomic_store(&gSharedGaze.roiRadiusFrac, &radFrac, __ATOMIC_RELAXED);
    __atomic_store_n(&gSharedGaze.eyeTrackActive, gSt.eyeTrackActive ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gSharedGaze.eyeTrackHwValid, gSt.eyeTrackHwValid ? 1u : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gSharedGaze.version, kSfVrSharedGazeVersion, __ATOMIC_RELAXED);
    __atomic_store_n(&gSharedGaze.flags, gazeFlags, __ATOMIC_RELAXED);
    __atomic_store(&gSharedGaze.sampleMonoNs, &tsNs, __ATOMIC_RELAXED);
    __atomic_store_n(&gSharedGaze.eyeRenderW, ew16, __ATOMIC_RELAXED);
    __atomic_store_n(&gSharedGaze.eyeRenderH, eh16, __ATOMIC_RELAXED);
    __atomic_store_n(&gSharedGaze.frameIndex, fIdx, __ATOMIC_RELAXED);
    __atomic_store_n(&gSharedGaze.submitImg[0], gSt.lastAppSubmitImg[0], __ATOMIC_RELAXED);
    __atomic_store_n(&gSharedGaze.submitImg[1], gSt.lastAppSubmitImg[1], __ATOMIC_RELAXED);
    for (uint32_t i = 0u; i < kSfVrSharedGazeRingSlots; ++i) {
        __atomic_store_n(&gSharedGaze.submitRingImgs[i], gSt.submitRingImgs[i], __ATOMIC_RELAXED);
    }
    sfEndVrSharedGazeWrite(gSharedGaze);
}

static void filterStereoGazeAndPublishLocked() {
    if (gSt.eyeTrackMode == 0) {
        gSt.curGazeHeadTanX[0] = gSt.curGazeHeadTanX[1] = 0.0f;
        gSt.curGazeHeadTanY[0] = gSt.curGazeHeadTanY[1] = 0.0f;
        gSt.filtGazeHeadTanX = gSt.filtGazeHeadTanY = 0.0f;
        gSt.hasFiltGaze = false;
        publishSharedGazeLocked();
        return;
    }

    if (gSt.eyeTrackActive) {
        float rawHx[2] = {}, rawHy[2] = {};
        for (int e = 0; e < 2; e++) {
            const EyeGeometry& eg = gSt.eyeGeom[e];
            float spanX = (eg.tanR - eg.tanL > 1e-3f) ? (eg.tanR - eg.tanL) : 2.0f;
            float spanY = (eg.tanU - eg.tanD > 1e-3f) ? (eg.tanU - eg.tanD) : 2.0f;
            float nx = fmaxf(-1.0f, fminf(1.0f, gSt.gazeNdc[e].v[0]));
            float ny = fmaxf(-1.0f, fminf(1.0f, gSt.gazeNdc[e].v[1]));
            if (eg.valid) {
                float gx = 0.5f * (eg.tanL + eg.tanR) + 0.5f * nx * spanX;
                float gy = 0.5f * (eg.tanD + eg.tanU) + 0.5f * ny * spanY;
                float gz = -1.0f;
                float hx = eg.R[0] * gx + eg.R[1] * gy + eg.R[2] * gz;
                float hy = eg.R[3] * gx + eg.R[4] * gy + eg.R[5] * gz;
                float hz = eg.R[6] * gx + eg.R[7] * gy + eg.R[8] * gz;
                float denom = (-hz > 1e-4f) ? (-hz) : 1e-4f;
                rawHx[e] = hx / denom;
                rawHy[e] = hy / denom;
            } else {
                rawHx[e] = nx;
                rawHy[e] = ny;
            }
        }

        // Joint binocular VOR-safe smooth filter + saccade bypass:
        // - Never freezes gaze inside a dead-zone (so Vestibulo-Ocular Reflex head sway tracks smoothly every frame!).
        // - Dampens sub-pixel CDSP sensor noise (alpha=0.55 near 0) while reaching 1.0 smoothly by ~0.35 deg (0.006 rad).
        float cycX = 0.5f * (rawHx[0] + rawHx[1]);
        float cycY = 0.5f * (rawHy[0] + rawHy[1]);
        float d0 = hypotf(rawHx[0] - gSt.curGazeHeadTanX[0], rawHy[0] - gSt.curGazeHeadTanY[0]);
        float d1 = hypotf(rawHx[1] - gSt.curGazeHeadTanX[1], rawHy[1] - gSt.curGazeHeadTanY[1]);
        float cycDist = hypotf(cycX - gSt.filtGazeHeadTanX, cycY - gSt.filtGazeHeadTanY);
        float maxDist = fmaxf(cycDist, fmaxf(d0, d1));

        float alphaGaze = 1.0f;
        if (gSt.hasFiltGaze && gSt.eyeTrackMode != 2 && maxDist < 0.0060f) {
            float t = maxDist / 0.0060f;
            float s = t * t * (3.0f - 2.0f * t);
            alphaGaze = 0.55f + 0.45f * s;
        }

        for (int e = 0; e < 2; e++) {
            gSt.curGazeHeadTanX[e] += alphaGaze * (rawHx[e] - gSt.curGazeHeadTanX[e]);
            gSt.curGazeHeadTanY[e] += alphaGaze * (rawHy[e] - gSt.curGazeHeadTanY[e]);
        }
        gSt.filtGazeHeadTanX = 0.5f * (gSt.curGazeHeadTanX[0] + gSt.curGazeHeadTanX[1]);
        gSt.filtGazeHeadTanY = 0.5f * (gSt.curGazeHeadTanY[0] + gSt.curGazeHeadTanY[1]);
        gSt.hasFiltGaze = true;
    }
    // Note: when !gSt.eyeTrackActive (post-blink hold expiry / temporary tracking dropout),
    // curGazeHeadTanX/Y is intentionally FROZEN in place rather than decaying x0.88 toward (0,0),
    // preventing involuntary ROI drift-and-snap transients while standing still!

    publishSharedGazeLocked();
}

// 4-phase Antithetic Rotated-Grid Super-Sampling (RGSS):
// Consecutive frames form exact antithetic pairs [(+a,+b), (-a,-b)] and [(-b,+a), (+b,-a)] that
// cancel 1st-order sub-pixel bias in 2 frames (40 Hz @ 80 Hz HMD), eliminating the 10 Hz 4-frame
// negative-diagonal drift present in 8-phase Halton(2, 3).
static void rgss4Jitter(uint32_t phaseIdx, float& outJx, float& outJy) {
    switch (phaseIdx & 3u) {
        case 0u: outJx =  0.125f; outJy =  0.375f; break;
        case 1u: outJx = -0.125f; outJy = -0.375f; break;
        case 2u: outJx = -0.375f; outJy =  0.125f; break;
        default: outJx =  0.375f; outJy = -0.125f; break;
    }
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
    bool forceReset, float outCols[16], bool& outReverseZ, float& outReset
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
    const bool allowSourceInchScale =
        (gSt.engineProfile == SF_ENGINE_SOURCE_DXVK9) || (gSt.engineProfile == SF_ENGINE_GENERIC);
    const float unitScaleThresh = (gSt.engineProfile == SF_ENGINE_SOURCE_DXVK9) ? 0.5f : 1.5f;
    float appUnitScale = 1.0f;
    if (allowSourceInchScale && nearZ > unitScaleThresh) {
        // Source Engine passes nearZ/farZ in inches (~43 units/m) while OpenVR hmdPose is in meters!
        // Unity/Unreal profiles explicitly lock appUnitScale = 1.0 (metric).
        appUnitScale = 43.0f;
        nearZ /= appUnitScale;
        farZ  /= appUnitScale;
    }
    float invNear = 1.0f / nearZ;
    float invFar  = (farZ > nearZ * 2.0f) ? (1.0f / farZ) : 0.0f;
    const auto& P = depthInfo.mProjection;
    if (fabsf(P.m[2][2]) > 1e-4f && fabsf(P.m[2][3]) > 1e-4f && P.m[3][2] < -0.5f) {
        // Normalize depthInfo.mProjection to meters as well: when P23/P22 > unitScaleThresh (e.g. HL2VR P22=-1.0001, P23=-2.10),
        // mProjection is in Source units and must be multiplied by 43.0 so 3D translation parallax is not 43x too small!
        float rawInvNear = P.m[2][2] / P.m[2][3];
        float rawInvFar  = (1.0f + P.m[2][2]) / P.m[2][3];
        if (rawInvNear > 1e-4f) {
            float rawNearUnits = 1.0f / rawInvNear;
            float projUnitScale = (allowSourceInchScale && rawNearUnits > unitScaleThresh) ? 43.0f : 1.0f;
            float candInvNear = rawInvNear * projUnitScale;
            float candInvFar  = rawInvFar  * projUnitScale;
            if (candInvNear > 0.01f && candInvNear < 500.0f && candInvFar >= 0.0f && candInvFar < candInvNear) {
                invNear = candInvNear;
                invFar  = candInvFar;
            }
        }
    }
    float c1 = (invFar - invNear) / (zNormFar - zNormNear);
    float c0 = invNear - c1 * zNormNear;

    float dx = tx1 - tx0;
    float dy = ty1 - ty0;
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
    publishSharedGazeLocked();
    *pnWidth = sw;
    *pnHeight = sh;
}

static bool isProjJitterEnabled() {
    // Default OFF in VR: global GetProjectionMatrix jitter either shakes the un-accumulated 92.75% periphery
    // or pushes 2496^2x2 past the 12.5 ms 80 Hz VSync cliff, whereas 1000 Hz IMU natural head micro-motion
    // already provides continuous non-oscillatory sub-pixel sampling inside the eye-tracked foveal ROI.
    // Set SF_VR_SGSR2_JITTER=1 to explicitly enable 4-phase RGSS projection jitter.
    const char* jitEnv = getenv("SF_VR_SGSR2_JITTER");
    return (jitEnv && strcmp(jitEnv, "1") == 0);
}

static bool shouldApplyJitter(int eEye, uint32_t& outW, uint32_t& outH) {
    if (eEye != 0 && eEye != 1) return false;
    if (!isProjJitterEnabled()) return false;
    if (gSt.dispMode != DISP_SGSR2 && gSt.dispMode != DISP_SGSR2_SPLIT) return false;
    // Start jittering only once steady-state 3D depth frames are active and warmup/mode-switch drain completed
    if (!gSt.sgsr2DepthActive || gSt.sgsr2Submits[0] < 8 || gSt.sgsr2WarmupLeft > 0) return false;
    outW = (gSt.inW > 0) ? gSt.inW : ((gSt.scaledRecW > 0) ? gSt.scaledRecW : 1536u);
    outH = (gSt.inH > 0) ? gSt.inH : ((gSt.scaledRecH > 0) ? gSt.scaledRecH : 1536u);
    return outW >= 64 && outH >= 64;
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

    // Always track stereo rendered frames in projFifo across ALL modes from Frame 0 (pushing {0, 0, false}
    // when unjittered!) so Source Engine mat_queue_mode 2 + dxvk-submit in-flight frames keep exact d == 0
    // correspondence across startup and live SGSR1 <-> SGSR2 mode switches.
    double now = nowMs();
    bool fifoEmpty = (gSt.projFifoWrite == gSt.projFifoRead);
    bool newFrame = false;
    if (eEye == 0 && gSt.lastProjEye < 0) {
        newFrame = true;
    } else if (eEye == 0 && gSt.lastProjEye == 1 &&
               (fifoEmpty || gSt.waitPoseCalls != gSt.lastProjWaitSeq || (now - gSt.lastProjFrameMs) > 2.5)) {
        newFrame = true;
    }
    bool wantJit = shouldApplyJitter(eEye, w, h);
    if (newFrame) {
        if (wantJit) {
            uint32_t phaseIdx = gSt.haltonPhaseIdx++;
            rgss4Jitter(phaseIdx, gSt.curFrameJx, gSt.curFrameJy);
            gSt.curFrameJittered = true;
        } else {
            gSt.curFrameJx = 0.0f;
            gSt.curFrameJy = 0.0f;
            gSt.curFrameJittered = false;
        }
        gSt.projFifo[gSt.projFifoWrite++ & 31u] = {
            gSt.curFrameJx, gSt.curFrameJy, gSt.curFrameJittered, true, false,
            gSt.hasWaitHmdPose, gSt.lastWaitHmdPose
        };
        gSt.lastProjWaitSeq = gSt.waitPoseCalls;
        gSt.lastProjFrameMs = now;
    }
    gSt.lastProjEye = eEye;

    if (gSt.curFrameJittered && wantJit) {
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
        unsigned long long bestTicks = 50ull;  // Ignore idle softapmanager threads (<0.5s CPU ticks)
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

struct AffinitySyncPlan {
    int      action = 0;  // 0 = none, 1 = restore all 0-7 + uclamp 0, 2 = apply game thread layout
    int32_t  submitTid = 0;
    uint32_t uclampMin = 0;
    bool     firstApply = false;
};

static bool applyThreadUclampMin(int32_t tid, uint32_t utilMin) {
#if defined(__linux__) && defined(SYS_sched_setattr)
    if (tid <= 0) return false;
    struct SfSchedAttr {
        uint32_t size;
        uint32_t sched_policy;
        uint64_t sched_flags;
        int32_t  sched_nice;
        uint32_t sched_priority;
        uint64_t sched_runtime;
        uint64_t sched_deadline;
        uint64_t sched_period;
        uint32_t sched_util_min;
        uint32_t sched_util_max;
    };
    static_assert(sizeof(SfSchedAttr) == 56, "Linux sched_attr ABI");
    constexpr uint64_t kKeepPolicy = 0x08ull;
    constexpr uint64_t kKeepParams = 0x10ull;
    constexpr uint64_t kUtilClampMin = 0x20ull;
    SfSchedAttr attr = {};
    attr.size = sizeof(attr);
    attr.sched_flags = kKeepPolicy | kKeepParams | kUtilClampMin;
    attr.sched_util_min = (utilMin > 1024u) ? 1024u : utilMin;
    return syscall(SYS_sched_setattr, static_cast<pid_t>(tid), &attr, 0u) == 0;
#else
    (void)tid;
    (void)utilMin;
    return false;
#endif
}

static AffinitySyncPlan planThreadAffinitySyncLocked(double now) {
    AffinitySyncPlan p = {};
    if (sysconf(_SC_NPROCESSORS_CONF) < 8) return p;
    if (!gSt.affinityOn) {
        if (!gSt.affinityApplied) return p;
        gSt.affinityApplied = false;
        gSt.pinnedSubmitTid = 0;
        p.action = 1;
        return p;
    }

    bool needSubmitPin = (gSt.submitTid > 0 && gSt.pinnedSubmitTid != gSt.submitTid &&
                          (now - gSt.lastAffinityScanMs) >= 500.0);
    double scanIntervalMs = (gSt.affinityScanCount >= 6u) ? 10000.0 : 3000.0;
    if (gSt.affinityApplied && !needSubmitPin && (now - gSt.lastAffinityScanMs) < scanIntervalMs) {
        return p;
    }
    int32_t effUclamp = (gSt.uclampOverride >= 0) ? gSt.uclampOverride : 0;
    p.action = 2;
    p.submitTid = gSt.submitTid;
    p.uclampMin = static_cast<uint32_t>(effUclamp);
    p.firstApply = !gSt.affinityApplied;
    gSt.affinityApplied = true;
    gSt.lastAffinityScanMs = now;
    gSt.affinityScanCount++;
    if (gSt.submitTid > 0) gSt.pinnedSubmitTid = gSt.submitTid;
    return p;
}

static void executeThreadAffinitySyncUnlocked(const AffinitySyncPlan& plan) {
    if (plan.action == 0) return;
    int32_t mainT = static_cast<int32_t>(getpid());
    if (plan.action == 1) {
        applyThreadUclampMin(mainT, 0u);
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
        logMsg("CPU affinity disabled -> restored cores 0-7 and uclamp_min=0");
        return;
    }

    int softapCore = detectSoftapCore();
    bool uclampOk = applyThreadUclampMin(mainT, plan.uclampMin);
    char mainComm[32] = {};
    {
        char mpath[64] = {};
        snprintf(mpath, sizeof(mpath), "/proc/self/task/%d/comm", mainT);
        int mfd = open(mpath, O_RDONLY | O_CLOEXEC);
        if (mfd >= 0) {
            ssize_t mn = read(mfd, mainComm, sizeof(mainComm) - 1);
            close(mfd);
            while (mn > 0 && (mainComm[mn - 1] == '\n' || mainComm[mn - 1] == '\r')) mainComm[--mn] = '\0';
        }
    }

    // First pass: find the hottest game render worker (matching mainComm / RenderThread / UnityGfx,
    // excluding mainT and DXVK/VKD3D threads) and detect dxvk-cs so dual-worker titles split 1:1.
    int32_t renderTid = 0;
    unsigned long long bestWorkerTicks = 0;
    bool hasDxvkCs = false;
    if (DIR* td1 = opendir("/proc/self/task")) {
        while (dirent* te = readdir(td1)) {
            int32_t tid = atoi(te->d_name);
            if (tid <= 0 || tid == mainT) continue;
            char spath[64] = {};
            snprintf(spath, sizeof(spath), "/proc/self/task/%d/stat", tid);
            int sfd = open(spath, O_RDONLY | O_CLOEXEC);
            if (sfd < 0) continue;
            char sbuf[512] = {};
            ssize_t sn = read(sfd, sbuf, sizeof(sbuf) - 1);
            close(sfd);
            if (sn <= 0) continue;
            const char* lp = strchr(sbuf, '(');
            const char* rp = strrchr(sbuf, ')');
            if (!lp || !rp || rp <= lp) continue;
            char tcomm[32] = {};
            size_t clen = static_cast<size_t>(rp - (lp + 1));
            if (clen >= sizeof(tcomm)) clen = sizeof(tcomm) - 1;
            memcpy(tcomm, lp + 1, clen);
            tcomm[clen] = '\0';
            if (strcmp(tcomm, "dxvk-cs") == 0) {
                hasDxvkCs = true;
                continue;
            }
            if (strcmp(tcomm, "dxvk-submit") == 0 ||
                strcmp(tcomm, "dxvk-queue") == 0 || strcmp(tcomm, "vkd3d_queue") == 0) {
                continue;
            }
            bool renderCand = (mainComm[0] && strcmp(tcomm, mainComm) == 0) ||
                              strncmp(tcomm, "RenderThread", 12) == 0 ||
                              strncmp(tcomm, "UnityGfx", 8) == 0;
            if (!renderCand) continue;
            const char* q = rp + 2;
            unsigned long long ut = 0, st = 0;
            for (int fi = 0; fi <= 12 && *q; fi++) {
                while (*q == ' ') q++;
                if (!*q) break;
                if (fi == 11) ut = strtoull(q, nullptr, 10);
                else if (fi == 12) st = strtoull(q, nullptr, 10);
                while (*q && *q != ' ') q++;
            }
            if ((ut + st) >= bestWorkerTicks) {
                bestWorkerTicks = ut + st;
                renderTid = tid;
            }
        }
        closedir(td1);
    }

    int fastCount = 0;
    for (int c = 2; c <= 4; c++) {
        if (c != softapCore) fastCount++;
    }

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
        // When a separate game render worker exists, keep it on 3.15 GHz {2,3,4} while letting dxvk-cs
        // span {2..6} so dxvk-cs escapes SLAM + RenderWorker contention (~0.17 ms vs 0.96 ms wait).
        bool isPrimaryFastWorker = (renderTid > 0) ? (tid == renderTid) : (strcmp(comm, "dxvk-cs") == 0);
        bool isRenderCrit = isPrimaryFastWorker ||
                            strcmp(comm, "dxvk-cs") == 0 ||
                            (plan.submitTid > 0 && tid == plan.submitTid) ||
                            strcmp(comm, "dxvk-submit") == 0 ||
                            strcmp(comm, "dxvk-queue") == 0 ||
                            strcmp(comm, "vkd3d_queue") == 0;
        if (tid == mainT) {
            CPU_SET(7, &set);
        } else if (isPrimaryFastWorker && fastCount >= 2) {
            for (int c = 2; c <= 4; c++) {
                if (c != softapCore) CPU_SET(c, &set);
            }
        } else if (isRenderCrit) {
            for (int c = 2; c <= 6; c++) {
                if (c != softapCore) CPU_SET(c, &set);
            }
        } else {
            CPU_SET(5, &set);
            CPU_SET(6, &set);
        }
        sched_setaffinity(tid, sizeof(set), &set);
    }
    closedir(td);
    if (plan.firstApply) {
        logMsg("CPU affinity pinned: main=%d->CPU7(uclamp=%u,ok=%d) heavy(render=%d,dxvk-cs)->CPU2-4 submit=%d->CPU2-6 helpers->5-6 (softap=%d)",
               mainT, plan.uclampMin, uclampOk ? 1 : 0, renderTid, plan.submitTid, softapCore);
    }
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
        double tWaitNow = nowMs();
        char livePath[256] = {};
        bool doPollLive = false;
        {
            SpinGuard lk;
            if (gSt.mainTid == 0) gSt.mainTid = static_cast<int32_t>(getpid());
            loadInitialPathsAndTarget();
            doPollLive = claimLivePollPathLocked(tWaitNow, livePath);
            gSt.waitPoseCalls++;
            if (hasRenderPtr && pRenderPoseArray[0].bPoseIsValid &&
                isRigidPose34(pRenderPoseArray[0].mDeviceToAbsoluteTracking, 10000.0f)) {
                gSt.lastWaitHmdPose = pRenderPoseArray[0].mDeviceToAbsoluteTracking;
                gSt.hasWaitHmdPose = true;
            } else if (hasGamePtr && pGamePoseArray[0].bPoseIsValid &&
                       isRigidPose34(pGamePoseArray[0].mDeviceToAbsoluteTracking, 10000.0f)) {
                gSt.lastWaitHmdPose = pGamePoseArray[0].mDeviceToAbsoluteTracking;
                gSt.hasWaitHmdPose = true;
            } else {
                gSt.hasWaitHmdPose = false;
            }
        }
        if (doPollLive) {
            char liveBuf[512] = {};
            if (readLiveConfigFileUnlocked(livePath, liveBuf) > 0) {
                SpinGuard lk;
                applyLiveConfigBufferLocked(liveBuf);
            }
        }
    }
    return rc;
}

static void hook_CompositorClearLastSubmittedFrame(void* self) {
    using PFN_Clear = void (*)(void*);
    auto orig = reinterpret_cast<PFN_Clear>(gSt.origCompVtbl[gSt.compClearSlot]);
    if (orig) orig(self);
    if (gSt.sceneActive) {
        SpinGuard lk;
        gSt.prevEyeValid[0] = false;
        gSt.prevEyeValid[1] = false;
        gSt.sgsr2WarmupLeft = 4;
    }
}

static void hook_CompositorPostPresentHandoff(void* self) {
    using PFN_Handoff = void (*)(void*);
    auto orig = reinterpret_cast<PFN_Handoff>(gSt.origCompVtbl[gSt.compHandoffSlot]);
    if (orig) orig(self);
    if (gSt.sceneActive) {
        SpinGuard lk;
        gSt.handoffsSinceSubmit++;
        // Safe skipped-frame drain (100% immune to Submit -> WaitGetPoses -> PostPresentHandoff interleaving!):
        // - Normal Submit -> [WaitGetPoses] -> PostPresentHandoff has handoffsSinceSubmit == 1 (never pops!).
        // - A genuinely skipped Submit produces handoffsSinceSubmit >= 2 (or pre-first-submit handoff) while
        //   unpopped projections sit in projFifo, popping the exact skipped slot.
        if ((gSt.handoffsSinceSubmit >= 2u || gSt.totalStereoSubmits == 0u) &&
            gSt.projFifoWrite > gSt.projFifoRead) {
            gSt.projFifoRead++;
        }
    }
}

static void popStereoJitterSlotLocked(int eEye) {
    if (eEye != 0) return;
    gSt.totalStereoSubmits++;
    gSt.handoffsSinceSubmit = 0;
    bool fifoResync = false;
    uint64_t inFlight = (gSt.projFifoWrite >= gSt.projFifoRead) ? (gSt.projFifoWrite - gSt.projFifoRead) : 0u;
    if (inFlight > 4u) {
        gSt.projFifoRead = gSt.projFifoWrite - 1u;
        inFlight = 1u;
        fifoResync = true;
        gSt.jitHeldWaits++;
    }
    if (inFlight > 0u) {
        int64_t wantSlot = static_cast<int64_t>(gSt.projFifoRead) + static_cast<int64_t>(gSt.jitterRingOff);
        if (wantSlot < 0) wantSlot = 0;
        uint64_t readSlot = static_cast<uint64_t>(wantSlot);
        if (readSlot >= gSt.projFifoWrite) readSlot = gSt.projFifoWrite - 1u;
        gSt.latchedSubmitJit = gSt.projFifo[readSlot & 31u];
        gSt.latchedSubmitJit.valid = true;
        gSt.latchedSubmitJit.resync = fifoResync;
        gSt.projFifoRead++;
    } else {
        gSt.latchedSubmitJit = {0.0f, 0.0f, false, false, fifoResync};
    }
}

static bool computeRoiTileRect(
    const EyeGeometry& eg, float eyeGazeTanX, float eyeGazeTanY,
    float tanX0, float tanX1, float tanY0, float tanY1,
    float rBoundTan, int32_t padPx, uint32_t targetW, uint32_t targetH,
    VkRect2D& outRect
) {
    outRect = {{0, 0}, {targetW, targetH}};
    if (rBoundTan <= 0.0f || fabsf(tanX1 - tanX0) <= 1e-4f || fabsf(tanY1 - tanY0) <= 1e-4f) {
        return true;
    }
    float uMinB = 1.0f, uMaxB = 0.0f, vMinB = 1.0f, vMaxB = 0.0f;
    for (int cyi = -1; cyi <= 1; cyi += 2) {
        for (int cxi = -1; cxi <= 1; cxi += 2) {
            float hx = eyeGazeTanX + static_cast<float>(cxi) * rBoundTan;
            float hy = eyeGazeTanY + static_cast<float>(cyi) * rBoundTan;
            float hz = -1.0f;
            float ex = eg.R[0] * hx + eg.R[3] * hy + eg.R[6] * hz;
            float ey = eg.R[1] * hx + eg.R[4] * hy + eg.R[7] * hz;
            float ez = eg.R[2] * hx + eg.R[5] * hy + eg.R[8] * hz;
            if (-ez <= 1e-3f) {
                return true;
            }
            float invZ = 1.0f / (-ez);
            float cu = ((ex * invZ) - tanX0) / (tanX1 - tanX0);
            float cv = ((ey * invZ) - tanY0) / (tanY1 - tanY0);
            if (cu < uMinB) uMinB = cu;
            if (cu > uMaxB) uMaxB = cu;
            if (cv < vMinB) vMinB = cv;
            if (cv > vMaxB) vMaxB = cv;
        }
    }
    int32_t sx0 = static_cast<int32_t>(floorf(uMinB * static_cast<float>(targetW))) - padPx;
    int32_t sy0 = static_cast<int32_t>(floorf(vMinB * static_cast<float>(targetH))) - padPx;
    int32_t sx1 = static_cast<int32_t>(ceilf(uMaxB  * static_cast<float>(targetW))) + padPx;
    int32_t sy1 = static_cast<int32_t>(ceilf(vMaxB  * static_cast<float>(targetH))) + padPx;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx1 > static_cast<int32_t>(targetW)) sx1 = static_cast<int32_t>(targetW);
    if (sy1 > static_cast<int32_t>(targetH)) sy1 = static_cast<int32_t>(targetH);
    if (sx1 <= sx0 || sy1 <= sy0) {
        outRect = {{0, 0}, {targetW >= 32u ? 32u : targetW, targetH >= 32u ? 32u : targetH}};
        return false;
    }
    // Align renderArea / scissor to 32x32 Adreno GMEM / UBWC tile boundaries
    sx0 &= ~31;
    sy0 &= ~31;
    sx1 = (sx1 + 31) & ~31;
    sy1 = (sy1 + 31) & ~31;
    if (sx1 > static_cast<int32_t>(targetW)) sx1 = static_cast<int32_t>(targetW);
    if (sy1 > static_cast<int32_t>(targetH)) sy1 = static_cast<int32_t>(targetH);
    outRect.offset = {sx0, sy0};
    outRect.extent = {static_cast<uint32_t>(sx1 - sx0), static_cast<uint32_t>(sy1 - sy0)};
    return true;
}

// Emits zero-overdraw 5-scissor GMEM partition draws over [0..outW) x [0..outH):
// up to 4 disjoint outer peripheral strips (`periphPipe`) + 1 inner foveal box (`foveaPipe`).
static void emitFiveScissorDraws(
    const VkDispatch& v, VkCommandBuffer cb,
    uint32_t outW, uint32_t outH,
    const VkRect2D& fovRect, bool hasFoveaRect,
    VkPipeline periphPipe, VkPipeline foveaPipe
) {
    const int32_t dW = static_cast<int32_t>(outW);
    const int32_t dH = static_cast<int32_t>(outH);
    const int32_t fX0 = fovRect.offset.x;
    const int32_t fY0 = fovRect.offset.y;
    const int32_t fX1 = fX0 + static_cast<int32_t>(fovRect.extent.width);
    const int32_t fY1 = fY0 + static_cast<int32_t>(fovRect.extent.height);

    v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, periphPipe);
    if (!hasFoveaRect || fX1 <= fX0 || fY1 <= fY0) {
        VkRect2D fullSc = {{0, 0}, {outW, outH}};
        v.CmdSetScissor(cb, 0, 1, &fullSc);
        v.CmdDraw(cb, 3, 1, 0, 0);
        return;
    }
    if (fY0 > 0) {
        VkRect2D topSc = {{0, 0}, {outW, static_cast<uint32_t>(fY0)}};
        v.CmdSetScissor(cb, 0, 1, &topSc);
        v.CmdDraw(cb, 3, 1, 0, 0);
    }
    if (fY1 < dH) {
        VkRect2D botSc = {{0, fY1}, {outW, static_cast<uint32_t>(dH - fY1)}};
        v.CmdSetScissor(cb, 0, 1, &botSc);
        v.CmdDraw(cb, 3, 1, 0, 0);
    }
    if (fX0 > 0) {
        VkRect2D leftSc = {{0, fY0}, {static_cast<uint32_t>(fX0), static_cast<uint32_t>(fY1 - fY0)}};
        v.CmdSetScissor(cb, 0, 1, &leftSc);
        v.CmdDraw(cb, 3, 1, 0, 0);
    }
    if (fX1 < dW) {
        VkRect2D rightSc = {{fX1, fY0}, {static_cast<uint32_t>(dW - fX1), static_cast<uint32_t>(fY1 - fY0)}};
        v.CmdSetScissor(cb, 0, 1, &rightSc);
        v.CmdDraw(cb, 3, 1, 0, 0);
    }
    v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, foveaPipe);
    v.CmdSetScissor(cb, 0, 1, &fovRect);
    v.CmdDraw(cb, 3, 1, 0, 0);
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
    if (vd->m_nImage == 0 || vd->m_pDevice == VK_NULL_HANDLE || vd->m_pPhysicalDevice == VK_NULL_HANDLE ||
        vd->m_pInstance == VK_NULL_HANDLE || vd->m_pQueue == VK_NULL_HANDLE ||
        vd->m_nWidth < 384 || vd->m_nHeight < 384 || !classifyVkFmt(vd->m_nFormat, appFmt, unormFmt, isSrgb)) {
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
    if (eyeInW < 384 || eyeInH < 384) {
        return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
    }

    VkImage outVkImg = VK_NULL_HANDLE;
    uint32_t outW = 0, outH = 0;
    float eyeGazeTanX = 0.0f, eyeGazeTanY = 0.0f;
    void* zcCompObj = nullptr;
    void* getSubmitTexPtr = nullptr;
    void* zcSubmitPtr = nullptr;
    int32_t snapDispMode = DISP_SGSR1;
    int32_t snapCompareMode = COMPARE_FGPU;
    int32_t snapRoiLowPx = 616;
    float snapSharpness = 0.45f;
    bool snapHudOn = false;
    bool snapFxaaOn = true;
    int32_t snapEyeTrackMode = 0;
    bool snapEyeTrackActive = false;
    bool snapGazeForceNeutral = false;
    float snapGazeProtectTanBonus = 0.0f;
    bool snapZeroCopyOn = false;
    float snapJitSx = 1.0f, snapJitSy = 1.0f;
    EyeGeometry eg = {};
    OpenVrState::ProjJitterSlot js = {};
    AffinitySyncPlan affPlan = {};
    SfGazeBrokerPacket brokerPkt = {};
    bool haveFreshBroker = false;
    if (eEye == 0) {
        char livePath[256] = {};
        char brokerPath[256] = {};
        bool doPollLive = false;
        bool wantBroker = false;
        {
            SpinGuard lk;
            loadInitialPathsAndTarget();
            doPollLive = claimLivePollPathLocked(tCall0, livePath);
            if (gSt.eyeTrackMode == 1 && gSt.gazeBrokerPath[0] != '\0') {
                memcpy(brokerPath, gSt.gazeBrokerPath, sizeof(brokerPath));
                wantBroker = true;
            }
        }
        if (doPollLive) {
            char liveBuf[512] = {};
            if (readLiveConfigFileUnlocked(livePath, liveBuf) > 0) {
                SpinGuard lk;
                applyLiveConfigBufferLocked(liveBuf);
                if (gSt.eyeTrackMode == 1 && gSt.gazeBrokerPath[0] != '\0') {
                    memcpy(brokerPath, gSt.gazeBrokerPath, sizeof(brokerPath));
                    wantBroker = true;
                }
            }
        }
        if (wantBroker) {
            haveFreshBroker = readFreshGazeBrokerUnlocked(brokerPath, brokerPkt);
        }
    }
    {
        SpinGuard lk;
        int32_t curTid = static_cast<int32_t>(syscall(SYS_gettid));
        int32_t procMainTid = static_cast<int32_t>(getpid());
        if (gSt.mainTid == 0) gSt.mainTid = procMainTid;
        if (curTid != procMainTid) gSt.submitTid = curTid;
        loadInitialPathsAndTarget();
        popStereoJitterSlotLocked(eEye);
        affPlan = planThreadAffinitySyncLocked(tCall0);
        refreshEyeGeometryIfNeeded(eEye);
        bool isSbsThisSubmit = hasSubrect && ((uHi - uLo) >= 0.40f && (uHi - uLo) <= 0.55f);
        bool metaChanged = (gSt.lastEyeUFlip[eEye] != uFlipped) ||
                           (gSt.lastEyeVFlip[eEye] != vFlipped) ||
                           (gSt.lastAppSubmitImg[eEye] != vd->m_nImage) ||
                           (gSt.lastSubmitIsSbs != isSbsThisSubmit) ||
                           (gSt.inW != eyeInW) || (gSt.inH != eyeInH);
        if ((gSt.inW != 0u && gSt.inW != eyeInW) || (gSt.inH != 0u && gSt.inH != eyeInH)) {
            for (uint32_t ri = 0u; ri < kSfVrSharedGazeRingSlots; ++ri) gSt.submitRingImgs[ri] = 0ULL;
            gSt.submitRingCursor = 0u;
            gSt.lastAppSubmitImg[0] = 0ULL;
            gSt.lastAppSubmitImg[1] = 0ULL;
            metaChanged = true;
        }
        gSt.lastEyeUFlip[eEye] = uFlipped;
        gSt.lastEyeVFlip[eEye] = vFlipped;
        gSt.lastAppSubmitImg[eEye] = vd->m_nImage;
        if (vd->m_nImage != 0ULL) {
            bool inRing = false;
            for (uint32_t ri = 0u; ri < kSfVrSharedGazeRingSlots; ++ri) {
                if (gSt.submitRingImgs[ri] == vd->m_nImage) { inRing = true; break; }
            }
            if (!inRing) {
                gSt.submitRingImgs[gSt.submitRingCursor++ & (kSfVrSharedGazeRingSlots - 1u)] = vd->m_nImage;
                metaChanged = true;
            }
        }
        gSt.lastSubmitIsSbs = isSbsThisSubmit;
        gSt.inW = eyeInW;
        gSt.inH = eyeInH;
        if (eEye == 0 && (gSt.waitPoseCalls == 0 || gSt.lastGazeWaitSeq != gSt.waitPoseCalls)) {
            refreshEyeGeometryIfNeeded(1);
            pollEyeGazeLocked(haveFreshBroker, brokerPkt);
            filterStereoGazeAndPublishLocked();
            gSt.lastGazeWaitSeq = gSt.waitPoseCalls;
        } else if (metaChanged) {
            publishSharedGazeLocked();
        }
        eyeGazeTanX = gSt.curGazeHeadTanX[eEye];
        eyeGazeTanY = gSt.curGazeHeadTanY[eEye];

        if (gSt.scaledRecW > 0 && eyeInW == gSt.scaledRecW && eyeInH == gSt.scaledRecH && gSt.origRecW > 0) {
            outW = gSt.origRecW;
            outH = gSt.origRecH;
        } else if (gSt.origRecW > eyeInW) {
            outW = gSt.origRecW;
            outH = gSt.origRecH;
        } else {
            float s = (gSt.renderScale >= 0.35f && gSt.renderScale <= 1.00f) ? gSt.renderScale : (5.0f / 7.0f);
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
        // Phase 3 Zero-Copy GetSubmitTexture is active for ALL upscaled modes including SGSR 2,
        // and bridges <029 apps (Unity XRSDKOpenVR / UE4 OpenVRv1_5_17) through host IVRCompositor_029!
        if (outW > 0 && gSt.zeroCopyOn && gSt.zcWarmupFrames == 0 && self == gSt.compObj) {
            if (gSt.compVer >= 29 && gSt.origCompVtbl[5] != nullptr && gSt.origCompVtbl[6] != nullptr) {
                zcCompObj = self;
                getSubmitTexPtr = gSt.origCompVtbl[5];
                zcSubmitPtr = gSt.origCompVtbl[6];
            } else if (gSt.compVer < 29) {
                if (!gSt.triedComp029 && gSt.coreObj && gSt.origCoreVtbl[3]) {
                    gSt.triedComp029 = true;
                    using PFN_GetGen = void* (*)(void*, const char*, int*);
                    int err29 = 0;
                    void* c29 = reinterpret_cast<PFN_GetGen>(gSt.origCoreVtbl[3])(gSt.coreObj, "IVRCompositor_029", &err29);
                    if (c29 && err29 == 0) {
                        void** vt29 = *reinterpret_cast<void***>(c29);
                        if (vt29 && vt29 != gSt.hookCompVtbl && vt29[5] != nullptr && vt29[6] != nullptr) {
                            gSt.comp029Obj = c29;
                            gSt.comp029GetSubmitTexFn = vt29[5];
                            gSt.comp029SubmitFn = vt29[6];
                        }
                    }
                }
                if (gSt.comp029Obj && gSt.comp029GetSubmitTexFn && gSt.comp029SubmitFn) {
                    zcCompObj = gSt.comp029Obj;
                    getSubmitTexPtr = gSt.comp029GetSubmitTexFn;
                    zcSubmitPtr = gSt.comp029SubmitFn;
                }
            }
        }

        snapDispMode = gSt.dispMode;
        snapCompareMode = gSt.compareMode;
        snapRoiLowPx = gSt.roiLowPx;
        snapSharpness = gSt.sharpness;
        snapHudOn = gSt.hudOn;
        snapFxaaOn = gSt.fxaaOn;
        snapEyeTrackMode = gSt.eyeTrackMode;
        snapEyeTrackActive = gSt.eyeTrackActive;
        snapGazeForceNeutral = gSt.gazeForceNeutral;
        snapGazeProtectTanBonus = gSt.gazeProtectTanBonus;
        snapZeroCopyOn = gSt.zeroCopyOn;
        snapJitSx = gSt.jitterSignX;
        snapJitSy = gSt.jitterSignY;
        eg = gSt.eyeGeom[eEye];
        js = gSt.latchedSubmitJit;
    }
    executeThreadAffinitySyncUnlocked(affPlan);
    if (outW == 0) {
        int rcPassthru = origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
        char telemDst[256] = {};
        char telemBuf[1024] = {};
        int telemLen = 0;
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
                gSt.sgsr2WarmupLeft = 4;
                gSt.lastUnpackMs = 0.0;
                gSt.eyeDrawMsAcc = 0.0;
                gSt.lastEndframeMs = tNow - tCall0;
                telemLen = formatTelemetryLocked(tNow, telemDst, telemBuf);
            }
        }
        if (telemLen > 0) writeTelemetryUnlocked(telemDst, telemBuf, telemLen);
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
    if (getSubmitTexPtr != nullptr && zcCompObj != nullptr) {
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
            zcCompObj, &borrowedTex, &needsFlush, eEye, descTex, passBounds, cleanFlags);
        if (zcRc == 0 && borrowedVd.m_nImage != 0 && borrowedVd.m_nImage != vd->m_nImage &&
            borrowedVd.m_pDevice == vd->m_pDevice &&
            borrowedVd.m_nWidth == outW && borrowedVd.m_nHeight == outH &&
            static_cast<VkFormat>(borrowedVd.m_nFormat) == appFmt) {
            zcBorrowedImg = borrowedVd.m_nImage;
        }
    }

    // Submit-thread-owned Vulkan resource lookups + command recording run OUTSIDE SpinGuard
    // so dxvk-submit never stalls Main thread inside WaitGetPoses / GetProjectionMatrix!
    VkImageView srcColorView = VK_NULL_HANDLE;
    VkDescriptorSet srcDs = VK_NULL_HANDLE;
    bool isMsaa = vd->m_nSampleCount > 1;
    if (isMsaa) {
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

    bool wantSgsr2 = (snapDispMode == DISP_SGSR2 || snapDispMode == DISP_SGSR2_SPLIT);
    const VRTextureDepthInfo_t* depthInfo = nullptr;
    const VRVulkanTextureData_t* depthVd = nullptr;
    uint32_t depthLayer = 0;
    VkFormat depthVkFmt = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags depthBarrierAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    VkImageView depthView = VK_NULL_HANDLE;

    if (wantSgsr2 && (nSubmitFlags & kSubmitTextureWithDepth) != 0) {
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
    bool useSgsr2 = wantSgsr2 && gSt.sgsr2PipesReady && (depthView != VK_NULL_HANDLE) &&
                    ensureSgsr2MdaTarget(eEye, mdaTargetW, mdaTargetH) &&
                    ensureSgsr2HistoryTargets();

    auto& v = gSt.vk;
    uint32_t slot = gSt.eyeRingIdx[eEye]++ & (kRing - 1u);
    VkCommandBuffer cb = gSt.cmdBufs[eEye][slot];
    VkFence fence = gSt.fences[eEye][slot];
    VkFramebuffer zcFbo = VK_NULL_HANDLE;
    bool useZeroCopy = false;
    uint32_t zcLayer = 0u;
    if (zcBorrowedImg != 0) {
        gSt.lastEyeZcImg[eEye] = zcBorrowedImg;
        if (gSt.lastEyeZcImg[0] != 0 && gSt.lastEyeZcImg[0] == gSt.lastEyeZcImg[1]) {
            gSt.zcIsStereoArray = true;
        }
        zcLayer = gSt.zcIsStereoArray ? static_cast<uint32_t>(eEye) : 0u;
        if (getOrCreateZcTarget(zcBorrowedImg, zcLayer, outW, outH, appFmt, zcFbo)) {
            useZeroCopy = true;
            outVkImg = reinterpret_cast<VkImage>(zcBorrowedImg);
        }
    }
    if (useZeroCopy && eEye == 1 && gSt.internalOutReady && gSt.zeroCopyEyes >= 16u) {
        releaseIdleInternalOutImages();
    }
    if (!useZeroCopy) {
        if (!snapZeroCopyOn) {
            gSt.lastEyeZcImg[0] = gSt.lastEyeZcImg[1] = 0;
            gSt.zcIsStereoArray = false;
        }
        if (!ensureInternalOutImages()) {
            return origSubmit(self, eEye, pTexture, pBounds, nSubmitFlags);
        }
        outVkImg = gSt.outImgs[eEye][slot];
    }

    float tanX0 = uFlipped ? eg.tanR : eg.tanL;
    float tanX1 = uFlipped ? eg.tanL : eg.tanR;
    // OpenVR VRTextureBounds_t defines (0,0) at top-left: when vMin=1, vMax=0 (vFlipped=true, e.g. HL2VR),
    // VkImage row 0 (eyeUV.y=0) is bottom (eg.tanD) and row H-1 (eyeUV.y=1) is top (eg.tanU).
    float tanY0 = vFlipped ? eg.tanD : eg.tanU;
    float tanY1 = vFlipped ? eg.tanU : eg.tanD;
    // Angularly constant foveal ROI radius across all render_px choices (1344..2160);
    // never expand to full-frame (`4.0f`) on eye dropout so `2880^2 x 2` SGSR 2 never spikes GPU time!
    float roiNorm = fminf(static_cast<float>((snapRoiLowPx / 4) * 4) / 1536.0f, 1.0f);
    float roiHalfTan = 0.42f * roiNorm * (eg.tanR - eg.tanL) +
                       ((snapEyeTrackMode == 1) ? snapGazeProtectTanBonus : 0.0f);

    float jx = 0.0f, jy = 0.0f;
    float prevGazeTanX = eyeGazeTanX, prevGazeTanY = eyeGazeTanY;
    float uvCols[16] = {};
    bool revZ = false;
    float resetVal = 0.0f;
    uint32_t curHist = 0u, prevHist = 1u;

    // Sub-microsecond SpinGuard #2: update shared pose/history scalars with zero Vulkan calls!
    {
        SpinGuard lk;
        if (useZeroCopy) {
            gSt.zeroCopyEyes++;
            if (!gSt.loggedZeroCopy) {
                gSt.loggedZeroCopy = true;
                logMsg("Zero-Copy GetSubmitTexture active (mode=%d): direct render into CVRSharedVulkanTexture 0x%llx layer=%u (%ux%u)",
                       snapDispMode, static_cast<unsigned long long>(zcBorrowedImg), zcLayer, outW, outH);
            }
        } else if (!snapZeroCopyOn) {
            gSt.zcWarmupFrames = 4;
        } else if (eEye == 1 && gSt.zcWarmupFrames > 0) {
            gSt.zcWarmupFrames--;
        }
        gSt.zeroCopyActive = useZeroCopy;
        gSt.sgsr2DepthActive = useSgsr2;

        if (!useSgsr2) {
            gSt.prevEyeValid[eEye] = false;
            gSt.sgsr2JitterActive = false;
            gSt.sgsr2WarmupLeft = 4;
        } else {
            HmdMatrix34_t hmdPose = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
            uint8_t poseSrc = 0;
            if ((nSubmitFlags & kSubmitTextureWithPose) != 0) {
                const HmdMatrix34_t& cand = reinterpret_cast<const VRTextureWithPose_t*>(pTexture)->mDeviceToAbsoluteTracking;
                if (isRigidPose34(cand, 10000.0f)) {
                    hmdPose = cand;
                    poseSrc = 1;
                }
            }
            if (poseSrc == 0 && js.valid && js.hasWaitPose && isRigidPose34(js.waitPose, 10000.0f)) {
                hmdPose = js.waitPose;
                poseSrc = 2;
            }
            if (poseSrc == 0 && gSt.hasWaitHmdPose && isRigidPose34(gSt.lastWaitHmdPose, 10000.0f)) {
                hmdPose = gSt.lastWaitHmdPose;
                poseSrc = 3;
            }
            bool poseSrcSwitched = (gSt.prevEyeValid[eEye] && gSt.prevPoseSrc[eEye] != 0 && poseSrc != gSt.prevPoseSrc[eEye]);
            gSt.prevPoseSrc[eEye] = poseSrc;

            bool fifoResync = js.resync;
            if (js.valid && js.jittered) {
                jx = (uFlipped ? -1.0f : 1.0f) * js.jx * snapJitSx;
                jy = (vFlipped ? -1.0f : 1.0f) * js.jy * snapJitSy;
                gSt.sgsr2JitterActive = (fabsf(jx) + fabsf(jy) > 1e-4f);
                if (eEye == 0) gSt.jitExactMatches++;
                if (!gSt.loggedJitterStatus && gSt.sgsr2Submits[eEye] >= 14 &&
                    (gSt.sgsr2JitterActive || (snapJitSx == 0.0f && snapJitSy == 0.0f))) {
                    gSt.loggedJitterStatus = true;
                    logMsg("SGSRv2 RGSS4 FIFO active: ringOff=%d sx=%.0f sy=%.0f waitCalls=%llu projMatCalls=%llu submits=%llu jx=%.3f jy=%.3f",
                           gSt.jitterRingOff, snapJitSx, snapJitSy,
                           static_cast<unsigned long long>(gSt.waitPoseCalls),
                           static_cast<unsigned long long>(gSt.projMatCalls),
                           static_cast<unsigned long long>(gSt.sgsr2Submits[0]), jx, jy);
                }
            } else {
                gSt.sgsr2JitterActive = false;
                if (!js.valid && eEye == 0 && gSt.sgsr2Submits[0] >= 10 && gSt.sgsr2WarmupLeft == 0) {
                    gSt.jitMisses++;
                }
            }
            gSt.sgsr2Submits[eEye]++;
            if (eEye == 1 && gSt.sgsr2Submits[0] >= 8 && gSt.sgsr2WarmupLeft > 0) {
                gSt.sgsr2WarmupLeft--;
            }

            bool jitCfgOn = isProjJitterEnabled();
            bool forceReset = (jitCfgOn && (fifoResync || !js.jittered)) ||
                              poseSrcSwitched || (poseSrc == 0 && (nSubmitFlags & kSubmitTextureWithPose) != 0) ||
                              ((nSubmitFlags & kSubmitFrameDiscontinuity) != 0);
            prevGazeTanX = gSt.prevEyeValid[eEye] ? gSt.prevGazeHeadTanX[eEye] : eyeGazeTanX;
            prevGazeTanY = gSt.prevEyeValid[eEye] ? gSt.prevGazeHeadTanY[eEye] : eyeGazeTanY;
            computeUvToPrevUv(eEye, hmdPose, *depthInfo, tanX0, tanX1, tanY0, tanY1,
                              jx, jy, eyeInW, eyeInH, forceReset, uvCols, revZ, resetVal);
            if (resetVal > 0.5f) {
                prevGazeTanX = eyeGazeTanX;
                prevGazeTanY = eyeGazeTanY;
            }
            gSt.prevGazeHeadTanX[eEye] = eyeGazeTanX;
            gSt.prevGazeHeadTanY[eEye] = eyeGazeTanY;
            if (jitCfgOn && !js.jittered) {
                gSt.prevEyeValid[eEye] = false;
            }
            curHist = gSt.histParity[eEye] & 1u;
            prevHist = curHist ^ 1u;
            gSt.histParity[eEye] = prevHist;
        }
    }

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

    if (useSgsr2) {
        VkImage depthVkImg = reinterpret_cast<VkImage>(depthVd->m_nImage);

        VkImageMemoryBarrier preBarriers[2] = {};
        uint32_t preCount = 1u;
        preBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        preBarriers[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        preBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        preBarriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        preBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        preBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        preBarriers[0].image = depthVkImg;
        preBarriers[0].subresourceRange = {depthBarrierAspect, 0, 1, depthLayer, 1};

        if (!gSt.histLayoutReady[eEye][prevHist]) {
            preBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            preBarriers[1].srcAccessMask = 0;
            preBarriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            preBarriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            preBarriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            preBarriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preBarriers[1].image = gSt.histImgs[eEye][prevHist];
            preBarriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            gSt.histLayoutReady[eEye][prevHist] = true;
            preCount = 2u;
        }
        v.CmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, preCount, preBarriers);

        // Update fence-protected descriptor sets for Pass 1 (Convert), Pass 2A (Foveal History), and Pass 2B (Zero-Copy Composite)
        VkDescriptorImageInfo diDepth = {gSt.nearestSampler, depthView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo diUp[3] = {
            {gSt.linearSampler, srcColorView,                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {gSt.linearSampler, gSt.mdaViews[eEye],          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {gSt.linearSampler, gSt.histViews[eEye][prevHist], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        };
        VkDescriptorImageInfo diComp[2] = {
            {gSt.linearSampler,  srcColorView,                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {gSt.nearestSampler, gSt.histViews[eEye][curHist], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        };
        VkWriteDescriptorSet writes[3] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, gSt.dsSgsr2Conv[eEye][slot], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diDepth, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, gSt.dsSgsr2Up[eEye][slot],   0, 0, 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, diUp,     nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, gSt.dsSgsr2Comp[eEye][slot], 0, 0, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, diComp,   nullptr, nullptr},
        };
        v.UpdateDescriptorSets(gSt.vkDevice, 3, writes, 0, nullptr);

        int32_t dSubX = 0, dSubY = 0;
        uint32_t dSubW = depthVd->m_nWidth, dSubH = depthVd->m_nHeight;
        if (hasSubrect && depthVd->m_nWidth == vd->m_nWidth && depthVd->m_nHeight == vd->m_nHeight) {
            dSubX = srcX;
            dSubY = srcY;
            dSubW = eyeInW;
            dSubH = eyeInH;
        }

        // Compute 32x32 GMEM-tile-aligned ROI bounding boxes for Pass 1 (`scConv`) and Pass 2A/2B (`scFovea`)
        VkRect2D scConv = {};
        (void)computeRoiTileRect(eg, eyeGazeTanX, eyeGazeTanY, tanX0, tanX1, tanY0, tanY1,
                                 roiHalfTan * 1.45f, 8, mdaTargetW, mdaTargetH, scConv);

        VkRect2D scFovea = {};
        float rFovBound = (roiHalfTan > 0.0f) ? (roiHalfTan * 1.28f + (snapHudOn ? 0.012f : 0.004f)) : 0.0f;
        bool hasFoveaRect = computeRoiTileRect(eg, eyeGazeTanX, eyeGazeTanY, tanX0, tanX1, tanY0, tanY1,
                                               rFovBound, 6, outW, outH, scFovea);

        // Pass 1: half-res sgsr2_convert.frag -> mdaImgs[eEye] (`scConv` GMEM tiles only!)
        VkRenderPassBeginInfo rpConvBi = {
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
            gSt.rpSgsr2Conv, gSt.mdaFbos[eEye], scConv, 0, nullptr
        };
        v.CmdBeginRenderPass(cb, &rpConvBi, VK_SUBPASS_CONTENTS_INLINE);
        v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.pipeSgsr2Conv);
        v.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.plSgsr2Conv, 0, 1, &gSt.dsSgsr2Conv[eEye][slot], 0, nullptr);

        VkViewport vpConv = {0.0f, 0.0f, static_cast<float>(mdaTargetW), static_cast<float>(mdaTargetH), 0.0f, 1.0f};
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
        pcConv.flags = revZ ? 1 : 0;
        pcConv.unjitOffX = -jx / static_cast<float>(eyeInW);
        pcConv.unjitOffY = -jy / static_cast<float>(eyeInH);
        pcConv.outMdaW = static_cast<int32_t>(mdaTargetW);
        pcConv.outMdaH = static_cast<int32_t>(mdaTargetH);
        v.CmdPushConstants(cb, gSt.plSgsr2Conv, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pcConv), &pcConv);
        v.CmdDraw(cb, 3, 1, 0, 0);
        v.CmdEndRenderPass(cb);

        // Pass 2A: 10-bit perceptual sgsr2_upscale.frag -> histImgs[eEye][curHist] (`scFovea` GMEM tiles ONLY -> -89% heavy invocations!)
        VkRenderPassBeginInfo rpUpBi = {
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
            gSt.rpSgsr2Hist, gSt.histFbos[eEye][curHist], scFovea, 0, nullptr
        };
        v.CmdBeginRenderPass(cb, &rpUpBi, VK_SUBPASS_CONTENTS_INLINE);
        v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.pipeSgsr2Up);
        v.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.plSgsr2Up, 0, 1, &gSt.dsSgsr2Up[eEye][slot], 0, nullptr);
        VkViewport vpUp = {0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
        v.CmdSetViewport(cb, 0, 1, &vpUp);
        v.CmdSetScissor(cb, 0, 1, &scFovea);

        float sx = static_cast<float>(outW) / static_cast<float>(eyeInW);
        int32_t shaderInW = isMsaa ? static_cast<int32_t>(eyeInW) : static_cast<int32_t>(vd->m_nWidth);
        int32_t shaderInH = isMsaa ? static_cast<int32_t>(eyeInH) : static_cast<int32_t>(vd->m_nHeight);
        int32_t shaderSubX = (hasSubrect && !isMsaa) ? srcX : 0;
        int32_t shaderSubY = (hasSubrect && !isMsaa) ? srcY : 0;
        int32_t baseModeFlags = (snapHudOn ? 16 : 0) |
                                ((snapCompareMode & 3) << 7) |
                                ((snapDispMode == DISP_SGSR2_SPLIT) ? 512 : 0) |
                                (isSrgb ? 2048 : 0) |
                                (snapEyeTrackActive ? 16384 : 0);

        Sgsr2UpscalePush pcUp = {
            shaderInW, shaderInH, shaderSubX, shaderSubY,
            static_cast<int32_t>(eyeInW), static_cast<int32_t>(eyeInH),
            static_cast<int32_t>(outW), static_cast<int32_t>(outH),
            jx, jy, sx, prevGazeTanX,
            eyeGazeTanX, resetVal, snapSharpness,
            baseModeFlags | 4096 /* histPercepIO */,
            tanX0, tanX1, tanY0, tanY1,
            eg.R[0], eg.R[1], eg.R[2],
            eg.R[3], eg.R[4], eg.R[5],
            eg.R[6], eg.R[7], eg.R[8],
            roiHalfTan, eyeGazeTanY, prevGazeTanY
        };
        v.CmdPushConstants(cb, gSt.plSgsr2Up, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pcUp), &pcUp);
        if (hasFoveaRect) {
            v.CmdDraw(cb, 3, 1, 0, 0);
        }
        v.CmdEndRenderPass(cb);
        gSt.histLayoutReady[eEye][curHist] = true;

        // Pass 2B: Zero-Copy single-attachment GMEM composite directly into SteamVR's CVRSharedVulkanTexture (`zcFbo`):
        //   Draw 1: 4-GPR fullscreen 1-tap peripheral bilinear into on-chip GMEM SRAM
        //   Draw 2: Scissored `scFovea` 10-bit perceptual history composite + non-polluting HUD overlay
        VkRenderPass activeRp   = useZeroCopy ? gSt.zcRenderPass : gSt.renderPass;
        VkFramebuffer activeFbo = useZeroCopy ? zcFbo            : gSt.outFbos[eEye][slot];
        VkRect2D scFull = {{0, 0}, {outW, outH}};
        VkRenderPassBeginInfo rpCompBi = {
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
            activeRp, activeFbo, scFull, 0, nullptr
        };
        v.CmdBeginRenderPass(cb, &rpCompBi, VK_SUBPASS_CONTENTS_INLINE);
        v.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.plSgsr2Comp, 0, 1, &gSt.dsSgsr2Comp[eEye][slot], 0, nullptr);
        v.CmdSetViewport(cb, 0, 1, &vpUp);

        Sgsr2CompositePush pcComp = {
            shaderInW, shaderInH, shaderSubX, shaderSubY,
            static_cast<int32_t>(eyeInW), static_cast<int32_t>(eyeInH),
            static_cast<int32_t>(outW), static_cast<int32_t>(outH),
            jx, jy, baseModeFlags, roiHalfTan,
            tanX0, tanX1, tanY0, tanY1,
            eg.R[0], eg.R[1], eg.R[2],
            eg.R[3], eg.R[4], eg.R[5],
            eg.R[6], eg.R[7], eg.R[8],
            eyeGazeTanX, eyeGazeTanY
        };
        v.CmdPushConstants(cb, gSt.plSgsr2Comp, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pcComp), &pcComp);
        emitFiveScissorDraws(v, cb, outW, outH, scFovea, hasFoveaRect, gSt.pipeSgsr2Periph, gSt.pipeSgsr2Fovea);
        v.CmdEndRenderPass(cb);

        VkImageMemoryBarrier postDepth = preBarriers[0];
        postDepth.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        postDepth.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        postDepth.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        postDepth.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        v.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &postDepth);
    } else {
        int32_t effMode = wantSgsr2 ? ((snapDispMode == DISP_SGSR2_SPLIT) ? DISP_SGSR1_SPLIT : DISP_SGSR1)
                                    : snapDispMode;
        VkRenderPass activeRp   = useZeroCopy ? gSt.zcRenderPass : gSt.renderPass;
        VkFramebuffer activeFbo = useZeroCopy ? zcFbo            : gSt.outFbos[eEye][slot];
        VkRenderPassBeginInfo rpBi = {
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
            activeRp, activeFbo, {{0, 0}, {outW, outH}}, 0, nullptr
        };
        v.CmdBeginRenderPass(cb, &rpBi, VK_SUBPASS_CONTENTS_INLINE);
        v.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.plGfx, 0, 1, &srcDs, 0, nullptr);

        VkViewport vp = {0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
        v.CmdSetViewport(cb, 0, 1, &vp);

        bool shaderSubrect = hasSubrect && !isMsaa;
        int32_t shaderInW = isMsaa ? static_cast<int32_t>(eyeInW) : static_cast<int32_t>(vd->m_nWidth);
        int32_t shaderInH = isMsaa ? static_cast<int32_t>(eyeInH) : static_cast<int32_t>(vd->m_nHeight);
        int32_t flags = (effMode & 15) |
                        (snapHudOn ? 16 : 0) |
                        ((snapCompareMode & 3) << 7) |
                        (isSrgb ? 2048 : 0) |
                        (shaderSubrect ? 4096 : 0) |
                        (snapFxaaOn ? 8192 : 0) |
                        (snapEyeTrackActive ? 16384 : 0);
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
            roiHalfTan, snapSharpness
        };
        v.CmdPushConstants(cb, gSt.plGfx, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);

        VkPipeline foveaPipe = (effMode == DISP_CRISP) ? gSt.pipeFoveaCrisp
                             : (effMode == DISP_SGSR1) ? gSt.pipeFoveaSgsr1
                             : (effMode == DISP_FGPU)  ? gSt.pipeFoveaCatmull
                                                       : VK_NULL_HANDLE;
        if (!snapHudOn && gSt.pipePeriphBilinear != VK_NULL_HANDLE && foveaPipe != VK_NULL_HANDLE) {
            SfScissorRect2D fovSc = sfComputeFovealScissorRect(
                0, 0, static_cast<int32_t>(outW), static_cast<int32_t>(outH),
                eyeGazeTanX, eyeGazeTanY, roiHalfTan, tanX0, tanX1, tanY0, tanY1, eg.R);
            VkRect2D vkFovSc = {
                {fovSc.x, fovSc.y},
                {static_cast<uint32_t>(fovSc.w > 0 ? fovSc.w : 0), static_cast<uint32_t>(fovSc.h > 0 ? fovSc.h : 0)}
            };
            emitFiveScissorDraws(v, cb, outW, outH, vkFovSc, (fovSc.w > 0 && fovSc.h > 0), gSt.pipePeriphBilinear, foveaPipe);
        } else if (!snapHudOn && effMode == DISP_BILINEAR && gSt.pipePeriphBilinear != VK_NULL_HANDLE) {
            v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.pipePeriphBilinear);
            VkRect2D scis = {{0, 0}, {outW, outH}};
            v.CmdSetScissor(cb, 0, 1, &scis);
            v.CmdDraw(cb, 3, 1, 0, 0);
        } else {
            v.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, gSt.pipeline);
            VkRect2D scis = {{0, 0}, {outW, outH}};
            v.CmdSetScissor(cb, 0, 1, &scis);
            v.CmdDraw(cb, 3, 1, 0, 0);
        }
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
    double drawElapsedMs = nowMs() - tDraw0;

    VRVulkanTextureData_t outVd = *vd;
    outVd.m_nImage = reinterpret_cast<uint64_t>(outVkImg);
    outVd.m_nWidth = outW;
    outVd.m_nHeight = outH;
    outVd.m_nSampleCount = 1;

    uint8_t modTexStorage[256] = {};
    memcpy(modTexStorage, pTexture, copyBytes);
    auto* modTex = reinterpret_cast<Texture_t*>(modTexStorage);
    modTex->handle = &outVd;

    int rc = (useZeroCopy && zcSubmitPtr != nullptr && zcCompObj != nullptr)
                 ? reinterpret_cast<PFN_Submit>(zcSubmitPtr)(zcCompObj, eEye, modTex, passBounds, cleanFlags)
                 : origSubmit(self, eEye, modTex, passBounds, cleanFlags);

    char telemDst[256] = {};
    char telemBuf[1024] = {};
    int telemLen = 0;
    {
        double tNow = nowMs();
        SpinGuard lk;
        gSt.eyeDrawMsAcc += drawElapsedMs;
        gSt.upscaledEyes++;
        if (eEye == 1) {
            gSt.frames++;
            gSt.lastUnpackMs = gSt.eyeDrawMsAcc;
            gSt.eyeDrawMsAcc = 0.0;
            gSt.lastEndframeMs = tNow - tCall0;
            telemLen = formatTelemetryLocked(tNow, telemDst, telemBuf);
        }
    }
    if (telemLen > 0) writeTelemetryUnlocked(telemDst, telemBuf, telemLen);
    return rc;
}

static int hook_CoreInit(void* self, int eAppType, const char* pStartupInfo) {
    using PFN_Init = int (*)(void*, int, const char*);
    auto orig = reinterpret_cast<PFN_Init>(gSt.origCoreVtbl[0]);
    int rc = orig(self, eAppType, pStartupInfo);
    const char* enNew = getenv(kSfEnvEnableOpenVr);
    const char* enLeg = getenv(kSfEnvLegacyEnable);
    const char* disNew = getenv(kSfEnvDisableOpenVr);
    const char* disLeg = getenv(kSfEnvLegacyDisable);
    bool enOk = (enNew && strcmp(enNew, "1") == 0) || (enLeg && strcmp(enLeg, "1") == 0);
    bool dis  = (disNew && strcmp(disNew, "1") == 0) || (disLeg && strcmp(disLeg, "1") == 0);
    bool enabled = enOk && !dis;
    // EVRApplicationType_VRApplication_Scene == 1
    gSt.sceneActive = (rc == 0 && enabled && eAppType == 1);
    initSharedGazeEnv();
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
        gSt.gazeForceNeutral = true;
        gSt.eyeBlinkHoldFrames = 0;
        publishSharedGazeLocked();
        gSt.compObj = nullptr;
        gSt.compVer = 0;
        gSt.comp029Obj = nullptr;
        gSt.comp029GetSubmitTexFn = nullptr;
        gSt.comp029SubmitFn = nullptr;
        gSt.triedComp029 = false;
        gSt.projFifoWrite = gSt.projFifoRead = 0;
        gSt.lastProjEye = -1;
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
                // Exact OpenVR ABI slots:
                //   _029: [5]=GetSubmitTexture [6]=Submit [7]=SubmitWithArrayIndex [8]=ClearLastSubmittedFrame [9]=PostPresentHandoff
                //   _028: [5]=Submit [6]=SubmitWithArrayIndex [7]=ClearLastSubmittedFrame [8]=PostPresentHandoff
                //   <=27: [5]=Submit [6]=ClearLastSubmittedFrame [7]=PostPresentHandoff
                gSt.compSubmitSlot  = (ver >= 29) ? 6 : 5;
                gSt.compClearSlot   = (ver >= 29) ? 8 : ((ver == 28) ? 7 : 6);
                gSt.compHandoffSlot = gSt.compClearSlot + 1;
                memcpy(gSt.origCompVtbl, vptr, sizeof(gSt.origCompVtbl));
                memcpy(gSt.hookCompVtbl, vptr, sizeof(gSt.hookCompVtbl));
                gSt.hookCompVtbl[2] = reinterpret_cast<void*>(&hook_CompositorWaitGetPoses);
                gSt.hookCompVtbl[gSt.compSubmitSlot] = reinterpret_cast<void*>(&hook_CompositorSubmit);
                if (gSt.origCompVtbl[gSt.compClearSlot] != nullptr) {
                    gSt.hookCompVtbl[gSt.compClearSlot] = reinterpret_cast<void*>(&hook_CompositorClearLastSubmittedFrame);
                }
                if (gSt.origCompVtbl[gSt.compHandoffSlot] != nullptr) {
                    gSt.hookCompVtbl[gSt.compHandoffSlot] = reinterpret_cast<void*>(&hook_CompositorPostPresentHandoff);
                }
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

    const char* enNew  = getenv(kSfEnvEnableOpenVr);
    const char* enLeg  = getenv(kSfEnvLegacyEnable);
    const char* disNew = getenv(kSfEnvDisableOpenVr);
    const char* disLeg = getenv(kSfEnvLegacyDisable);
    bool enOk = (enNew && strcmp(enNew, "1") == 0) || (enLeg && strcmp(enLeg, "1") == 0);
    bool dis  = (disNew && strcmp(disNew, "1") == 0) || (disLeg && strcmp(disLeg, "1") == 0);
    if (!enOk || dis) {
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
