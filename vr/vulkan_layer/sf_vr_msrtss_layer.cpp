/* Steam Frame Zero-Copy Adreno GMEM Tile MSAA Layer (libVkLayer_SF_vr_msrtss.so)
 *
 * Universal Vulkan implicit/explicit layer that upgrades DXVK / Proton / Vulkan 1.3
 * single-sampled 3D depth passes (VK_KHR_dynamic_rendering + VK_EXT_extended_dynamic_state3)
 * to on-chip Adreno 750 3 MiB GMEM 2x/4x/8x tile MSAA via VK_EXT_multisampled_render_to_single_sampled:
 *   - Fragment shaders still execute 1x per pixel (rasterizer coverage + depth run at 4x/8x in SRAM)
 *   - Zero off-chip multisampled VkImage allocations and zero vkCmdResolveImage (StretchRect) traffic
 *   - Hot-switchable live via msrtss=0|2|4|8 in SF_VR_LIVE_FILE without restarting the game
 *   - Built freestanding (-fno-exceptions -fno-rtti, zero libstdc++) for host & pressure-vessel ABI safety
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include "../core/config_schema.h"
#include "sf_vr_shared_gaze.h"

namespace {

struct SpinLock {
    volatile char flag = 0;
    void lock()   { while (__atomic_test_and_set(&flag, __ATOMIC_ACQUIRE)) {} }
    void unlock() { __atomic_clear(&flag, __ATOMIC_RELEASE); }
};

struct LockGuard {
    SpinLock& lk;
    explicit LockGuard(SpinLock& l) : lk(l) { lk.lock(); }
    ~LockGuard() { lk.unlock(); }
};

static double nowMs() {
    timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) * 1e-6;
}

static void logMsg(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void logMsg(const char* fmt, ...) {
    const char* logPath = getenv("SF_VR_MSRTSS_LOG");
    if (!logPath || !logPath[0]) logPath = getenv("SF_VR_OPENVR_LOG");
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
        ssize_t wr = write(fd, buf, static_cast<size_t>(n));
        (void)wr;
    }
    close(fd);
}

static inline void* dispatchKey(const void* obj) {
    return obj ? *reinterpret_cast<void* const*>(obj) : nullptr;
}

struct InstanceSlot {
    void*                                      key = nullptr;
    VkInstance                                 instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr                  gipa = nullptr;
    PFN_vkDestroyInstance                      DestroyInstance = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties   EnumDevExts = nullptr;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 GetImgFmtProps2 = nullptr;
};

static constexpr uint32_t kMaxInstances   = 8u;
static constexpr uint32_t kMaxDevices     = 8u;
static constexpr uint32_t kImgTableCap    = 4096u;  // power of 2
static constexpr uint32_t kViewTableCap   = 8192u;  // power of 2
static constexpr uint32_t kLayoutTableCap = 4096u;  // power of 2
static constexpr uint32_t kCbTableCap     = 1024u;  // power of 2
static constexpr uint32_t kGazePushOffset = 192u;   // [192..208) vec4(gazeX, gazeY, radSq, active)

static constexpr uint64_t kEmptyKey     = 0ull;
static constexpr uint64_t kTombstoneKey = ~0ull;

struct ImgEntry {
    uint64_t handle = kEmptyKey;
    uint8_t  supportedMask = 0; // bitmask of VkSampleCountFlagBits supported with MSRTSS
    uint16_t width = 0;
    uint16_t height = 0;
};

struct ViewEntry {
    uint64_t handle = kEmptyKey;
    uint8_t  supportedMask = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

struct LayoutEntry {
    uint64_t           handle = kEmptyKey;
    VkShaderStageFlags gazeStages = 0;
};

struct CbEntry {
    void*                 cb = nullptr; // nullptr = empty, (void*)1 = tombstone
    bool                  inRendering = false;
    bool                  inMsrtss = false;
    bool                  inConserv = false;
    bool                  inVr3dPass = false;
    bool                  inAuxWaterVrs = false;
    uint32_t              passEyeIdx = 0;
    int32_t               renderX = 0, renderY = 0;
    uint32_t              renderW = 0, renderH = 0;
    bool                  hasVp = false;
    float                 vpX = 0.0f, vpY = 0.0f, vpW = 0.0f, vpH = 0.0f;
    bool                  hasPassGazeSnap = false;
    float                 passUvX[2] = {0.5f, 0.5f};
    float                 passUvY[2] = {0.5f, 0.5f};
    float                 passRadFrac = 0.28f;
    VkPipelineLayout      curLayout = VK_NULL_HANDLE;
    VkShaderStageFlags    curGazeStages = 0;
    VkPipelineLayout      lastPushedLayout = VK_NULL_HANDLE;
    float                 lastPushedGaze[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
    VkSampleCountFlagBits activeSamples = VK_SAMPLE_COUNT_1_BIT;
    VkSampleCountFlagBits appSamples = VK_SAMPLE_COUNT_1_BIT;
    VkSampleMask          appMask = 0x1u;
    bool                  hasAppSamples = false;
    bool                  hasAppMask = false;
    bool                  hasAppFragRate = false;
    VkExtent2D            appFragSize = {1u, 1u};
    VkFragmentShadingRateCombinerOpKHR appCombinerOps[2] = {
        VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
        VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR
    };
};

static inline void resetCbRecordingState(CbEntry& cbe) {
    void* savedCb = cbe.cb;
    cbe = CbEntry{};
    cbe.cb = savedCb;
}

struct DeviceSlot {
    void*                             key = nullptr;
    VkDevice                          device = VK_NULL_HANDLE;
    VkPhysicalDevice                  physDev = VK_NULL_HANDLE;
    InstanceSlot*                     inst = nullptr;
    bool                              isGameDev = false;
    bool                              active = false;
    bool                              conservActive = false;
    bool                              vrsPipelineActive = false;
    uint32_t                          nextEyeToggle = 0;

    PFN_vkGetDeviceProcAddr           gdpa = nullptr;
    PFN_vkDestroyDevice               DestroyDevice = nullptr;
    PFN_vkCreateShaderModule          CreateShaderModule = nullptr;
    PFN_vkCreatePipelineLayout        CreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout      DestroyPipelineLayout = nullptr;
    PFN_vkCreateGraphicsPipelines     CreateGraphicsPipelines = nullptr;
    PFN_vkCreateImage                 CreateImage = nullptr;
    PFN_vkDestroyImage                DestroyImage = nullptr;
    PFN_vkCreateImageView             CreateImageView = nullptr;
    PFN_vkDestroyImageView            DestroyImageView = nullptr;
    PFN_vkFreeCommandBuffers          FreeCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer          ResetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer          BeginCommandBuffer = nullptr;
    PFN_vkCmdBeginRendering           CmdBeginRendering = nullptr;
    PFN_vkCmdEndRendering             CmdEndRendering = nullptr;
    PFN_vkCmdSetViewport              CmdSetViewport = nullptr;
    PFN_vkCmdSetViewportWithCount     CmdSetViewportWithCount = nullptr;
    PFN_vkCmdPushConstants            CmdPushConstants = nullptr;
    PFN_vkCmdBindDescriptorSets       CmdBindDescriptorSets = nullptr;
    PFN_vkCmdSetRasterizationSamplesEXT CmdSetRasterizationSamples = nullptr;
    PFN_vkCmdSetSampleMaskEXT         CmdSetSampleMask = nullptr;
    PFN_vkCmdSetConservativeRasterizationModeEXT       CmdSetConservMode = nullptr;
    PFN_vkCmdSetExtraPrimitiveOverestimationSizeEXT    CmdSetConservExtra = nullptr;
    PFN_vkCmdSetFragmentShadingRateKHR                 CmdSetFragmentShadingRate = nullptr;

    ImgEntry                          imgs[kImgTableCap] = {};
    ViewEntry                         views[kViewTableCap] = {};
    LayoutEntry                       layouts[kLayoutTableCap] = {};
    CbEntry                           cbs[kCbTableCap] = {};

    uint64_t                          upgradedPasses = 0;
    uint64_t                          conservPasses = 0;
    uint64_t                          waterVrsPasses = 0;
    uint64_t                          taggedImages = 0;
    uint64_t                          patchedShaders = 0;
};

static SpinLock     gLock;
static InstanceSlot gInstances[kMaxInstances] = {};
alignas(DeviceSlot) static unsigned char gDevicesStorage[kMaxDevices * sizeof(DeviceSlot)];
static DeviceSlot* const gDevices = reinterpret_cast<DeviceSlot*>(gDevicesStorage);

static int32_t      gTargetMsrtss = 0;    // 0, 2, or 4 (Adreno 750 framebufferColorSampleCounts = 0x7)
static int32_t      gTargetConserv = 0;   // 0 or 1 (hardware 1x conservative rasterization on 3D VR eye pass)
static int32_t      gTargetAlphaSs = 0;   // SPIR-V 8-Rook $alphatest supersampling (enabled ONLY for SF_ENGINE_SOURCE_DXVK9)
static int32_t      gTargetAlphaGaze = 0; // 0 or 1: gate 8-Rook taps to live eye-tracked gaze cone (1-tap outside)
static int32_t      gTargetWaterVrs = 1;  // 0 or 1: 2x2 VK_KHR_fragment_shading_rate on 1024^2 Source water RTs
static int32_t      gEngineProfile = SF_ENGINE_GENERIC;
static const SfVrSharedGazeState* gSharedGazePtr = nullptr;
static uint64_t     gNextLivePollMonoNs = 0ULL;
static uint32_t     gRenderPassPollCounter = 0u;
static char         gLivePath[256] = {};
static bool         gLiveInit = false;
static bool         gSceneVrsEnabled = false;

static uint64_t nowMonoNs() {
    timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static int parseMsrtssSamples(int v) {
    if (v >= 4) return 4;
    if (v >= 2) return 2;
    return 0;
}

static char gLastSharedGazeEnv[64] = {};

static void resolveSharedGazeLocked() {
    const char* s = getenv("SF_VR_GAZE_ADDR");
    if (!s || !s[0]) {
        gSharedGazePtr = nullptr;
        gLastSharedGazeEnv[0] = '\0';
        return;
    }
    if (gSharedGazePtr != nullptr && strncmp(s, gLastSharedGazeEnv, sizeof(gLastSharedGazeEnv) - 1) == 0) {
        return;
    }
    strncpy(gLastSharedGazeEnv, s, sizeof(gLastSharedGazeEnv) - 1);
    gLastSharedGazeEnv[sizeof(gLastSharedGazeEnv) - 1] = '\0';
    gSharedGazePtr = sfParseVrSharedGazeEnv(s, static_cast<int>(getpid()));
}

static void applyParsedLiveBufLocked(const char* buf) {
    SfLiveConfig parsed = {};
    sfParseLiveIniBuffer(buf, parsed, false, true);
    if (parsed.seenMask & SF_SEEN_ENGINE) {
        gEngineProfile = parsed.engineProfile;
    }
    if (parsed.seenMask & SF_SEEN_MSRTSS) {
        if (parsed.msrtss != gTargetMsrtss) {
            gTargetMsrtss = parsed.msrtss;
            logMsg("MSRTSS live mode updated -> %dx", gTargetMsrtss);
        }
    }
    if (parsed.seenMask & SF_SEEN_ALPHASS) {
        int nextA = parsed.alphaSs ? 1 : 0;
        if (nextA != gTargetAlphaSs) {
            gTargetAlphaSs = nextA;
            logMsg("Alpha-test SPIR-V supersampling updated -> %d", gTargetAlphaSs);
        }
    }
    if (parsed.seenMask & SF_SEEN_ALPHAGAZE) {
        int nextG = parsed.alphaGaze ? 1 : 0;
        if (nextG != gTargetAlphaGaze) {
            gTargetAlphaGaze = nextG;
            logMsg("Alpha-test gaze-cone gating updated -> %d", gTargetAlphaGaze);
        }
    }
    const char* p = buf;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        const char* end = p;
        while (*end && *end != '\n' && *end != '\r') end++;
        if (strncmp(p, "conserv=", 8) == 0) {
            int nextC = (atoi(p + 8) != 0) ? 1 : 0;
            if (nextC != gTargetConserv) {
                gTargetConserv = nextC;
                logMsg("Conservative raster live mode updated -> %d", gTargetConserv);
            }
        } else if (strncmp(p, "watervrs=", 9) == 0) {
            int nextW = (atoi(p + 9) != 0) ? 1 : 0;
            if (nextW != gTargetWaterVrs) {
                gTargetWaterVrs = nextW;
                logMsg("WaterRT 2x2 VRS live mode updated -> %d", gTargetWaterVrs);
            }
        }
        p = (*end) ? (end + 1) : end;
    }
}

static void ensureConfigInitLocked(char outInitialLivePath[256]) {
    outInitialLivePath[0] = '\0';
    if (gSharedGazePtr == nullptr) {
        resolveSharedGazeLocked();
    }
    if (gLiveInit) return;
    gLiveInit = true;
    const char* sceneVrsEnv = getenv("SF_VR_ENABLE_SCENE_VRS");
    gSceneVrsEnabled = (sceneVrsEnv && strcmp(sceneVrsEnv, "1") == 0);
    if (const char* envProf = getenv(kSfEnvEngineProfile); envProf && envProf[0]) {
        gEngineProfile = sfParseEngineProfile(envProf);
    }
    const char* envM = getenv("SF_VR_MSRTSS");
    gTargetMsrtss = envM ? parseMsrtssSamples(atoi(envM)) : 0;
    const char* envC = getenv("SF_VR_CONSERV");
    gTargetConserv = (envC && atoi(envC) != 0) ? 1 : 0;
    const char* envA = getenv("SF_VR_ALPHASS");
    if (envA && envA[0]) {
        gTargetAlphaSs = (atoi(envA) != 0) ? 1 : 0;
    } else {
        gTargetAlphaSs = (gEngineProfile == SF_ENGINE_SOURCE_DXVK9) ? 1 : 0;
    }
    const char* envG = getenv("SF_VR_ALPHAGAZE");
    gTargetAlphaGaze = (envG && atoi(envG) != 0) ? 1 : 0;
    const char* envW = getenv("SF_VR_WATERVRS");
    if (envW && envW[0]) gTargetWaterVrs = (atoi(envW) != 0) ? 1 : 0;
    const char* lf = getenv("SF_VR_LIVE_FILE");
    if (lf && lf[0]) {
        strncpy(gLivePath, lf, sizeof(gLivePath) - 1);
        memcpy(outInitialLivePath, gLivePath, sizeof(gLivePath));
    }
}

// Polls `live.ini` completely OUTSIDE `gLock` at <= 4 Hz (250 ms) so VFS `open/read/close` and `getenv`
// never run inside hot `vkCmdBeginRendering` spinlocks!
static void maybeRefreshConfigUnlocked(bool forceCheck = false) {
    if (!forceCheck && __atomic_load_n(&gLiveInit, __ATOMIC_ACQUIRE)) {
        if ((__atomic_fetch_add(&gRenderPassPollCounter, 1u, __ATOMIC_RELAXED) & 15u) != 0u) {
            return;
        }
        const uint64_t nextNs = __atomic_load_n(&gNextLivePollMonoNs, __ATOMIC_RELAXED);
        const uint64_t nowNs = nowMonoNs();
        if (nowNs < nextNs) return;
    }

    char pathCopy[256] = {};
    const uint64_t nowNs = nowMonoNs();
    {
        LockGuard lk(gLock);
        char initPath[256] = {};
        ensureConfigInitLocked(initPath);
        if (forceCheck && gSharedGazePtr == nullptr) {
            resolveSharedGazeLocked();
        }
        if (initPath[0]) {
            memcpy(pathCopy, initPath, sizeof(pathCopy));
            __atomic_store_n(&gNextLivePollMonoNs, nowNs + 250000000ULL, __ATOMIC_RELAXED);
        } else if (gLivePath[0] && nowNs >= gNextLivePollMonoNs) {
            if (gSharedGazePtr == nullptr) resolveSharedGazeLocked();
            memcpy(pathCopy, gLivePath, sizeof(pathCopy));
            __atomic_store_n(&gNextLivePollMonoNs, nowNs + 250000000ULL, __ATOMIC_RELAXED);
        }
    }
    if (!pathCopy[0]) return;

    int fd = open(pathCopy, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[512] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    LockGuard lk(gLock);
    applyParsedLiveBufLocked(buf);
}

static inline uint32_t hash64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return static_cast<uint32_t>(x);
}

static InstanceSlot* findInstanceLocked(const void* obj) {
    void* k = dispatchKey(obj);
    if (!k) return nullptr;
    for (uint32_t i = 0; i < kMaxInstances; i++) {
        if (gInstances[i].key == k) return &gInstances[i];
    }
    return nullptr;
}

static DeviceSlot* findDeviceLocked(const void* obj) {
    void* k = dispatchKey(obj);
    if (!k) return nullptr;
    for (uint32_t i = 0; i < kMaxDevices; i++) {
        if (gDevices[i].key == k) return &gDevices[i];
    }
    return nullptr;
}

static void putImgLocked(DeviceSlot& d, uint64_t h, uint8_t mask, uint16_t w, uint16_t hgt) {
    if (h == kEmptyKey || h == kTombstoneKey) return;
    uint32_t idx = hash64(h) & (kImgTableCap - 1u);
    int32_t firstTomb = -1;
    for (uint32_t probe = 0; probe < kImgTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kImgTableCap - 1u);
        uint64_t cur = d.imgs[slot].handle;
        if (cur == h) {
            d.imgs[slot].supportedMask = mask;
            d.imgs[slot].width = w;
            d.imgs[slot].height = hgt;
            return;
        }
        if (cur == kTombstoneKey && firstTomb < 0) firstTomb = static_cast<int32_t>(slot);
        if (cur == kEmptyKey) {
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : slot;
            d.imgs[dst] = {h, mask, w, hgt};
            return;
        }
    }
    if (firstTomb >= 0) d.imgs[firstTomb] = {h, mask, w, hgt};
}

static const ImgEntry* getImgLocked(const DeviceSlot& d, uint64_t h) {
    if (h == kEmptyKey || h == kTombstoneKey) return nullptr;
    uint32_t idx = hash64(h) & (kImgTableCap - 1u);
    for (uint32_t probe = 0; probe < kImgTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kImgTableCap - 1u);
        uint64_t cur = d.imgs[slot].handle;
        if (cur == h) return &d.imgs[slot];
        if (cur == kEmptyKey) return nullptr;
    }
    return nullptr;
}

static void delImgLocked(DeviceSlot& d, uint64_t h) {
    if (h == kEmptyKey || h == kTombstoneKey) return;
    uint32_t idx = hash64(h) & (kImgTableCap - 1u);
    for (uint32_t probe = 0; probe < kImgTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kImgTableCap - 1u);
        uint64_t cur = d.imgs[slot].handle;
        if (cur == h) { d.imgs[slot] = {kTombstoneKey, 0, 0, 0}; return; }
        if (cur == kEmptyKey) return;
    }
}

static void putViewLocked(DeviceSlot& d, uint64_t h, uint8_t mask, VkFormat fmt, uint16_t w, uint16_t hgt) {
    if (h == kEmptyKey || h == kTombstoneKey) return;
    uint32_t idx = hash64(h) & (kViewTableCap - 1u);
    int32_t firstTomb = -1;
    for (uint32_t probe = 0; probe < kViewTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kViewTableCap - 1u);
        uint64_t cur = d.views[slot].handle;
        if (cur == h) {
            d.views[slot].supportedMask = mask;
            d.views[slot].width = w;
            d.views[slot].height = hgt;
            d.views[slot].format = fmt;
            return;
        }
        if (cur == kTombstoneKey && firstTomb < 0) firstTomb = static_cast<int32_t>(slot);
        if (cur == kEmptyKey) {
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : slot;
            d.views[dst] = {h, mask, w, hgt, fmt};
            return;
        }
    }
    if (firstTomb >= 0) d.views[firstTomb] = {h, mask, w, hgt, fmt};
}

static const ViewEntry* getViewLocked(const DeviceSlot& d, uint64_t h) {
    if (h == kEmptyKey || h == kTombstoneKey) return nullptr;
    uint32_t idx = hash64(h) & (kViewTableCap - 1u);
    for (uint32_t probe = 0; probe < kViewTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kViewTableCap - 1u);
        uint64_t cur = d.views[slot].handle;
        if (cur == h) return &d.views[slot];
        if (cur == kEmptyKey) return nullptr;
    }
    return nullptr;
}

static void delViewLocked(DeviceSlot& d, uint64_t h) {
    if (h == kEmptyKey || h == kTombstoneKey) return;
    uint32_t idx = hash64(h) & (kViewTableCap - 1u);
    for (uint32_t probe = 0; probe < kViewTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kViewTableCap - 1u);
        uint64_t cur = d.views[slot].handle;
        if (cur == h) { d.views[slot] = {kTombstoneKey, 0, 0, 0, VK_FORMAT_UNDEFINED}; return; }
        if (cur == kEmptyKey) return;
    }
}

static void putLayoutLocked(DeviceSlot& d, uint64_t h, VkShaderStageFlags stages) {
    if (h == kEmptyKey || h == kTombstoneKey) return;
    uint32_t idx = hash64(h) & (kLayoutTableCap - 1u);
    int32_t firstTomb = -1;
    for (uint32_t probe = 0; probe < kLayoutTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kLayoutTableCap - 1u);
        uint64_t cur = d.layouts[slot].handle;
        if (cur == h) { d.layouts[slot].gazeStages = stages; return; }
        if (cur == kTombstoneKey && firstTomb < 0) firstTomb = static_cast<int32_t>(slot);
        if (cur == kEmptyKey) {
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : slot;
            d.layouts[dst] = {h, stages};
            return;
        }
    }
    if (firstTomb >= 0) d.layouts[firstTomb] = {h, stages};
}

static VkShaderStageFlags getLayoutStagesLocked(const DeviceSlot& d, uint64_t h) {
    if (h == kEmptyKey || h == kTombstoneKey) return 0;
    uint32_t idx = hash64(h) & (kLayoutTableCap - 1u);
    for (uint32_t probe = 0; probe < kLayoutTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kLayoutTableCap - 1u);
        uint64_t cur = d.layouts[slot].handle;
        if (cur == h) return d.layouts[slot].gazeStages;
        if (cur == kEmptyKey) return 0;
    }
    return 0;
}

static void delLayoutLocked(DeviceSlot& d, uint64_t h) {
    if (h == kEmptyKey || h == kTombstoneKey) return;
    uint32_t idx = hash64(h) & (kLayoutTableCap - 1u);
    for (uint32_t probe = 0; probe < kLayoutTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kLayoutTableCap - 1u);
        uint64_t cur = d.layouts[slot].handle;
        if (cur == h) { d.layouts[slot] = {kTombstoneKey, 0}; return; }
        if (cur == kEmptyKey) return;
    }
}

static inline float absF(float v) { return (v < 0.0f) ? -v : v; }

static void snapshotPassGazeLocked(CbEntry& cbe) {
    cbe.passUvX[0] = 0.5f; cbe.passUvX[1] = 0.5f;
    cbe.passUvY[0] = 0.5f; cbe.passUvY[1] = 0.5f;
    cbe.passRadFrac = 0.28f;
    cbe.hasPassGazeSnap = true;
    resolveSharedGazeLocked();
    if (gSharedGazePtr == nullptr) return;

    uint64_t curMonoNs = nowMonoNs();
    for (int spin = 0; spin < 4; spin++) {
        uint32_t s0 = __atomic_load_n(&gSharedGazePtr->seq, __ATOMIC_ACQUIRE);
        if (s0 & 1u) continue;
        float rx0 = 0.5f, ry0 = 0.5f, rx1 = 0.5f, ry1 = 0.5f, rf = 0.28f;
        uint8_t ver = 0u, flg = 0u;
        uint64_t sampleNs = 0u;
        __atomic_load(&gSharedGazePtr->srcUvX[0], &rx0, __ATOMIC_RELAXED);
        __atomic_load(&gSharedGazePtr->srcUvY[0], &ry0, __ATOMIC_RELAXED);
        __atomic_load(&gSharedGazePtr->srcUvX[1], &rx1, __ATOMIC_RELAXED);
        __atomic_load(&gSharedGazePtr->srcUvY[1], &ry1, __ATOMIC_RELAXED);
        __atomic_load(&gSharedGazePtr->roiRadiusFrac, &rf, __ATOMIC_RELAXED);
        ver      = __atomic_load_n(&gSharedGazePtr->version, __ATOMIC_RELAXED);
        flg      = __atomic_load_n(&gSharedGazePtr->flags, __ATOMIC_RELAXED);
        if (ver >= kSfVrSharedGazeVersion) {
            __atomic_load(&gSharedGazePtr->sampleMonoNs, &sampleNs, __ATOMIC_RELAXED);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s1 = __atomic_load_n(&gSharedGazePtr->seq, __ATOMIC_RELAXED);
        if (s0 == s1 && s0 != 0u) {
            bool fresh = (ver < kSfVrSharedGazeVersion) ||
                         (sampleNs != 0u && curMonoNs + 50000000ULL >= sampleNs &&
                          (curMonoNs <= sampleNs || (curMonoNs - sampleNs) <= kSfVrSharedGazeMaxStaleNs));
            if (rf >= 0.10f && rf <= 0.85f) cbe.passRadFrac = rf;
            if (fresh && (ver < 3u || (flg & SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL) == 0u)) {
                if (rx0 >= 0.0f && rx0 <= 1.0f && ry0 >= 0.0f && ry0 <= 1.0f) {
                    cbe.passUvX[0] = rx0;
                    cbe.passUvY[0] = ry0;
                }
                if (rx1 >= 0.0f && rx1 <= 1.0f && ry1 >= 0.0f && ry1 <= 1.0f) {
                    cbe.passUvX[1] = rx1;
                    cbe.passUvY[1] = ry1;
                }
            }
            break;
        }
    }
}

static bool prepareGazePushLocked(CbEntry& cbe, float outGaze[4], VkPipelineLayout& outLayout, VkShaderStageFlags& outStages, PFN_vkCmdPushConstants& outPfn, DeviceSlot& d) {
    if (!cbe.inRendering || cbe.curLayout == VK_NULL_HANDLE || cbe.curGazeStages == 0 || !d.CmdPushConstants) {
        return false;
    }
    float g[4] = {0.0f, 0.0f, 1e16f, 0.0f};
    if (!cbe.inVr3dPass) {
        // Auxiliary render passes (2592^2 SharedSky, 1024^2 WaterRefraction, 256^2/512^2 Scope, VGUI):
        // explicitly push active=1.0, radSq=0.0 at (-1e6,-1e6) so patched $alphatest shaders always take
        // the 1-tap peripheral fast path instead of inheriting stale eye-pass 8-Rook state.
        if (gTargetAlphaGaze == 0) return false;
        g[0] = -1.0e6f;
        g[1] = -1.0e6f;
        g[2] = 0.0f;
        g[3] = 1.0f;
    } else if (gTargetAlphaGaze != 0) {
        if (!cbe.hasPassGazeSnap) {
            snapshotPassGazeLocked(cbe);
        }
        float vpMinX = static_cast<float>(cbe.renderX);
        float vpMinY = static_cast<float>(cbe.renderY);
        float vpW    = static_cast<float>(cbe.renderW);
        float vpH    = static_cast<float>(cbe.renderH);
        if (cbe.hasVp && cbe.vpW > 64.0f && absF(cbe.vpH) > 64.0f) {
            vpMinX = cbe.vpX;
            vpW    = cbe.vpW;
            vpMinY = (cbe.vpH < 0.0f) ? (cbe.vpY + cbe.vpH) : cbe.vpY;
            vpH    = absF(cbe.vpH);
        }
        uint32_t eye = cbe.passEyeIdx & 1u;
        if (cbe.renderW >= static_cast<uint32_t>(vpW * 1.75f)) {
            eye = (vpMinX >= static_cast<float>(cbe.renderW) * 0.40f) ? 1u : 0u;
        }
        float rPx = cbe.passRadFrac * vpW;
        g[0] = vpMinX + cbe.passUvX[eye] * vpW;
        g[1] = vpMinY + cbe.passUvY[eye] * vpH;
        g[2] = rPx * rPx;
        g[3] = 1.0f;
    }
    if (cbe.lastPushedLayout == cbe.curLayout && memcmp(cbe.lastPushedGaze, g, sizeof(g)) == 0) {
        return false;
    }
    memcpy(cbe.lastPushedGaze, g, sizeof(g));
    cbe.lastPushedLayout = cbe.curLayout;
    memcpy(outGaze, g, sizeof(g));
    outLayout = cbe.curLayout;
    outStages = cbe.curGazeStages;
    outPfn    = d.CmdPushConstants;
    return true;
}

static CbEntry* getOrCreateCbLocked(DeviceSlot& d, VkCommandBuffer cb, bool create) {
    void* p = reinterpret_cast<void*>(cb);
    if (!p || p == reinterpret_cast<void*>(1)) return nullptr;
    uint32_t idx = hash64(reinterpret_cast<uintptr_t>(p)) & (kCbTableCap - 1u);
    int32_t firstTomb = -1;
    for (uint32_t probe = 0; probe < kCbTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kCbTableCap - 1u);
        void* cur = d.cbs[slot].cb;
        if (cur == p) return &d.cbs[slot];
        if (cur == reinterpret_cast<void*>(1) && firstTomb < 0) firstTomb = static_cast<int32_t>(slot);
        if (cur == nullptr) {
            if (!create) return nullptr;
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : slot;
            d.cbs[dst] = CbEntry{};
            d.cbs[dst].cb = p;
            return &d.cbs[dst];
        }
    }
    if (create && firstTomb >= 0) {
        d.cbs[firstTomb] = CbEntry{};
        d.cbs[firstTomb].cb = p;
        return &d.cbs[firstTomb];
    }
    return nullptr;
}

static void delCbLocked(DeviceSlot& d, VkCommandBuffer cb) {
    void* p = reinterpret_cast<void*>(cb);
    if (!p || p == reinterpret_cast<void*>(1)) return;
    uint32_t idx = hash64(reinterpret_cast<uintptr_t>(p)) & (kCbTableCap - 1u);
    for (uint32_t probe = 0; probe < kCbTableCap; probe++) {
        uint32_t slot = (idx + probe) & (kCbTableCap - 1u);
        void* cur = d.cbs[slot].cb;
        if (cur == p) {
            d.cbs[slot] = CbEntry{};
            d.cbs[slot].cb = reinterpret_cast<void*>(1);
            return;
        }
        if (cur == nullptr) return;
    }
}

static bool hasVrsAttachmentInChain(const void* pNext) {
    const auto* cur = reinterpret_cast<const VkBaseInStructure*>(pNext);
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR ||
            cur->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_INFO_EXT ||
            cur->sType == VK_STRUCTURE_TYPE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT) {
            return true;
        }
        cur = cur->pNext;
    }
    return false;
}

// --- SPIR-V 8-Rook UV-Footprint Alpha-Test Supersampler (Validated 100% with spirv-val) ---

struct SpvBuf {
    uint32_t* data = nullptr;
    size_t    len = 0;
    size_t    cap = 0;

    bool reserve(size_t need) {
        if (need <= cap) return true;
        size_t ncap = cap ? cap * 2 : 1024;
        while (ncap < need) ncap *= 2;
        auto* p = static_cast<uint32_t*>(realloc(data, ncap * sizeof(uint32_t)));
        if (!p) return false;
        data = p;
        cap = ncap;
        return true;
    }
    bool appendWords(const uint32_t* w, size_t n) {
        if (!reserve(len + n)) return false;
        memcpy(data + len, w, n * sizeof(uint32_t));
        len += n;
        return true;
    }
    bool emit1(uint16_t op, uint32_t a0) {
        uint32_t w[2] = {(2u << 16) | op, a0};
        return appendWords(w, 2);
    }
    bool emit2(uint16_t op, uint32_t a0, uint32_t a1) {
        uint32_t w[3] = {(3u << 16) | op, a0, a1};
        return appendWords(w, 3);
    }
    bool emit3(uint16_t op, uint32_t a0, uint32_t a1, uint32_t a2) {
        uint32_t w[4] = {(4u << 16) | op, a0, a1, a2};
        return appendWords(w, 4);
    }
    bool emit4(uint16_t op, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
        uint32_t w[5] = {(5u << 16) | op, a0, a1, a2, a3};
        return appendWords(w, 5);
    }
    bool emit5(uint16_t op, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
        uint32_t w[6] = {(6u << 16) | op, a0, a1, a2, a3, a4};
        return appendWords(w, 6);
    }
    bool emit6(uint16_t op, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5) {
        uint32_t w[7] = {(7u << 16) | op, a0, a1, a2, a3, a4, a5};
        return appendWords(w, 7);
    }
    bool emit7(uint16_t op, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6) {
        uint32_t w[8] = {(8u << 16) | op, a0, a1, a2, a3, a4, a5, a6};
        return appendWords(w, 8);
    }
};

static inline uint32_t f32Bits(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static uint32_t* patchAlphaTestSpirv(const uint32_t* words, size_t wordCount, size_t& outWordCount) {
    outWordCount = 0;
    if (!words || wordCount < 20 || wordCount > 131072 || words[0] != 0x07230203u) return nullptr;
    uint32_t bound = words[3];
    if (bound < 8 || bound > 131072) return nullptr;

    bool     isFrag = false;
    bool     hasImgQueryCap = false;
    uint32_t glslExt = 0;
    uint32_t demoteCount = 0;
    uint32_t specId12 = 0, specId1 = 0;
    uint32_t tBool = 0, tUint = 0, tInt = 0, tV2Int = 0, tFloat = 0, tV2Float = 0, tV4Float = 0;
    size_t   tFloatWi = 0;
    uint32_t ptrUboUint = 0, ptrPushUint = 0, ptrPushFloat = 0, ptrInputV4Float = 0;
    uint32_t specStateVar = 0, alphaFuncId = 0;
    uint32_t renderStateVar = 0, renderStateStruct = 0, alphaRefType = 0;
    uint32_t builtInFragCoordId = 0, fragCoordVar = 0;
    size_t   fragEntryWi = 0, firstTypeWi = 0;
    uint32_t fragEntryCount = 0;
    uint32_t pushVar = 0, pushVarPtrType = 0, pushVarCount = 0;
    struct StructMeta { uint32_t id; size_t wi; uint32_t members; };
    struct PtrMeta    { uint32_t ptrId; uint32_t pointeeId; };
    struct OffMeta    { uint32_t structId; uint32_t byteOff; };
    StructMeta structs[32] = {}; uint32_t nStructs = 0;
    PtrMeta    pushPtrs[16] = {}; uint32_t nPushPtrs = 0;
    OffMeta    memOffs[128] = {}; uint32_t nMemOffs = 0;
    uint32_t t0Vars[8] = {};
    uint32_t nT0Vars = 0;
    size_t   firstFuncIdx = 0;

    size_t wi = 5;
    while (wi < wordCount) {
        uint32_t wc = words[wi] >> 16;
        uint16_t op = static_cast<uint16_t>(words[wi] & 0xFFFFu);
        if (wc == 0 || wi + wc > wordCount) return nullptr;
        if (op == 54 && firstFuncIdx == 0) firstFuncIdx = wi; // OpFunction
        if (firstFuncIdx == 0) {
            if (firstTypeWi == 0 && op >= 19 && op <= 59) firstTypeWi = wi;
            if (op == 17 && wc >= 2 && words[wi + 1] == 50) { // OpCapability ImageQuery = 50
                hasImgQueryCap = true;
            } else if (op == 15 && wc >= 4 && words[wi + 1] == 4) {
                isFrag = true;
                fragEntryWi = wi;
                fragEntryCount++;
            } else if (op == 11 && wc >= 3) {
                const char* s = reinterpret_cast<const char*>(&words[wi + 2]);
                if (strncmp(s, "GLSL.std.450", 12) == 0) glslExt = words[wi + 1];
            } else if (op == 5 && wc >= 3) {
                const char* s = reinterpret_cast<const char*>(&words[wi + 2]);
                if (strcmp(s, "t0_2d") == 0 || strcmp(s, "s0_2d") == 0) {
                    if (nT0Vars < 8) t0Vars[nT0Vars++] = words[wi + 1];
                } else if (strcmp(s, "spec_state") == 0) {
                    specStateVar = words[wi + 1];
                } else if (strcmp(s, "alpha_func") == 0) {
                    alphaFuncId = words[wi + 1];
                } else if (strcmp(s, "render_state") == 0) {
                    renderStateVar = words[wi + 1];
                } else if (strcmp(s, "render_state_t") == 0) {
                    renderStateStruct = words[wi + 1];
                }
            } else if (op == 71 && wc >= 4 && words[wi + 2] == 1) { // SpecId
                if (words[wi + 3] == 12) specId12 = words[wi + 1];
                else if (words[wi + 3] == 1) specId1 = words[wi + 1];
            } else if (op == 71 && wc >= 4 && words[wi + 2] == 11 && words[wi + 3] == 15) { // BuiltIn FragCoord
                builtInFragCoordId = words[wi + 1];
            } else if (op == 72 && wc >= 5 && words[wi + 3] == 35) { // OpMemberDecorate Offset
                if (nMemOffs < 128) memOffs[nMemOffs++] = {words[wi + 1], words[wi + 4]};
            } else if (op == 20 && wc >= 2) {
                tBool = words[wi + 1];
            } else if (op == 21 && wc >= 4 && words[wi + 2] == 32 && words[wi + 3] == 0) {
                tUint = words[wi + 1];
            } else if (op == 21 && wc >= 4 && words[wi + 2] == 32 && words[wi + 3] == 1) {
                tInt = words[wi + 1];
            } else if (op == 22 && wc >= 3 && words[wi + 2] == 32) {
                tFloat = words[wi + 1];
                tFloatWi = wi;
            } else if (op == 23 && wc >= 4 && words[wi + 2] == tInt && words[wi + 3] == 2) {
                tV2Int = words[wi + 1];
            } else if (op == 23 && wc >= 4 && words[wi + 2] == tFloat && words[wi + 3] == 2) {
                tV2Float = words[wi + 1];
            } else if (op == 23 && wc >= 4 && words[wi + 2] == tFloat && words[wi + 3] == 4) {
                tV4Float = words[wi + 1];
            } else if (op == 30 && wc >= 2) {
                if (nStructs < 32) structs[nStructs++] = {words[wi + 1], wi, wc - 2u};
                if (wc >= 7 && renderStateStruct != 0 && words[wi + 1] == renderStateStruct) {
                    alphaRefType = words[wi + 6]; // Member 4 ("alpha_ref") type ID
                }
            } else if (op == 32 && wc >= 4 && words[wi + 2] == 1 && tV4Float != 0 && words[wi + 3] == tV4Float) {
                ptrInputV4Float = words[wi + 1];
            } else if (op == 32 && wc >= 4 && words[wi + 2] == 2 && words[wi + 3] == tUint) {
                ptrUboUint = words[wi + 1];
            } else if (op == 32 && wc >= 4 && words[wi + 2] == 9) { // PushConstant=9
                if (tUint != 0 && words[wi + 3] == tUint) ptrPushUint = words[wi + 1];
                else if (tFloat != 0 && words[wi + 3] == tFloat) ptrPushFloat = words[wi + 1];
                if (nPushPtrs < 16) pushPtrs[nPushPtrs++] = {words[wi + 1], words[wi + 3]};
            } else if (op == 59 && wc >= 4 && words[wi + 3] == 1) { // Input variable
                if (builtInFragCoordId != 0 && words[wi + 2] == builtInFragCoordId &&
                    ptrInputV4Float != 0 && words[wi + 1] == ptrInputV4Float) {
                    fragCoordVar = words[wi + 2];
                }
            } else if (op == 59 && wc >= 4 && words[wi + 3] == 9) { // PushConstant variable
                pushVar = words[wi + 2];
                pushVarPtrType = words[wi + 1];
                pushVarCount++;
            }
        } else {
            if (op == 252 || op == 5380 || op == 4416) demoteCount++;
        }
        wi += wc;
    }

    if (!isFrag || demoteCount == 0 || !glslExt || !tBool || !tFloat || !tV4Float || nT0Vars == 0 || firstFuncIdx == 0) {
        return nullptr;
    }
    bool canBindlessAlpha = (specStateVar != 0 && specId12 != 0 && specId1 != 0 && tUint != 0);
    bool canLegacyAlpha   = (alphaFuncId != 0 && tUint != 0);
    if (!canBindlessAlpha && !canLegacyAlpha && demoteCount < 2) {
        return nullptr;
    }

    // Allocate O(1) SSA tables indexed by SPIR-V ID (< bound)
    auto* loadSrc = static_cast<uint32_t*>(calloc(bound, sizeof(uint32_t)));
    auto* siType  = static_cast<uint32_t*>(calloc(bound, sizeof(uint32_t)));
    auto* siImg   = static_cast<uint32_t*>(calloc(bound, sizeof(uint32_t)));
    auto* siSamp  = static_cast<uint32_t*>(calloc(bound, sizeof(uint32_t)));
    auto* siWi    = static_cast<size_t*>(calloc(bound, sizeof(size_t)));
    auto* isV4f   = static_cast<uint8_t*>(calloc(bound, sizeof(uint8_t)));
    if (!loadSrc || !siType || !siImg || !siSamp || !siWi || !isV4f) {
        free(loadSrc); free(siType); free(siImg); free(siSamp); free(siWi); free(isV4f);
        return nullptr;
    }

    struct Target {
        size_t   funcStart;
        uint32_t origLabel;
        size_t   sampleWi;
        uint32_t siId;
        bool     skipOrigSi;
    };
    Target targets[8] = {};
    uint32_t nTargets = 0;

    size_t   curFunc = 0;
    uint32_t curLabel = 0;
    bool     funcHasTarget = false;
    wi = firstFuncIdx;
    while (wi < wordCount) {
        uint32_t wc = words[wi] >> 16;
        uint16_t op = static_cast<uint16_t>(words[wi] & 0xFFFFu);
        if (op == 54) { curFunc = wi; curLabel = 0; funcHasTarget = false; }
        else if (op == 248 && wc >= 2) { curLabel = words[wi + 1]; }
        else if (op == 61 && wc >= 4 && words[wi + 2] < bound) {
            if (words[wi + 1] == tV4Float) isV4f[words[wi + 2]] = 1;
            loadSrc[words[wi + 2]] = words[wi + 3];
        } else if (op == 86 && wc == 5 && words[wi + 2] < bound) {
            uint32_t sid = words[wi + 2];
            siType[sid] = words[wi + 1];
            siImg[sid]  = words[wi + 3];
            siSamp[sid] = words[wi + 4];
            siWi[sid]   = wi;
        } else if (wc >= 3 && words[wi + 2] < bound &&
                   (op == 49 || op == 50 || op == 51 || op == 65 || op == 79 || op == 80 ||
                    op == 81 || op == 128 || op == 129 || op == 133 || op == 134 || op == 169 || op == 245)) {
            if (words[wi + 1] == tV4Float) isV4f[words[wi + 2]] = 1;
        } else if (op == 87 && wc == 5 && words[wi + 1] == tV4Float && !funcHasTarget && nTargets < 8) {
            uint32_t resId   = words[wi + 2];
            uint32_t sid     = words[wi + 3];
            uint32_t coordId = words[wi + 4];
            if (resId < bound) isV4f[resId] = 1;
            if (sid < bound && coordId < bound && isV4f[coordId] && curLabel != 0) {
                uint32_t imgId = siImg[sid] ? siImg[sid] : sid;
                uint32_t varId = (imgId < bound) ? loadSrc[imgId] : 0;
                bool matchT0 = false;
                for (uint32_t k = 0; k < nT0Vars; k++) {
                    if (t0Vars[k] == varId) { matchT0 = true; break; }
                }
                if (matchT0) {
                    bool skipSi = false;
                    if (siType[sid] != 0 && siWi[sid] > 0) {
                        bool usedEarly = false;
                        size_t chk = siWi[sid] + 5;
                        while (chk < wi) {
                            uint32_t cwc = words[chk] >> 16;
                            for (uint32_t j = 1; j < cwc; j++) {
                                if (words[chk + j] == sid) { usedEarly = true; break; }
                            }
                            if (usedEarly) break;
                            chk += cwc;
                        }
                        skipSi = !usedEarly;
                    }
                    targets[nTargets++] = {curFunc, curLabel, wi, sid, skipSi};
                    funcHasTarget = true;
                }
            }
        }
        wi += wc;
    }

    if (nTargets == 0) {
        free(loadSrc); free(siType); free(siImg); free(siSamp); free(siWi); free(isV4f);
        return nullptr;
    }

    SpvBuf globals;
    auto allocId = [&]() -> uint32_t { return bound++; };

    if (!tUint)    { tUint = allocId();    globals.emit3(21, tUint, 32u, 0u); }
    if (!tInt)     { tInt = allocId();     globals.emit3(21, tInt,  32u, 1u); }
    if (!tV2Int)   { tV2Int = allocId();   globals.emit3(23, tV2Int, tInt, 2u); }
    if (!tV2Float) { tV2Float = allocId(); globals.emit3(23, tV2Float, tFloat, 2u); }

    if (canBindlessAlpha && ptrUboUint == 0) {
        ptrUboUint = allocId();
        globals.emit3(32, ptrUboUint, 2u, tUint);
    }
    bool canReadAlphaRefU = (renderStateVar != 0 && alphaRefType != 0 && alphaRefType == tUint);
    bool canReadAlphaRefF = (renderStateVar != 0 && alphaRefType != 0 && alphaRefType == tFloat);
    if (canReadAlphaRefU && ptrPushUint == 0) {
        ptrPushUint = allocId();
        globals.emit3(32, ptrPushUint, 9u, tUint);
    }
    if (canReadAlphaRefF && ptrPushFloat == 0) {
        ptrPushFloat = allocId();
        globals.emit3(32, ptrPushFloat, 9u, tFloat);
    }

    // Gaze-cone gate setup: 4 floats at PushConstant offset [192..208) + BuiltIn FragCoord
    bool     canGazeGate     = (fragEntryCount == 1 && fragEntryWi != 0 && firstTypeWi != 0 && pushVarCount <= 1);
    bool     needNewFragCoord= false;
    bool     needNewPushBlock= false;
    uint32_t pushStructType  = 0;
    size_t   pushStructWi    = 0;
    uint32_t gazeMemberBase  = 0;
    if (canGazeGate && builtInFragCoordId != 0 && fragCoordVar == 0) {
        canGazeGate = false;
    }
    if (canGazeGate) {
        if (pushVarCount == 1) {
            for (uint32_t i = 0; i < nPushPtrs; i++) {
                if (pushPtrs[i].ptrId == pushVarPtrType) { pushStructType = pushPtrs[i].pointeeId; break; }
            }
            uint32_t origMembers = 0;
            for (uint32_t i = 0; i < nStructs; i++) {
                if (structs[i].id == pushStructType) {
                    pushStructWi = structs[i].wi;
                    origMembers  = structs[i].members;
                    break;
                }
            }
            uint32_t maxOff = 0;
            for (uint32_t i = 0; i < nMemOffs; i++) {
                if (memOffs[i].structId == pushStructType && memOffs[i].byteOff > maxOff) {
                    maxOff = memOffs[i].byteOff;
                }
            }
            if (pushStructType == 0 || pushStructWi == 0 || tFloatWi == 0 || tFloatWi >= pushStructWi || maxOff > 160u) {
                canGazeGate = false;
            } else {
                gazeMemberBase = origMembers;
            }
        } else {
            needNewPushBlock = true;
            gazeMemberBase = 0;
        }
    }
    uint32_t cGazeM[4] = {};
    if (canGazeGate) {
        if (ptrPushFloat == 0) {
            ptrPushFloat = allocId();
            globals.emit3(32, ptrPushFloat, 9u, tFloat);
        }
        if (fragCoordVar == 0) {
            needNewFragCoord = true;
            if (ptrInputV4Float == 0) {
                ptrInputV4Float = allocId();
                globals.emit3(32, ptrInputV4Float, 1u, tV4Float);
            }
            fragCoordVar = allocId();
            globals.emit3(59, ptrInputV4Float, fragCoordVar, 1u);
        }
        if (needNewPushBlock) {
            pushStructType = allocId();
            globals.emit5(30, pushStructType, tFloat, tFloat, tFloat, tFloat);
            uint32_t newPushPtr = allocId();
            globals.emit3(32, newPushPtr, 9u, pushStructType);
            pushVar = allocId();
            globals.emit3(59, newPushPtr, pushVar, 9u);
        }
        for (uint32_t k = 0; k < 4u; k++) {
            cGazeM[k] = allocId();
            globals.emit3(43, tUint, cGazeM[k], gazeMemberBase + k);
        }
    }

    uint32_t cU0  = allocId(); globals.emit3(43, tUint, cU0,  0u);
    uint32_t cU1  = allocId(); globals.emit3(43, tUint, cU1,  1u);
    uint32_t cU3  = allocId(); globals.emit3(43, tUint, cU3,  3u);
    uint32_t cU4  = allocId(); globals.emit3(43, tUint, cU4,  4u);  // VK_COMPARE_OP_GREATER / member 4
    uint32_t cU6  = allocId(); globals.emit3(43, tUint, cU6,  6u);  // VK_COMPARE_OP_GREATER_OR_EQUAL
    uint32_t cU21 = allocId(); globals.emit3(43, tUint, cU21, 21u);
    uint32_t cU96 = allocId(); globals.emit3(43, tUint, cU96, 96u); // Low-ref cutout threshold (fence_alpha=77, rails=128)
    uint32_t cI0   = allocId(); globals.emit3(43, tInt, cI0,   0u);
    uint32_t cI512 = allocId(); globals.emit3(43, tInt, cI512, 512u);
    uint32_t cTrue  = allocId(); globals.emit2(41, tBool, cTrue);
    uint32_t cFalse = allocId(); globals.emit2(42, tBool, cFalse); // OpConstantFalse=42

    auto addFConst = [&](float v) -> uint32_t {
        uint32_t id = allocId();
        globals.emit3(43, tFloat, id, f32Bits(v));
        return id;
    };
    auto addV4Const = [&](float v) -> uint32_t {
        uint32_t sc = addFConst(v);
        uint32_t id = allocId();
        globals.emit6(44, tV4Float, id, sc, sc, sc, sc);
        return id;
    };

    // Experiment 10 (Astra 6.3 + Opus 5.5 architecture):
    // 1. Structural alpha-test (metalrail003a, powertower01): 100% Experiment 7 (8 Rook taps @ Bias=-1.75, max(meanA, 0.88*maxA))
    // 2. Low-ref 512x512 periodic mesh (fence_alpha=77): deterministic UV-Jacobian footprint suppression (zero texture taps beyond Nyquist!)
    uint32_t cScaleStruct= addFConst(0.29730178f);       // 2^(-1.75): exact Exp 7 mip shift via Grad!
    uint32_t cScaleMesh  = addFConst(0.50f);             // 2^(-1.00) near mesh mip scale
    uint32_t cEps        = addFConst(0.001f);
    uint32_t c0          = addFConst(0.0f);
    uint32_t cHalf       = addFConst(0.5f);
    uint32_t c1          = addFConst(1.0f);
    uint32_t c0125       = addFConst(0.125f);
    uint32_t c088        = addFConst(0.88f);
    uint32_t c038        = addFConst(0.38f);
    uint32_t cTrLo       = addFConst(180.0f);            // ~7 m on 717 texel/m mesh
    uint32_t cTrInv      = addFConst(1.0f / 470.0f);     // Full suppression at trace >= 650 (~13.5 m, well before 40m dam!)
    uint32_t cFadeCut    = addFConst(0.999f);
    uint32_t v4Zero      = addV4Const(0.0f);

    static const float kRookX[8] = {-7.0f/16.0f, -5.0f/16.0f, -3.0f/16.0f, -1.0f/16.0f,
                                     1.0f/16.0f,  3.0f/16.0f,  5.0f/16.0f,  7.0f/16.0f};
    static const float kRookY[8] = {-3.0f/16.0f,  5.0f/16.0f, -7.0f/16.0f,  1.0f/16.0f,
                                    -1.0f/16.0f,  7.0f/16.0f, -5.0f/16.0f,  3.0f/16.0f};
    uint32_t v4Kx[8] = {}, v4Ky[8] = {};
    for (int r = 0; r < 8; r++) {
        v4Kx[r] = addV4Const(kRookX[r]);
        v4Ky[r] = addV4Const(kRookY[r]);
    }

    SpvBuf out;
    out.reserve(wordCount + globals.len + 256);
    out.appendWords(words, 5);

    size_t   activeFunc = 0;
    size_t   phiAfterWi = 0;
    uint32_t phiOldLbl = 0, phiNewLbl = 0;
    uint32_t remapOldSi = 0, remapNewSi = 0;

    wi = 5;
    bool spv14Plus = (words[1] >= 0x00010400u);
    while (wi < wordCount) {
        if (canGazeGate && wi == firstTypeWi) {
            if (needNewFragCoord) {
                out.emit3(71, fragCoordVar, 11u, 15u); // OpDecorate BuiltIn FragCoord
            }
            if (needNewPushBlock) {
                out.emit2(71, pushStructType, 2u);     // OpDecorate Block
            }
            for (uint32_t k = 0; k < 4u; k++) {
                out.emit4(72, pushStructType, gazeMemberBase + k, 35u, kGazePushOffset + 4u * k);
            }
        }
        if (wi == firstFuncIdx) {
            out.appendWords(globals.data, globals.len);
        }
        uint32_t wc = words[wi] >> 16;
        uint16_t op = static_cast<uint16_t>(words[wi] & 0xFFFFu);
        if (canGazeGate && wi == fragEntryWi) {
            size_t nw = 0;
            while (3u + nw < wc) {
                uint32_t w = words[wi + 3u + nw];
                nw++;
                if ((w & 0xFFu) == 0 || ((w >> 8) & 0xFFu) == 0 || ((w >> 16) & 0xFFu) == 0 || ((w >> 24) & 0xFFu) == 0) {
                    break;
                }
            }
            bool hasFc = false, hasPv = false;
            for (size_t j = 3u + nw; j < wc; j++) {
                if (words[wi + j] == fragCoordVar) hasFc = true;
                if (words[wi + j] == pushVar)      hasPv = true;
            }
            uint32_t extraIds[2] = {};
            uint32_t nExtra = 0;
            if (!hasFc) extraIds[nExtra++] = fragCoordVar;
            if (spv14Plus && !hasPv) extraIds[nExtra++] = pushVar;
            if (!out.reserve(out.len + wc + nExtra)) break;
            out.data[out.len++] = ((wc + nExtra) << 16) | op;
            for (uint32_t j = 1; j < wc; j++) out.data[out.len++] = words[wi + j];
            for (uint32_t j = 0; j < nExtra; j++) out.data[out.len++] = extraIds[j];
            wi += wc;
            continue;
        }
        if (canGazeGate && !needNewPushBlock && wi == pushStructWi) {
            if (!out.reserve(out.len + wc + 4u)) break;
            out.data[out.len++] = ((wc + 4u) << 16) | op;
            for (uint32_t j = 1; j < wc; j++) out.data[out.len++] = words[wi + j];
            for (uint32_t k = 0; k < 4u; k++) out.data[out.len++] = tFloat;
            wi += wc;
            continue;
        }
        if (op == 54) {
            activeFunc = wi;
            phiOldLbl = phiNewLbl = 0;
            remapOldSi = remapNewSi = 0;
        } else if (op == 248) {
            remapOldSi = remapNewSi = 0;
        }

        // Skip original OpSampledImage if moved into fast/ss/cont blocks
        bool skipThis = false;
        const Target* hitTarget = nullptr;
        for (uint32_t t = 0; t < nTargets; t++) {
            if (targets[t].skipOrigSi && siType[targets[t].siId] != 0 && siWi[targets[t].siId] == wi) {
                skipThis = true;
                break;
            }
            if (targets[t].sampleWi == wi) {
                hitTarget = &targets[t];
            }
        }
        if (skipThis) {
            wi += wc;
            continue;
        }

        if (hitTarget) {
            uint32_t resId   = words[wi + 2];
            uint32_t sid     = hitTarget->siId;
            uint32_t coordId = words[wi + 4];
            bool     hasSi   = (siType[sid] != 0);

            uint32_t dxId = allocId(); out.emit3(207, tV4Float, dxId, coordId); // OpDPdx
            uint32_t dyId = allocId(); out.emit3(208, tV4Float, dyId, coordId); // OpDPdy

            // Restrict strictly to GREATER (4) or GREATER_OR_EQUAL (6) cutout alpha tests!
            uint32_t isAt = cFalse;
            if (canBindlessAlpha) {
                uint32_t bSpec = allocId(); out.emit4(171, tBool, bSpec, specId12, cU0);
                uint32_t pDw1  = allocId(); out.emit4(65,  ptrUboUint, pDw1, specStateVar, cU1);
                uint32_t uDw1  = allocId(); out.emit3(61,  tUint, uDw1, pDw1);
                uint32_t dw1   = allocId(); out.emit5(169, tUint, dw1, bSpec, specId1, uDw1);
                uint32_t afunc = allocId(); out.emit5(203, tUint, afunc, dw1, cU21, cU3);
                uint32_t isGt  = allocId(); out.emit4(170, tBool, isGt, afunc, cU4); // OpIEqual == 4
                uint32_t isGe  = allocId(); out.emit4(170, tBool, isGe, afunc, cU6); // OpIEqual == 6
                isAt           = allocId(); out.emit4(166, tBool, isAt, isGt, isGe); // OpLogicalOr
            } else if (canLegacyAlpha) {
                uint32_t isGt  = allocId(); out.emit4(170, tBool, isGt, alphaFuncId, cU4);
                uint32_t isGe  = allocId(); out.emit4(170, tBool, isGe, alphaFuncId, cU6);
                isAt           = allocId(); out.emit4(166, tBool, isAt, isGt, isGe);
            } else if (demoteCount >= 2) {
                isAt = cTrue;
            }

            uint32_t ssLbl   = allocId();
            uint32_t fastLbl = allocId();
            uint32_t contLbl = allocId();
            phiAfterWi = wi;
            phiOldLbl  = hitTarget->origLabel;
            phiNewLbl  = contLbl;

            out.emit2(247, contLbl, 0u);
            out.emit3(250, isAt, ssLbl, fastLbl);

            // Fast path (opaque / non-cutout materials: original 1-tap sample, zero extra cost)
            out.emit1(248, fastLbl);
            uint32_t siFast = hasSi ? allocId() : sid;
            if (hasSi) out.emit4(86, siType[sid], siFast, siImg[sid], siSamp[sid]);
            uint32_t fastVal = allocId();
            out.emit4(87, tV4Float, fastVal, siFast, coordId);
            out.emit1(249, contLbl);

            // Cutout $alphatest path: check deterministic UV-Jacobian footprint for low-ref 512x512 mesh first!
            out.emit1(248, ssLbl);
            bool canMeshFootprint = hasSi && hasImgQueryCap && (canReadAlphaRefU || canReadAlphaRefF);
            uint32_t isMeshCand = cFalse;
            uint32_t fadeVal    = c0;
            uint32_t fullyUnres = cFalse;

            uint32_t dx2  = allocId(); out.emit6(79,  tV2Float, dx2, dxId, dxId, 0u, 1u); // OpVectorShuffle .xy
            uint32_t dy2  = allocId(); out.emit6(79,  tV2Float, dy2, dyId, dyId, 0u, 1u);

            if (canMeshFootprint) {
                uint32_t isLowRef = cFalse;
                if (canReadAlphaRefU) {
                    uint32_t pRef = allocId(); out.emit4(65,  ptrPushUint, pRef, renderStateVar, cU4);
                    uint32_t aRef = allocId(); out.emit3(61,  tUint, aRef, pRef);
                    isLowRef      = allocId(); out.emit4(178, tBool, isLowRef, aRef, cU96); // OpULessThanEqual=178
                } else {
                    uint32_t pRef = allocId(); out.emit4(65,  ptrPushFloat, pRef, renderStateVar, cU4);
                    uint32_t aRef = allocId(); out.emit3(61,  tFloat, aRef, pRef);
                    isLowRef      = allocId(); out.emit4(188, tBool, isLowRef, aRef, c038); // OpFOrdLessThanEqual=188
                }
                uint32_t szI  = allocId(); out.emit4(103, tV2Int, szI, siImg[sid], cI0); // OpImageQuerySizeLod
                uint32_t szX  = allocId(); out.emit4(81,  tInt,   szX, szI, 0u);
                uint32_t szY  = allocId(); out.emit4(81,  tInt,   szY, szI, 1u);
                uint32_t eqX  = allocId(); out.emit4(170, tBool,  eqX, szX, cI512);
                uint32_t eqY  = allocId(); out.emit4(170, tBool,  eqY, szY, cI512);
                uint32_t eqXY = allocId(); out.emit4(167, tBool,  eqXY, eqX, eqY);       // OpLogicalAnd
                isMeshCand    = allocId(); out.emit4(167, tBool,  isMeshCand, isLowRef, eqXY);

                uint32_t szF  = allocId(); out.emit3(111, tV2Float, szF, szI);           // OpConvertSToF
                uint32_t vX   = allocId(); out.emit4(133, tV2Float, vX,  dx2, szF);
                uint32_t vY   = allocId(); out.emit4(133, tV2Float, vY,  dy2, szF);
                uint32_t dotX = allocId(); out.emit4(148, tFloat,   dotX, vX, vX);       // OpDot
                uint32_t dotY = allocId(); out.emit4(148, tFloat,   dotY, vY, vY);
                uint32_t tr   = allocId(); out.emit4(129, tFloat,   tr,   dotX, dotY);   // trace = |X|^2 + |Y|^2
                uint32_t tSub = allocId(); out.emit4(131, tFloat,   tSub, tr, cTrLo);
                uint32_t tMul = allocId(); out.emit4(133, tFloat,   tMul, tSub, cTrInv);
                fadeVal       = allocId(); out.emit7(12,  tFloat,   fadeVal, glslExt, 43u, tMul, c0, c1); // FClamp
                uint32_t geF  = allocId(); out.emit4(190, tBool,    geF, fadeVal, cFadeCut); // OpFOrdGreaterThanEqual
                fullyUnres    = allocId(); out.emit4(167, tBool,    fullyUnres, isMeshCand, geF);
            }

            uint32_t supLbl     = allocId();
            uint32_t rookLbl    = allocId();
            uint32_t ssMergeLbl = allocId();
            out.emit2(247, ssMergeLbl, 0u);
            out.emit3(250, fullyUnres, supLbl, rookLbl);

            // Unresolved fine periodic mesh (>13.5m): guaranteed 0.0 alpha failure & 0 texture fetches!
            out.emit1(248, supLbl);
            out.emit1(249, ssMergeLbl);

            // Structural rails / towers (exact Exp 7: 8-Rook @ -1.75 via explicit Grad, 0.88*maxA) + resolved near mesh!
            out.emit1(248, rookLbl);
            uint32_t oneMinusFade = allocId(); out.emit4(131, tFloat,   oneMinusFade, c1, fadeVal);
            uint32_t meshScale    = allocId(); out.emit7(12,  tFloat,   meshScale, glslExt, 46u, cScaleMesh, c1, fadeVal); // FMix(0.5, 1.0, fade)
            uint32_t effScale     = allocId(); out.emit5(169, tFloat,   effScale, isMeshCand, meshScale, cScaleStruct);
            uint32_t gradX        = allocId(); out.emit4(142, tV2Float, gradX, dx2, effScale); // OpVectorTimesScalar
            uint32_t gradY        = allocId(); out.emit4(142, tV2Float, gradY, dy2, effScale);

            uint32_t periphLbl    = canGazeGate ? allocId() : 0u;
            uint32_t foveaRookLbl = canGazeGate ? allocId() : rookLbl;
            uint32_t gazeMergeLbl = canGazeGate ? allocId() : rookLbl;
            uint32_t periphVal    = 0u;
            if (canGazeGate) {
                uint32_t pGx  = allocId(); out.emit4(65, ptrPushFloat, pGx,  pushVar, cGazeM[0]);
                uint32_t pGy  = allocId(); out.emit4(65, ptrPushFloat, pGy,  pushVar, cGazeM[1]);
                uint32_t pGr2 = allocId(); out.emit4(65, ptrPushFloat, pGr2, pushVar, cGazeM[2]);
                uint32_t pGa  = allocId(); out.emit4(65, ptrPushFloat, pGa,  pushVar, cGazeM[3]);
                uint32_t gxV  = allocId(); out.emit3(61, tFloat, gxV,  pGx);
                uint32_t gyV  = allocId(); out.emit3(61, tFloat, gyV,  pGy);
                uint32_t gr2V = allocId(); out.emit3(61, tFloat, gr2V, pGr2);
                uint32_t gaV  = allocId(); out.emit3(61, tFloat, gaV,  pGa);
                uint32_t fcV  = allocId(); out.emit3(61, tV4Float, fcV, fragCoordVar);
                uint32_t fcx  = allocId(); out.emit4(81, tFloat, fcx, fcV, 0u);
                uint32_t fcy  = allocId(); out.emit4(81, tFloat, fcy, fcV, 1u);
                uint32_t dfx  = allocId(); out.emit4(131, tFloat, dfx, fcx, gxV);
                uint32_t dfy  = allocId(); out.emit4(131, tFloat, dfy, fcy, gyV);
                uint32_t dx2s = allocId(); out.emit4(133, tFloat, dx2s, dfx, dfx);
                uint32_t dy2s = allocId(); out.emit4(133, tFloat, dy2s, dfy, dfy);
                uint32_t dSq  = allocId(); out.emit4(129, tFloat, dSq, dx2s, dy2s);
                uint32_t gOn  = allocId(); out.emit4(186, tBool, gOn, gaV, cHalf);
                uint32_t outR = allocId(); out.emit4(186, tBool, outR, dSq, gr2V);
                uint32_t skipRook = allocId(); out.emit4(167, tBool, skipRook, gOn, outR);

                out.emit2(247, gazeMergeLbl, 0u);
                out.emit3(250, skipRook, periphLbl, foveaRookLbl);

                // Outside live eye-gaze cone: 1-tap explicit Grad (-87.5% texture fetches) + full mesh suppression
                out.emit1(248, periphLbl);
                uint32_t si1 = hasSi ? allocId() : sid;
                if (hasSi) out.emit4(86, siType[sid], si1, siImg[sid], siSamp[sid]);
                uint32_t sv1 = allocId(); out.emit7(88,  tV4Float, sv1, si1, coordId, 0x4u, gradX, gradY);
                uint32_t a1  = allocId(); out.emit4(81,  tFloat,   a1,  sv1, 3u);
                uint32_t ma1 = allocId(); out.emit4(133, tFloat,   ma1, a1,  oneMinusFade);
                uint32_t fa1 = allocId(); out.emit5(169, tFloat,   fa1, isMeshCand, ma1, a1);
                periphVal    = allocId(); out.emit5(82,  tV4Float, periphVal, fa1, sv1, 3u);
                out.emit1(249, gazeMergeLbl);

                out.emit1(248, foveaRookLbl);
            }

            uint32_t siRook = hasSi ? allocId() : sid;
            if (hasSi) out.emit4(86, siType[sid], siRook, siImg[sid], siSamp[sid]);

            uint32_t accV = 0, accW = 0, sumA = 0, maxA = 0;
            for (int r = 0; r < 8; r++) {
                uint32_t ox = allocId(); out.emit4(133, tV4Float, ox, dxId, v4Kx[r]);
                uint32_t oy = allocId(); out.emit4(133, tV4Float, oy, dyId, v4Ky[r]);
                uint32_t o  = allocId(); out.emit4(129, tV4Float, o,  ox,   oy);
                uint32_t uv = allocId(); out.emit4(129, tV4Float, uv, coordId, o);
                uint32_t sv = allocId(); out.emit7(88,  tV4Float, sv, siRook, uv, 0x4u, gradX, gradY); // OpImageSampleExplicitLod Grad=0x4!
                uint32_t ai = allocId(); out.emit4(81,  tFloat,   ai, sv, 3u);
                uint32_t wt = allocId(); out.emit6(12,  tFloat,   wt, glslExt, 40u, ai, cEps);
                uint32_t term = allocId(); out.emit4(142, tV4Float, term, sv, wt);
                if (r == 0) {
                    accV = term; accW = wt; sumA = ai; maxA = ai;
                } else {
                    uint32_t nv = allocId(); out.emit4(129, tV4Float, nv, accV, term);   accV = nv;
                    uint32_t nw = allocId(); out.emit4(129, tFloat,   nw, accW, wt);     accW = nw;
                    uint32_t na = allocId(); out.emit4(129, tFloat,   na, sumA, ai);     sumA = na;
                    uint32_t nm = allocId(); out.emit6(12,  tFloat,   nm, glslExt, 40u, maxA, ai); maxA = nm;
                }
            }
            uint32_t invW    = allocId(); out.emit4(136, tFloat,   invW,    c1,   accW);
            uint32_t rgbV    = allocId(); out.emit4(142, tV4Float, rgbV,    accV, invW);
            uint32_t meanA   = allocId(); out.emit4(133, tFloat,   meanA,   sumA, c0125);
            uint32_t smaxA   = allocId(); out.emit4(133, tFloat,   smaxA,   maxA, c088);
            uint32_t structA = allocId(); out.emit6(12,  tFloat,   structA, glslExt, 40u, meanA, smaxA);
            uint32_t meshA   = allocId(); out.emit4(133, tFloat,   meshA,   structA, oneMinusFade);
            uint32_t finA    = allocId(); out.emit5(169, tFloat,   finA,    isMeshCand, meshA, structA);
            uint32_t rookVal = allocId(); out.emit5(82,  tV4Float, rookVal, finA, rgbV, 3u);

            uint32_t mergedRookVal = rookVal;
            if (canGazeGate) {
                out.emit1(249, gazeMergeLbl);
                out.emit1(248, gazeMergeLbl);
                mergedRookVal = allocId();
                out.emit6(245, tV4Float, mergedRookVal, periphVal, periphLbl, rookVal, foveaRookLbl);
            }
            out.emit1(249, ssMergeLbl);

            out.emit1(248, ssMergeLbl);
            uint32_t ssVal = allocId();
            out.emit6(245, tV4Float, ssVal, v4Zero, supLbl, mergedRookVal, gazeMergeLbl);
            out.emit1(249, contLbl);

            // Continuation block: OpPhi first (predecessor from ss arm is ssMergeLbl!), then OpSampledImage if needed
            out.emit1(248, contLbl);
            out.emit6(245, tV4Float, resId, ssVal, ssMergeLbl, fastVal, fastLbl);
            if (hasSi) {
                if (hitTarget->skipOrigSi) {
                    out.emit4(86, siType[sid], sid, siImg[sid], siSamp[sid]);
                } else {
                    uint32_t siCont = allocId();
                    out.emit4(86, siType[sid], siCont, siImg[sid], siSamp[sid]);
                    remapOldSi = sid;
                    remapNewSi = siCont;
                }
            }
        } else if (op == 245 && phiOldLbl != 0 && wi > phiAfterWi) {
            if (!out.reserve(out.len + wc)) break;
            for (uint32_t j = 0; j < wc; j++) {
                uint32_t v = words[wi + j];
                if (j >= 4 && (j & 1u) == 0 && v == phiOldLbl) v = phiNewLbl;
                out.data[out.len++] = v;
            }
        } else {
            if (!out.reserve(out.len + wc)) break;
            for (uint32_t j = 0; j < wc; j++) {
                uint32_t v = words[wi + j];
                if (j >= 1 && remapOldSi != 0 && v == remapOldSi) v = remapNewSi;
                out.data[out.len++] = v;
            }
        }
        wi += wc;
    }

    free(globals.data);
    free(loadSrc); free(siType); free(siImg); free(siSamp); free(siWi); free(isV4f);

    if (wi != wordCount || out.len < 20) {
        free(out.data);
        return nullptr;
    }
    out.data[3] = bound;
    outWordCount = out.len;
    return out.data;
}

// --- Hooked Vulkan Functions ---

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkShaderModule* pShaderModule
) {
    PFN_vkCreateShaderModule pfn = nullptr;
    bool doPatch = false;
    maybeRefreshConfigUnlocked(true);
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->CreateShaderModule;
            doPatch = (gEngineProfile == SF_ENGINE_SOURCE_DXVK9 && gTargetAlphaSs != 0);
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    if (!doPatch || !pCreateInfo || !pCreateInfo->pCode || (pCreateInfo->codeSize & 3u) != 0) {
        return pfn(device, pCreateInfo, pAllocator, pShaderModule);
    }

    size_t patchedWords = 0;
    uint32_t* patched = patchAlphaTestSpirv(pCreateInfo->pCode, pCreateInfo->codeSize / 4u, patchedWords);
    if (!patched) {
        return pfn(device, pCreateInfo, pAllocator, pShaderModule);
    }

    VkShaderModuleCreateInfo modSm = *pCreateInfo;
    modSm.pCode = patched;
    modSm.codeSize = patchedWords * sizeof(uint32_t);
    VkResult res = pfn(device, &modSm, pAllocator, pShaderModule);
    free(patched);
    if (res != VK_SUCCESS) {
        return pfn(device, pCreateInfo, pAllocator, pShaderModule);
    }

    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            d->patchedShaders++;
            if (d->patchedShaders <= 8 || (d->patchedShaders % 200) == 0) {
                logMsg("AlphaSS patched fragment shader #%llu (%zu -> %zu words)",
                       static_cast<unsigned long long>(d->patchedShaders),
                       pCreateInfo->codeSize / 4u, patchedWords);
            }
        }
    }
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateImage(
    VkDevice device, const VkImageCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkImage* pImage
) {
    DeviceSlot* d = nullptr;
    InstanceSlot* inst = nullptr;
    bool wantMsrtssImages = false;
    maybeRefreshConfigUnlocked(true);
    {
        LockGuard lk(gLock);
        d = findDeviceLocked(device);
        if (d) inst = d->inst;
        wantMsrtssImages = (gTargetMsrtss >= 2);
    }
    if (!d || !(d->active || d->isGameDev) || !pCreateInfo || !pImage) {
        return d ? d->CreateImage(device, pCreateInfo, pAllocator, pImage) : VK_ERROR_INITIALIZATION_FAILED;
    }

    VkImageCreateInfo modCi = *pCreateInfo;
    uint8_t sampleMask = 0;
    const VkImageUsageFlags attMask = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    const bool isAtt2d = (pCreateInfo->imageType == VK_IMAGE_TYPE_2D) && ((pCreateInfo->usage & attMask) != 0);
    // Only tag VR eye-sized color/depth attachments (1300..2200) or oversized shared depth attachments
    // for MSRTSS when gTargetMsrtss >= 2; when msrtss==0, preserve hardware Adreno UBWC compression!
    const bool isDepthAtt = (pCreateInfo->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    const bool eligibleMsrtssExtent =
        (pCreateInfo->extent.width >= 1300 && pCreateInfo->extent.height >= 1000) &&
        (isDepthAtt || (pCreateInfo->extent.width <= 2200 && pCreateInfo->extent.height <= 2200));

    if (d->active && wantMsrtssImages && eligibleMsrtssExtent &&
        pCreateInfo->samples == VK_SAMPLE_COUNT_1_BIT &&
        pCreateInfo->tiling == VK_IMAGE_TILING_OPTIMAL &&
        isAtt2d &&
        (pCreateInfo->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) == 0 &&
        inst && inst->GetImgFmtProps2) {

        VkExternalMemoryHandleTypeFlagBits extType = static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
        const auto* cur = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo->pNext);
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO) {
                const auto* em = reinterpret_cast<const VkExternalMemoryImageCreateInfo*>(cur);
                if (em->handleTypes != 0) {
                    // Test the lowest set handleType bit
                    uint32_t ht = em->handleTypes & (~em->handleTypes + 1u);
                    extType = static_cast<VkExternalMemoryHandleTypeFlagBits>(ht);
                }
            }
            cur = cur->pNext;
        }

        if (extType == 0) {
            VkPhysicalDeviceImageFormatInfo2 ifi = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                nullptr,
                pCreateInfo->format,
                pCreateInfo->imageType,
                pCreateInfo->tiling,
                pCreateInfo->usage,
                pCreateInfo->flags | VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT
            };
            VkImageFormatProperties2 ifp2 = {
                VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
                nullptr,
                {}
            };
            if (inst->GetImgFmtProps2(d->physDev, &ifi, &ifp2) == VK_SUCCESS) {
                uint8_t sc = static_cast<uint8_t>(ifp2.imageFormatProperties.sampleCounts & 0x0Fu);
                if ((sc & (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT)) != 0) {
                    modCi.flags |= VK_IMAGE_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT;
                    sampleMask = sc;
                }
            }
        }
    }

    VkResult res = d->CreateImage(device, &modCi, pAllocator, pImage);
    if (res != VK_SUCCESS && sampleMask != 0) {
        // Fallback without MSRTSS flag if driver rejected an exotic pNext combination
        sampleMask = 0;
        res = d->CreateImage(device, pCreateInfo, pAllocator, pImage);
    }
    if (res == VK_SUCCESS && (sampleMask != 0 || isAtt2d)) {
        uint16_t w16 = (pCreateInfo->extent.width > 65535u) ? 65535u : static_cast<uint16_t>(pCreateInfo->extent.width);
        uint16_t h16 = (pCreateInfo->extent.height > 65535u) ? 65535u : static_cast<uint16_t>(pCreateInfo->extent.height);
        LockGuard lk(gLock);
        DeviceSlot* d2 = findDeviceLocked(device);
        if (d2) {
            putImgLocked(*d2, reinterpret_cast<uint64_t>(*pImage), sampleMask, w16, h16);
            if (sampleMask != 0) {
                d2->taggedImages++;
                if (d2->taggedImages <= 12 && pCreateInfo->extent.width >= 512) {
                    logMsg("MSRTSS tagged VkImage %p (%ux%u fmt=%d flags=0x%x samplesMask=0x%x)",
                           reinterpret_cast<void*>(*pImage), pCreateInfo->extent.width, pCreateInfo->extent.height,
                           static_cast<int>(pCreateInfo->format), modCi.flags, sampleMask);
                }
            }
        }
    }
    return res;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyImage(
    VkDevice device, VkImage image, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroyImage pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroyImage;
            if (image != VK_NULL_HANDLE) delImgLocked(*d, reinterpret_cast<uint64_t>(image));
        }
    }
    if (pfn) pfn(device, image, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateImageView(
    VkDevice device, const VkImageViewCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkImageView* pView
) {
    PFN_vkCreateImageView pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) pfn = d->CreateImageView;
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = pfn(device, pCreateInfo, pAllocator, pView);
    if (res == VK_SUCCESS && pCreateInfo && pView &&
        (pCreateInfo->viewType == VK_IMAGE_VIEW_TYPE_2D ||
         pCreateInfo->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY)) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d && (d->active || d->isGameDev)) {
            const ImgEntry* ie = getImgLocked(*d, reinterpret_cast<uint64_t>(pCreateInfo->image));
            if (ie) {
                uint32_t mip = pCreateInfo->subresourceRange.baseMipLevel;
                uint16_t vw = (mip < 16u && (ie->width >> mip) > 0u) ? static_cast<uint16_t>(ie->width >> mip) : 1u;
                uint16_t vh = (mip < 16u && (ie->height >> mip) > 0u) ? static_cast<uint16_t>(ie->height >> mip) : 1u;
                putViewLocked(*d, reinterpret_cast<uint64_t>(*pView), ie->supportedMask, pCreateInfo->format, vw, vh);
            }
        }
    }
    return res;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyImageView(
    VkDevice device, VkImageView imageView, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroyImageView pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroyImageView;
            if (imageView != VK_NULL_HANDLE) delViewLocked(*d, reinterpret_cast<uint64_t>(imageView));
        }
    }
    if (pfn) pfn(device, imageView, pAllocator);
}

static VKAPI_ATTR void VKAPI_CALL layer_FreeCommandBuffers(
    VkDevice device, VkCommandPool commandPool, uint32_t commandBufferCount, const VkCommandBuffer* pCommandBuffers
) {
    PFN_vkFreeCommandBuffers pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->FreeCommandBuffers;
            if (pCommandBuffers) {
                for (uint32_t i = 0; i < commandBufferCount; i++) delCbLocked(*d, pCommandBuffers[i]);
            }
        }
    }
    if (pfn) pfn(device, commandPool, commandBufferCount, pCommandBuffers);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_ResetCommandBuffer(VkCommandBuffer commandBuffer, VkCommandBufferResetFlags flags) {
    PFN_vkResetCommandBuffer pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->ResetCommandBuffer;
            CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, false);
            if (cbe) {
                resetCbRecordingState(*cbe);
            }
        }
    }
    return pfn ? pfn(commandBuffer, flags) : VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreatePipelineLayout(
    VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkPipelineLayout* pPipelineLayout
) {
    PFN_vkCreatePipelineLayout pfn = nullptr;
    bool extendForGaze = false;
    maybeRefreshConfigUnlocked(true);
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->CreatePipelineLayout;
            extendForGaze = d->isGameDev && (gEngineProfile == SF_ENGINE_SOURCE_DXVK9) && (gTargetAlphaSs != 0);
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    if (!extendForGaze || !pCreateInfo || !pPipelineLayout || pCreateInfo->pushConstantRangeCount > 8) {
        return pfn(device, pCreateInfo, pAllocator, pPipelineLayout);
    }

    VkPipelineLayoutCreateInfo modCi = *pCreateInfo;
    VkPushConstantRange modRanges[9] = {};
    uint32_t modCnt = pCreateInfo->pushConstantRangeCount;
    bool canCoverGaze = false;

    if (modCnt == 0 || pCreateInfo->pPushConstantRanges == nullptr) {
        modRanges[0] = {VK_SHADER_STAGE_FRAGMENT_BIT, kGazePushOffset, 16u};
        modCnt = 1u;
        canCoverGaze = true;
    } else {
        int32_t fragIdx = -1;
        for (uint32_t i = 0; i < modCnt; i++) {
            modRanges[i] = pCreateInfo->pPushConstantRanges[i];
            if ((modRanges[i].stageFlags & VK_SHADER_STAGE_FRAGMENT_BIT) != 0) {
                fragIdx = static_cast<int32_t>(i);
            }
        }
        if (fragIdx >= 0) {
            VkPushConstantRange& fr = modRanges[fragIdx];
            if (fr.offset <= kGazePushOffset && (fr.offset + fr.size) <= kGazePushOffset) {
                fr.size = (kGazePushOffset + 16u) - fr.offset;
                canCoverGaze = true;
            }
        } else {
            modRanges[modCnt++] = {VK_SHADER_STAGE_FRAGMENT_BIT, kGazePushOffset, 16u};
            canCoverGaze = true;
        }
    }

    VkShaderStageFlags overlapStages = 0;
    if (canCoverGaze) {
        for (uint32_t i = 0; i < modCnt; i++) {
            uint32_t rLo = modRanges[i].offset;
            uint32_t rHi = rLo + modRanges[i].size;
            if (rLo < (kGazePushOffset + 16u) && rHi > kGazePushOffset) {
                overlapStages |= modRanges[i].stageFlags;
            }
        }
        modCi.pushConstantRangeCount = modCnt;
        modCi.pPushConstantRanges = modRanges;
    }

    VkResult res = pfn(device, canCoverGaze ? &modCi : pCreateInfo, pAllocator, pPipelineLayout);
    if (res != VK_SUCCESS && canCoverGaze) {
        canCoverGaze = false;
        overlapStages = 0;
        res = pfn(device, pCreateInfo, pAllocator, pPipelineLayout);
    }
    if (res == VK_SUCCESS && canCoverGaze && overlapStages != 0) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            putLayoutLocked(*d, reinterpret_cast<uint64_t>(*pPipelineLayout), overlapStages);
        }
    }
    return res;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyPipelineLayout(
    VkDevice device, VkPipelineLayout pipelineLayout, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroyPipelineLayout pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroyPipelineLayout;
            if (pipelineLayout != VK_NULL_HANDLE) {
                delLayoutLocked(*d, reinterpret_cast<uint64_t>(pipelineLayout));
            }
        }
    }
    if (pfn) pfn(device, pipelineLayout, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateGraphicsPipelines(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo* pCreateInfos,
    const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines
) {
    PFN_vkCreateGraphicsPipelines pfn = nullptr;
    bool injectConserv = false;
    bool injectFsrDyn = false;
    bool doAlphaSs = false;
    maybeRefreshConfigUnlocked(true);
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->CreateGraphicsPipelines;
            injectConserv = d->conservActive;
            injectFsrDyn = d->vrsPipelineActive && (gEngineProfile == SF_ENGINE_SOURCE_DXVK9);
            doAlphaSs = (gEngineProfile == SF_ENGINE_SOURCE_DXVK9 && gTargetAlphaSs != 0);
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    if ((!injectConserv && !injectFsrDyn && !doAlphaSs) || !pCreateInfos || createInfoCount == 0) {
        return pfn(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    }

    VkResult finalRes = VK_SUCCESS;
    for (uint32_t base = 0; base < createInfoCount; base += 8) {
        uint32_t batch = (createInfoCount - base > 8) ? 8u : (createInfoCount - base);
        VkGraphicsPipelineCreateInfo modCis[8];
        VkPipelineDynamicStateCreateInfo modDyns[8];
        VkDynamicState dynArrays[8][96];
        VkPipelineShaderStageCreateInfo modStages[8][6];
        VkShaderModuleCreateInfo modInlineSm[8];
        uint32_t* allocSpv[8] = {};
        uint32_t batchPatched = 0;

        for (uint32_t i = 0; i < batch; i++) {
            const VkGraphicsPipelineCreateInfo& src = pCreateInfos[base + i];
            modCis[i] = src;

            // Handle VK_KHR_maintenance5 inline VkShaderModuleCreateInfo on fragment stages (DXVK 2.3+)!
            if (doAlphaSs && src.stageCount > 0 && src.stageCount <= 6 && src.pStages != nullptr) {
                for (uint32_t s = 0; s < src.stageCount; s++) {
                    modStages[i][s] = src.pStages[s];
                    if (src.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT && src.pStages[s].module == VK_NULL_HANDLE) {
                        const auto* smCur = reinterpret_cast<const VkBaseInStructure*>(src.pStages[s].pNext);
                        while (smCur) {
                            if (smCur->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                                const auto* origSm = reinterpret_cast<const VkShaderModuleCreateInfo*>(smCur);
                                if (origSm->pCode && (origSm->codeSize & 3u) == 0) {
                                    size_t pw = 0;
                                    uint32_t* pCode = patchAlphaTestSpirv(origSm->pCode, origSm->codeSize / 4u, pw);
                                    if (pCode) {
                                        allocSpv[i] = pCode;
                                        modInlineSm[i] = *origSm;
                                        modInlineSm[i].pNext = nullptr; // Strip unpatched ShaderModuleIdentifier so driver compiles patched SPIR-V
                                        modInlineSm[i].pCode = pCode;
                                        modInlineSm[i].codeSize = pw * sizeof(uint32_t);
                                        modStages[i][s].pNext = &modInlineSm[i];
                                        modCis[i].pStages = modStages[i];
                                        batchPatched++;
                                    }
                                }
                                break;
                            }
                            smCur = smCur->pNext;
                        }
                    }
                }
            }

            if ((!injectConserv && !injectFsrDyn) || src.pRasterizationState == nullptr) continue;

            bool hasPreRast = ((src.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) == 0);
            bool isLinkOnly = false;
            const auto* cur = reinterpret_cast<const VkBaseInStructure*>(src.pNext);
            while (cur) {
                if (cur->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) {
                    const auto* gpl = reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(cur);
                    hasPreRast = (gpl->flags & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) != 0;
                } else if (cur->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
                    const auto* lib = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(cur);
                    if (lib->libraryCount > 0 && src.stageCount == 0) isLinkOnly = true;
                }
                cur = cur->pNext;
            }
            if (!hasPreRast || isLinkOnly) continue;

            uint32_t origCnt = (src.pDynamicState != nullptr) ? src.pDynamicState->dynamicStateCount : 0u;
            if (origCnt > 90) continue;

            bool hasMode = false, hasExtra = false, hasFsrDyn = false;
            for (uint32_t k = 0; k < origCnt; k++) {
                VkDynamicState ds = src.pDynamicState->pDynamicStates[k];
                dynArrays[i][k] = ds;
                if (ds == VK_DYNAMIC_STATE_CONSERVATIVE_RASTERIZATION_MODE_EXT) hasMode = true;
                if (ds == VK_DYNAMIC_STATE_EXTRA_PRIMITIVE_OVERESTIMATION_SIZE_EXT) hasExtra = true;
                if (ds == VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR) hasFsrDyn = true;
            }
            uint32_t newCnt = origCnt;
            if (injectConserv && !hasMode)   dynArrays[i][newCnt++] = VK_DYNAMIC_STATE_CONSERVATIVE_RASTERIZATION_MODE_EXT;
            if (injectConserv && !hasExtra)  dynArrays[i][newCnt++] = VK_DYNAMIC_STATE_EXTRA_PRIMITIVE_OVERESTIMATION_SIZE_EXT;
            if (injectFsrDyn  && !hasFsrDyn) dynArrays[i][newCnt++] = VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR;

            if (newCnt != origCnt) {
                modDyns[i] = {
                    VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                    src.pDynamicState ? src.pDynamicState->pNext : nullptr,
                    src.pDynamicState ? src.pDynamicState->flags : 0,
                    newCnt,
                    dynArrays[i]
                };
                modCis[i].pDynamicState = &modDyns[i];
            }
        }

        VkResult r = pfn(device, pipelineCache, batch, modCis, pAllocator, pPipelines ? (pPipelines + base) : nullptr);
        for (uint32_t i = 0; i < 8; i++) {
            if (allocSpv[i]) free(allocSpv[i]);
        }
        if (r >= 0 && batchPatched > 0) {
            LockGuard lk(gLock);
            DeviceSlot* d = findDeviceLocked(device);
            if (d) {
                uint64_t prev = d->patchedShaders;
                d->patchedShaders += batchPatched;
                if (prev < 8 || (d->patchedShaders / 200) > (prev / 200)) {
                    logMsg("AlphaSS patched inline maintenance5 fragment shaders (total=%llu)",
                           static_cast<unsigned long long>(d->patchedShaders));
                }
            }
        }
        if (r < 0) return r;
        if (r != VK_SUCCESS) finalRes = r;
    }
    return finalRes;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_BeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo* pBeginInfo) {
    PFN_vkBeginCommandBuffer pfn = nullptr;
    PFN_vkCmdSetConservativeRasterizationModeEXT pfnConserv = nullptr;
    PFN_vkCmdSetExtraPrimitiveOverestimationSizeEXT pfnExtra = nullptr;
    PFN_vkCmdSetFragmentShadingRateKHR pfnFsr = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->BeginCommandBuffer;
            if (d->conservActive) {
                pfnConserv = d->CmdSetConservMode;
                pfnExtra = d->CmdSetConservExtra;
            }
            if (d->vrsPipelineActive && gEngineProfile == SF_ENGINE_SOURCE_DXVK9) {
                pfnFsr = d->CmdSetFragmentShadingRate;
            }
            CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
            if (cbe) {
                resetCbRecordingState(*cbe);
            }
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = pfn(commandBuffer, pBeginInfo);
    const bool isPrimary = (!pBeginInfo || (pBeginInfo->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) == 0);
    if (res == VK_SUCCESS && isPrimary) {
        if (pfnConserv && pfnExtra) {
            pfnConserv(commandBuffer, VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT);
            pfnExtra(commandBuffer, 0.0f);
        }
        if (pfnFsr) {
            VkExtent2D init1x1 = {1u, 1u};
            VkFragmentShadingRateCombinerOpKHR initOps[2] = {
                VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
                VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR
            };
            pfnFsr(commandBuffer, &init1x1, initOps);
        }
    }
    return res;
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetRasterizationSamplesEXT(
    VkCommandBuffer commandBuffer, VkSampleCountFlagBits rasterizationSamples
) {
    PFN_vkCmdSetRasterizationSamplesEXT pfn = nullptr;
    VkSampleCountFlagBits eff = rasterizationSamples;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetRasterizationSamples;
            if (d->active) {
                CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                if (cbe) {
                    cbe->appSamples = rasterizationSamples;
                    cbe->hasAppSamples = true;
                    if (cbe->inMsrtss && rasterizationSamples == VK_SAMPLE_COUNT_1_BIT) {
                        eff = cbe->activeSamples;
                    }
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, eff);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetSampleMaskEXT(
    VkCommandBuffer commandBuffer, VkSampleCountFlagBits samples, const VkSampleMask* pSampleMask
) {
    PFN_vkCmdSetSampleMaskEXT pfn = nullptr;
    VkSampleCountFlagBits effSamples = samples;
    VkSampleMask maskVal = (pSampleMask != nullptr) ? pSampleMask[0] : 0xFFFFFFFFu;
    const VkSampleMask* effPtr = pSampleMask;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetSampleMask;
            if (d->active) {
                CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                if (cbe) {
                    cbe->appMask = maskVal;
                    cbe->hasAppMask = true;
                    if (cbe->inMsrtss && samples == VK_SAMPLE_COUNT_1_BIT) {
                        effSamples = cbe->activeSamples;
                        maskVal = (maskVal & 0x1u) ? 0xFFu : 0x0u;
                        effPtr = &maskVal;
                    }
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, effSamples, effPtr);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetViewport(
    VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewport* pViewports
) {
    PFN_vkCmdSetViewport pfn = nullptr;
    PFN_vkCmdPushConstants pfnPush = nullptr;
    VkPipelineLayout pushLayout = VK_NULL_HANDLE;
    VkShaderStageFlags pushStages = 0;
    float gazePush[4] = {};
    bool doPush = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetViewport;
            if (d->isGameDev && firstViewport == 0 && viewportCount > 0 && pViewports) {
                CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                if (cbe) {
                    cbe->hasVp = true;
                    cbe->vpX = pViewports[0].x;
                    cbe->vpY = pViewports[0].y;
                    cbe->vpW = pViewports[0].width;
                    cbe->vpH = pViewports[0].height;
                    doPush = prepareGazePushLocked(*cbe, gazePush, pushLayout, pushStages, pfnPush, *d);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, firstViewport, viewportCount, pViewports);
    if (doPush && pfnPush) pfnPush(commandBuffer, pushLayout, pushStages, kGazePushOffset, 16u, gazePush);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetViewportWithCount(
    VkCommandBuffer commandBuffer, uint32_t viewportCount, const VkViewport* pViewports
) {
    PFN_vkCmdSetViewportWithCount pfn = nullptr;
    PFN_vkCmdPushConstants pfnPush = nullptr;
    VkPipelineLayout pushLayout = VK_NULL_HANDLE;
    VkShaderStageFlags pushStages = 0;
    float gazePush[4] = {};
    bool doPush = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetViewportWithCount;
            if (d->isGameDev && viewportCount > 0 && pViewports) {
                CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                if (cbe) {
                    cbe->hasVp = true;
                    cbe->vpX = pViewports[0].x;
                    cbe->vpY = pViewports[0].y;
                    cbe->vpW = pViewports[0].width;
                    cbe->vpH = pViewports[0].height;
                    doPush = prepareGazePushLocked(*cbe, gazePush, pushLayout, pushStages, pfnPush, *d);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, viewportCount, pViewports);
    if (doPush && pfnPush) pfnPush(commandBuffer, pushLayout, pushStages, kGazePushOffset, 16u, gazePush);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdPushConstants(
    VkCommandBuffer commandBuffer, VkPipelineLayout layout, VkShaderStageFlags stageFlags,
    uint32_t offset, uint32_t size, const void* pValues
) {
    PFN_vkCmdPushConstants pfn = nullptr;
    VkPipelineLayout pushLayout = VK_NULL_HANDLE;
    VkShaderStageFlags pushStages = 0;
    float gazePush[4] = {};
    bool doPush = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdPushConstants;
            if (d->isGameDev && layout != VK_NULL_HANDLE) {
                CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                if (cbe) {
                    if (cbe->curLayout != layout) {
                        cbe->curLayout = layout;
                        cbe->curGazeStages = getLayoutStagesLocked(*d, reinterpret_cast<uint64_t>(layout));
                    }
                    if (offset < (kGazePushOffset + 16u) && (offset + size) > kGazePushOffset) {
                        cbe->lastPushedLayout = VK_NULL_HANDLE;
                    }
                    doPush = prepareGazePushLocked(*cbe, gazePush, pushLayout, pushStages, pfn, *d);
                }
            }
        }
    }
    if (pfn) {
        pfn(commandBuffer, layout, stageFlags, offset, size, pValues);
        if (doPush) pfn(commandBuffer, pushLayout, pushStages, kGazePushOffset, 16u, gazePush);
    }
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBindDescriptorSets(
    VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout,
    uint32_t firstSet, uint32_t descriptorSetCount, const VkDescriptorSet* pDescriptorSets,
    uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets
) {
    PFN_vkCmdBindDescriptorSets pfn = nullptr;
    PFN_vkCmdPushConstants pfnPush = nullptr;
    VkPipelineLayout pushLayout = VK_NULL_HANDLE;
    VkShaderStageFlags pushStages = 0;
    float gazePush[4] = {};
    bool doPush = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdBindDescriptorSets;
            if (d->isGameDev && pipelineBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS && layout != VK_NULL_HANDLE) {
                CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                if (cbe) {
                    if (cbe->curLayout != layout) {
                        cbe->curLayout = layout;
                        cbe->curGazeStages = getLayoutStagesLocked(*d, reinterpret_cast<uint64_t>(layout));
                    }
                    doPush = prepareGazePushLocked(*cbe, gazePush, pushLayout, pushStages, pfnPush, *d);
                }
            }
        }
    }
    if (pfn) {
        pfn(commandBuffer, pipelineBindPoint, layout, firstSet, descriptorSetCount,
            pDescriptorSets, dynamicOffsetCount, pDynamicOffsets);
    }
    if (doPush && pfnPush) pfnPush(commandBuffer, pushLayout, pushStages, kGazePushOffset, 16u, gazePush);
}

static constexpr VkExtent2D kWaterVrs2x2 = {2u, 2u};
static constexpr VkExtent2D kDefaultVrs1x1 = {1u, 1u};
static constexpr VkFragmentShadingRateCombinerOpKHR kKeepCombinerOps[2] = {
    VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
    VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR
};

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetFragmentShadingRateKHR(
    VkCommandBuffer commandBuffer, const VkExtent2D* pFragmentSize,
    const VkFragmentShadingRateCombinerOpKHR combinerOps[2]
) {
    PFN_vkCmdSetFragmentShadingRateKHR pfn = nullptr;
    bool overrideWater2x2 = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetFragmentShadingRate;
            if (d->isGameDev && pFragmentSize && combinerOps) {
                CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                if (cbe) {
                    cbe->hasAppFragRate = true;
                    cbe->appFragSize = *pFragmentSize;
                    cbe->appCombinerOps[0] = combinerOps[0];
                    cbe->appCombinerOps[1] = combinerOps[1];
                    if (cbe->inAuxWaterVrs) {
                        overrideWater2x2 = true;
                    }
                }
            }
        }
    }
    if (!pfn) return;
    if (overrideWater2x2) {
        pfn(commandBuffer, &kWaterVrs2x2, kKeepCombinerOps);
    } else {
        pfn(commandBuffer, pFragmentSize, combinerOps);
    }
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBeginRendering(
    VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo
) {
    PFN_vkCmdBeginRendering pfnBegin = nullptr;
    PFN_vkCmdPushConstants pfnPush = nullptr;
    VkPipelineLayout pushLayout = VK_NULL_HANDLE;
    VkShaderStageFlags pushStages = 0;
    float gazePush[4] = {};
    bool doGazePush = false;
    PFN_vkCmdSetRasterizationSamplesEXT pfnSamples = nullptr;
    PFN_vkCmdSetSampleMaskEXT pfnMask = nullptr;
    PFN_vkCmdSetConservativeRasterizationModeEXT pfnConserv = nullptr;
    PFN_vkCmdSetExtraPrimitiveOverestimationSizeEXT pfnExtra = nullptr;
    PFN_vkCmdSetFragmentShadingRateKHR pfnFsr = nullptr;
    VkSampleCountFlagBits chosenSamples = VK_SAMPLE_COUNT_1_BIT;
    VkSampleMask chosenMask = 0xFFu;
    bool upgrade = false;
    bool enableConservThisPass = false;
    bool enableWaterVrs2x2 = false;

    if (pRenderingInfo) {
        maybeRefreshConfigUnlocked(false);
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfnBegin = d->CmdBeginRendering;
            pfnSamples = d->CmdSetRasterizationSamples;
            pfnMask = d->CmdSetSampleMask;
            if (d->conservActive) {
                pfnConserv = d->CmdSetConservMode;
                pfnExtra = d->CmdSetConservExtra;
            }
            if (d->vrsPipelineActive) {
                pfnFsr = d->CmdSetFragmentShadingRate;
            }

            // Match ONLY real 3D VR eye color-writing passes (skips 1280x720 desktop mirror, skips
            // >2200px _rt_VRSharedSky on Right Eye so nextEyeToggle never flips 3x/frame, and skips
            // r_fastzreject Z-prepasses where colAtt.storeOp == VK_ATTACHMENT_STORE_OP_NONE!)
            bool isVr3dColorPass =
                pRenderingInfo->colorAttachmentCount == 1 &&
                pRenderingInfo->pColorAttachments != nullptr &&
                pRenderingInfo->pColorAttachments[0].imageView != VK_NULL_HANDLE &&
                pRenderingInfo->pColorAttachments[0].resolveMode == VK_RESOLVE_MODE_NONE &&
                pRenderingInfo->pColorAttachments[0].storeOp == VK_ATTACHMENT_STORE_OP_STORE &&
                pRenderingInfo->pDepthAttachment != nullptr &&
                pRenderingInfo->pDepthAttachment->imageView != VK_NULL_HANDLE &&
                pRenderingInfo->pDepthAttachment->resolveMode == VK_RESOLVE_MODE_NONE &&
                pRenderingInfo->renderArea.extent.width >= 1300 &&
                pRenderingInfo->renderArea.extent.width <= 2200 &&
                pRenderingInfo->renderArea.extent.height >= 1000 &&
                pRenderingInfo->renderArea.extent.height <= 2200;

            const ViewEntry* cv = (pRenderingInfo->colorAttachmentCount == 1 &&
                                   pRenderingInfo->pColorAttachments != nullptr &&
                                   pRenderingInfo->pColorAttachments[0].imageView != VK_NULL_HANDLE)
                ? getViewLocked(*d, reinterpret_cast<uint64_t>(pRenderingInfo->pColorAttachments[0].imageView))
                : nullptr;
            const ViewEntry* dv = (pRenderingInfo->pDepthAttachment != nullptr &&
                                   pRenderingInfo->pDepthAttachment->imageView != VK_NULL_HANDLE)
                ? getViewLocked(*d, reinterpret_cast<uint64_t>(pRenderingInfo->pDepthAttachment->imageView))
                : nullptr;

            // Offscreen 1024x1024 Source water refraction/reflection RT passes (un-foveated by HL2VR):
            // apply 2x2 pipeline fragment shading rate (-75% fragment invocations) while keeping 1024^2 coverage/depth.
            bool isAuxWaterPass =
                d->isGameDev &&
                gEngineProfile == SF_ENGINE_SOURCE_DXVK9 &&
                gTargetWaterVrs != 0 &&
                d->vrsPipelineActive &&
                pfnFsr != nullptr &&
                pRenderingInfo->colorAttachmentCount == 1 &&
                pRenderingInfo->pColorAttachments != nullptr &&
                pRenderingInfo->pColorAttachments[0].imageView != VK_NULL_HANDLE &&
                pRenderingInfo->pColorAttachments[0].resolveMode == VK_RESOLVE_MODE_NONE &&
                pRenderingInfo->pColorAttachments[0].storeOp == VK_ATTACHMENT_STORE_OP_STORE &&
                pRenderingInfo->pDepthAttachment != nullptr &&
                pRenderingInfo->pDepthAttachment->imageView != VK_NULL_HANDLE &&
                pRenderingInfo->pDepthAttachment->resolveMode == VK_RESOLVE_MODE_NONE &&
                pRenderingInfo->renderArea.extent.width == 1024 &&
                pRenderingInfo->renderArea.extent.height == 1024 &&
                !hasVrsAttachmentInChain(pRenderingInfo->pNext) &&
                cv != nullptr &&
                (cv->format == VK_FORMAT_R8G8B8A8_UNORM || cv->format == VK_FORMAT_B8G8R8A8_UNORM ||
                 cv->format == VK_FORMAT_R8G8B8A8_SRGB || cv->format == VK_FORMAT_B8G8R8A8_SRGB);

            if (d->isGameDev && gEngineProfile == SF_ENGINE_SOURCE_DXVK9) {
                CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                if (cbe) {
                    cbe->inRendering = true;
                    cbe->inVr3dPass = isVr3dColorPass;
                    cbe->inAuxWaterVrs = isAuxWaterPass;
                    cbe->hasPassGazeSnap = false;
                    cbe->lastPushedLayout = VK_NULL_HANDLE;
                    if (isVr3dColorPass) {
                        cbe->renderX = pRenderingInfo->renderArea.offset.x;
                        cbe->renderY = pRenderingInfo->renderArea.offset.y;
                        cbe->renderW = pRenderingInfo->renderArea.extent.width;
                        cbe->renderH = pRenderingInfo->renderArea.extent.height;
                        if (cbe->renderW < (cbe->renderH * 3u) / 2u) {
                            cbe->passEyeIdx = d->nextEyeToggle & 1u;
                            d->nextEyeToggle ^= 1u;
                        }
                        if (gTargetAlphaGaze != 0) {
                            snapshotPassGazeLocked(*cbe);
                        }
                    }
                    if (isAuxWaterPass) {
                        enableWaterVrs2x2 = true;
                        d->waterVrsPasses++;
                        if (d->waterVrsPasses <= 6) {
                            logMsg("WaterRT 2x2 VRS active on 1024x1024 pass #%llu",
                                   static_cast<unsigned long long>(d->waterVrsPasses));
                        }
                    }
                    doGazePush = prepareGazePushLocked(*cbe, gazePush, pushLayout, pushStages, pfnPush, *d);
                }
            }

            if (d->conservActive && gTargetConserv != 0 && isVr3dColorPass) {
                enableConservThisPass = true;
                CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                if (cbe) cbe->inConserv = true;
                d->conservPasses++;
                if (d->conservPasses <= 6) {
                    logMsg("ConservRaster OVERESTIMATE active on VR 3D pass #%llu (%ux%u)",
                           static_cast<unsigned long long>(d->conservPasses),
                           pRenderingInfo->renderArea.extent.width,
                           pRenderingInfo->renderArea.extent.height);
                }
            }

            if (d->active && gTargetMsrtss >= 2 && isVr3dColorPass &&
                !hasVrsAttachmentInChain(pRenderingInfo->pNext)) {

                bool stenOk = true;
                // Mask to 0x7 (1x, 2x, 4x) matching Adreno 750 framebufferColorSampleCounts
                uint8_t commonMask = (cv && dv) ? ((cv->supportedMask & dv->supportedMask) & 0x7u) : 0;
                if (pRenderingInfo->pStencilAttachment && pRenderingInfo->pStencilAttachment->imageView != VK_NULL_HANDLE) {
                    if (pRenderingInfo->pStencilAttachment->resolveMode != VK_RESOLVE_MODE_NONE) {
                        stenOk = false;
                    } else {
                        const ViewEntry* sv = getViewLocked(*d, reinterpret_cast<uint64_t>(pRenderingInfo->pStencilAttachment->imageView));
                        commonMask &= (sv ? sv->supportedMask : 0);
                    }
                }
                VkSampleCountFlagBits req = static_cast<VkSampleCountFlagBits>(gTargetMsrtss);
                if (stenOk && (commonMask & req) != 0) {
                    chosenSamples = req;
                    upgrade = true;
                    CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, true);
                    if (cbe) {
                        cbe->inMsrtss = true;
                        cbe->activeSamples = chosenSamples;
                        chosenMask = (!cbe->hasAppMask || (cbe->appMask & 0x1u)) ? 0x0Fu : 0x0u;
                    }
                    d->upgradedPasses++;
                    if (d->upgradedPasses <= 10) {
                        logMsg("MSRTSS upgraded VR 3D pass #%llu -> %dx (%ux%u colFmt=%d depFmt=%d loadOp=%d/%d storeOp=%d/%d)",
                               static_cast<unsigned long long>(d->upgradedPasses),
                               static_cast<int>(chosenSamples),
                               pRenderingInfo->renderArea.extent.width,
                               pRenderingInfo->renderArea.extent.height,
                               static_cast<int>(cv->format), static_cast<int>(dv->format),
                               static_cast<int>(pRenderingInfo->pColorAttachments[0].loadOp),
                               static_cast<int>(pRenderingInfo->pDepthAttachment->loadOp),
                               static_cast<int>(pRenderingInfo->pColorAttachments[0].storeOp),
                               static_cast<int>(pRenderingInfo->pDepthAttachment->storeOp));
                    }
                }
            }
        }
    }

    if (!pfnBegin) return;
    if (!upgrade) {
        pfnBegin(commandBuffer, pRenderingInfo);
        if (doGazePush && pfnPush) {
            pfnPush(commandBuffer, pushLayout, pushStages, kGazePushOffset, 16u, gazePush);
        }
        if (enableWaterVrs2x2 && pfnFsr) {
            pfnFsr(commandBuffer, &kWaterVrs2x2, kKeepCombinerOps);
        }
        if (pfnConserv && pfnExtra) {
            pfnConserv(commandBuffer, enableConservThisPass
                                          ? VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT
                                          : VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT);
            pfnExtra(commandBuffer, 0.0f);
        }
        return;
    }

    VkMultisampledRenderToSingleSampledInfoEXT msInfo = {
        VK_STRUCTURE_TYPE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT,
        pRenderingInfo->pNext,
        VK_TRUE,
        chosenSamples
    };
    VkRenderingAttachmentInfo colAtt = pRenderingInfo->pColorAttachments[0];
    colAtt.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;

    VkRenderingAttachmentInfo depAtt = *pRenderingInfo->pDepthAttachment;
    depAtt.resolveMode = (depAtt.storeOp == VK_ATTACHMENT_STORE_OP_STORE)
                             ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT
                             : VK_RESOLVE_MODE_NONE;

    VkRenderingAttachmentInfo stenAtt = {};
    const VkRenderingAttachmentInfo* pSten = nullptr;
    if (pRenderingInfo->pStencilAttachment && pRenderingInfo->pStencilAttachment->imageView != VK_NULL_HANDLE) {
        stenAtt = *pRenderingInfo->pStencilAttachment;
        stenAtt.resolveMode = (stenAtt.storeOp == VK_ATTACHMENT_STORE_OP_STORE)
                                  ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT
                                  : VK_RESOLVE_MODE_NONE;
        pSten = &stenAtt;
    }

    VkRenderingInfo modRi = *pRenderingInfo;
    modRi.pNext = &msInfo;
    modRi.pColorAttachments = &colAtt;
    modRi.pDepthAttachment = &depAtt;
    modRi.pStencilAttachment = pSten;

    pfnBegin(commandBuffer, &modRi);
    if (doGazePush && pfnPush) {
        pfnPush(commandBuffer, pushLayout, pushStages, kGazePushOffset, 16u, gazePush);
    }
    if (pfnSamples) pfnSamples(commandBuffer, chosenSamples);
    if (pfnMask)    pfnMask(commandBuffer, chosenSamples, &chosenMask);
    if (pfnConserv && pfnExtra) {
        pfnConserv(commandBuffer, enableConservThisPass
                                      ? VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT
                                      : VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT);
        pfnExtra(commandBuffer, 0.0f);
    }
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdEndRendering(VkCommandBuffer commandBuffer) {
    PFN_vkCmdEndRendering pfnEnd = nullptr;
    PFN_vkCmdSetRasterizationSamplesEXT pfnSamples = nullptr;
    PFN_vkCmdSetSampleMaskEXT pfnMask = nullptr;
    PFN_vkCmdSetConservativeRasterizationModeEXT pfnConserv = nullptr;
    PFN_vkCmdSetFragmentShadingRateKHR pfnFsr = nullptr;
    bool restoreMs = false;
    bool restoreConserv = false;
    bool restoreWaterVrs = false;
    VkSampleCountFlagBits appSamples = VK_SAMPLE_COUNT_1_BIT;
    VkSampleMask appMask = 0x1u;
    VkExtent2D restoreFragSize = kDefaultVrs1x1;
    const VkFragmentShadingRateCombinerOpKHR defaultAttOp =
        gSceneVrsEnabled
            ? VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR
            : VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;
    VkFragmentShadingRateCombinerOpKHR restoreCombinerOps[2] = {
        VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
        defaultAttOp
    };
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfnEnd = d->CmdEndRendering;
            pfnSamples = d->CmdSetRasterizationSamples;
            pfnMask = d->CmdSetSampleMask;
            pfnConserv = d->CmdSetConservMode;
            pfnFsr = d->CmdSetFragmentShadingRate;
            CbEntry* cbe = getOrCreateCbLocked(*d, commandBuffer, false);
            if (cbe) {
                cbe->inRendering = false;
                cbe->inVr3dPass = false;
                cbe->hasPassGazeSnap = false;
                if (cbe->inMsrtss) {
                    cbe->inMsrtss = false;
                    restoreMs = true;
                    appSamples = cbe->hasAppSamples ? cbe->appSamples : VK_SAMPLE_COUNT_1_BIT;
                    appMask = cbe->hasAppMask ? cbe->appMask : 0x1u;
                }
                if (cbe->inConserv) {
                    cbe->inConserv = false;
                    restoreConserv = true;
                }
                if (cbe->inAuxWaterVrs) {
                    cbe->inAuxWaterVrs = false;
                    restoreWaterVrs = true;
                    if (cbe->hasAppFragRate) {
                        restoreFragSize = cbe->appFragSize;
                        restoreCombinerOps[0] = cbe->appCombinerOps[0];
                        restoreCombinerOps[1] = cbe->appCombinerOps[1];
                    }
                }
            }
        }
    }
    if (pfnEnd) pfnEnd(commandBuffer);
    if (restoreMs) {
        if (pfnSamples) pfnSamples(commandBuffer, appSamples);
        if (pfnMask)    pfnMask(commandBuffer, appSamples, &appMask);
    }
    if (restoreConserv && pfnConserv) {
        pfnConserv(commandBuffer, VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT);
    }
    if (restoreWaterVrs && pfnFsr) {
        pfnFsr(commandBuffer, &restoreFragSize, restoreCombinerOps);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(
    const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkInstance* pInstance
) {
    if (!pCreateInfo || !pInstance) return VK_ERROR_INITIALIZATION_FAILED;
    auto* chainInfo = reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(pCreateInfo->pNext));
    while (chainInfo && !(chainInfo->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && chainInfo->function == VK_LAYER_LINK_INFO)) {
        chainInfo = reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(chainInfo->pNext));
    }
    if (!chainInfo || !chainInfo->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr nextGipa = chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chainInfo->u.pLayerInfo = chainInfo->u.pLayerInfo->pNext;

    auto pfnCreate = reinterpret_cast<PFN_vkCreateInstance>(nextGipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!pfnCreate) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = pfnCreate(pCreateInfo, pAllocator, pInstance);
    if (res != VK_SUCCESS) return res;

    maybeRefreshConfigUnlocked(true);
    LockGuard lk(gLock);
    void* k = dispatchKey(*pInstance);
    for (uint32_t i = 0; i < kMaxInstances; i++) {
        if (gInstances[i].key == nullptr || gInstances[i].key == k) {
            gInstances[i].key = k;
            gInstances[i].instance = *pInstance;
            gInstances[i].gipa = nextGipa;
            gInstances[i].DestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(nextGipa(*pInstance, "vkDestroyInstance"));
            gInstances[i].EnumDevExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(nextGipa(*pInstance, "vkEnumerateDeviceExtensionProperties"));
            gInstances[i].GetImgFmtProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(nextGipa(*pInstance, "vkGetPhysicalDeviceImageFormatProperties2"));
            if (!gInstances[i].GetImgFmtProps2) {
                gInstances[i].GetImgFmtProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(nextGipa(*pInstance, "vkGetPhysicalDeviceImageFormatProperties2KHR"));
            }
            break;
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyInstance pfn = nullptr;
    {
        LockGuard lk(gLock);
        InstanceSlot* s = findInstanceLocked(instance);
        if (s) {
            pfn = s->DestroyInstance;
            *s = InstanceSlot{};
        }
    }
    if (pfn) pfn(instance, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkDevice* pDevice
) {
    if (!pCreateInfo || !pDevice) return VK_ERROR_INITIALIZATION_FAILED;
    auto* chainInfo = reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(pCreateInfo->pNext));
    while (chainInfo && !(chainInfo->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && chainInfo->function == VK_LAYER_LINK_INFO)) {
        chainInfo = reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(chainInfo->pNext));
    }
    if (!chainInfo || !chainInfo->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr nextGipa = chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr   nextGdpa = chainInfo->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chainInfo->u.pLayerInfo = chainInfo->u.pLayerInfo->pNext;

    InstanceSlot* inst = nullptr;
    maybeRefreshConfigUnlocked(true);
    {
        LockGuard lk(gLock);
        inst = findInstanceLocked(physicalDevice);
    }
    PFN_vkCreateDevice pfnCreate = reinterpret_cast<PFN_vkCreateDevice>(
        nextGipa(inst ? inst->instance : VK_NULL_HANDLE, "vkCreateDevice"));
    if (!pfnCreate) return VK_ERROR_INITIALIZATION_FAILED;

    // Activate MSRTSS injection ONLY on devices enabling VK_EXT_extended_dynamic_state3 (DXVK / VKD3D-Proton),
    // leaving SteamVR compositor / auxiliary Vulkan devices completely untouched!
    bool appHasEds3 = false;
    bool appHasMsrtssExt = false;
    bool appHasDsResolve = false;
    bool appHasCrp2 = false;
    bool appHasConservExt = false;
    bool appHasFsrExt = false;
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++) {
        const char* ext = pCreateInfo->ppEnabledExtensionNames[i];
        if (!ext) continue;
        if (strcmp(ext, "VK_EXT_extended_dynamic_state3") == 0)                   appHasEds3 = true;
        else if (strcmp(ext, "VK_EXT_multisampled_render_to_single_sampled") == 0) appHasMsrtssExt = true;
        else if (strcmp(ext, "VK_KHR_depth_stencil_resolve") == 0)                 appHasDsResolve = true;
        else if (strcmp(ext, "VK_KHR_create_renderpass2") == 0)                    appHasCrp2 = true;
        else if (strcmp(ext, "VK_EXT_conservative_rasterization") == 0)            appHasConservExt = true;
        else if (strcmp(ext, "VK_KHR_fragment_shading_rate") == 0)                 appHasFsrExt = true;
    }
    bool appHasFsrPipeline = false;
    if (appHasFsrExt) {
        const auto* cur = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo->pNext);
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR) {
                const auto* fsrFeat = reinterpret_cast<const VkPhysicalDeviceFragmentShadingRateFeaturesKHR*>(cur);
                if (fsrFeat->pipelineFragmentShadingRate == VK_TRUE) {
                    appHasFsrPipeline = true;
                }
                break;
            }
            cur = cur->pNext;
        }
    }

    bool driverHasMsrtss = false;
    bool driverHasConserv = false;
    if (appHasEds3 && inst && inst->EnumDevExts) {
        uint32_t cnt = 0;
        if (inst->EnumDevExts(physicalDevice, nullptr, &cnt, nullptr) == VK_SUCCESS && cnt > 0 && cnt < 1024) {
            VkExtensionProperties props[512];
            uint32_t queryCnt = cnt > 512 ? 512 : cnt;
            inst->EnumDevExts(physicalDevice, nullptr, &queryCnt, props);
            for (uint32_t i = 0; i < queryCnt; i++) {
                if (strcmp(props[i].extensionName, "VK_EXT_multisampled_render_to_single_sampled") == 0) {
                    driverHasMsrtss = true;
                } else if (strcmp(props[i].extensionName, "VK_EXT_conservative_rasterization") == 0) {
                    driverHasConserv = true;
                }
            }
        }
    }

    bool wantMsrtss = appHasEds3 && driverHasMsrtss;
    bool wantConserv = appHasEds3 && driverHasConserv;
    const char* extList[256] = {};
    VkDeviceCreateInfo modDci = *pCreateInfo;
    VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT msFeat = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_FEATURES_EXT,
        nullptr,
        VK_TRUE
    };

    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT* mutEds3 = nullptr;
    VkBool32 savedConservMode = VK_FALSE;
    VkBool32 savedConservExtra = VK_FALSE;

    if ((wantMsrtss || wantConserv) && pCreateInfo->enabledExtensionCount < 248) {
        uint32_t nExt = pCreateInfo->enabledExtensionCount;
        for (uint32_t i = 0; i < nExt; i++) extList[i] = pCreateInfo->ppEnabledExtensionNames[i];
        if (wantMsrtss) {
            if (!appHasCrp2)      extList[nExt++] = "VK_KHR_create_renderpass2";
            if (!appHasDsResolve) extList[nExt++] = "VK_KHR_depth_stencil_resolve";
            if (!appHasMsrtssExt) extList[nExt++] = "VK_EXT_multisampled_render_to_single_sampled";
        }
        if (wantConserv && !appHasConservExt) {
            extList[nExt++] = "VK_EXT_conservative_rasterization";
        }
        modDci.enabledExtensionCount = nExt;
        modDci.ppEnabledExtensionNames = extList;

        bool alreadyInChain = false;
        auto* cur = reinterpret_cast<VkBaseOutStructure*>(const_cast<void*>(pCreateInfo->pNext));
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_FEATURES_EXT) {
                alreadyInChain = true;
            } else if (wantConserv && cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT) {
                mutEds3 = reinterpret_cast<VkPhysicalDeviceExtendedDynamicState3FeaturesEXT*>(cur);
                savedConservMode = mutEds3->extendedDynamicState3ConservativeRasterizationMode;
                savedConservExtra = mutEds3->extendedDynamicState3ExtraPrimitiveOverestimationSize;
                mutEds3->extendedDynamicState3ConservativeRasterizationMode = VK_TRUE;
                mutEds3->extendedDynamicState3ExtraPrimitiveOverestimationSize = VK_TRUE;
            }
            cur = cur->pNext;
        }
        if (wantMsrtss && !alreadyInChain) {
            msFeat.pNext = const_cast<void*>(modDci.pNext);
            modDci.pNext = &msFeat;
        }
    } else {
        wantMsrtss = false;
        wantConserv = false;
    }

    VkResult res = pfnCreate(physicalDevice, (wantMsrtss || wantConserv) ? &modDci : pCreateInfo, pAllocator, pDevice);
    if (mutEds3) {
        mutEds3->extendedDynamicState3ConservativeRasterizationMode = savedConservMode;
        mutEds3->extendedDynamicState3ExtraPrimitiveOverestimationSize = savedConservExtra;
    }
    if (res != VK_SUCCESS && (wantMsrtss || wantConserv)) {
        wantMsrtss = false;
        wantConserv = false;
        res = pfnCreate(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }
    if (res != VK_SUCCESS) return res;

    LockGuard lk(gLock);
    void* k = dispatchKey(*pDevice);
    for (uint32_t i = 0; i < kMaxDevices; i++) {
        if (gDevices[i].key == nullptr || gDevices[i].key == k) {
            DeviceSlot& d = gDevices[i];
            memset(&d, 0, sizeof(d));
            d.key = k;
            d.device = *pDevice;
            d.physDev = physicalDevice;
            d.inst = inst;
            d.isGameDev = appHasEds3;
            d.active = wantMsrtss;
            d.conservActive = wantConserv;
            d.vrsPipelineActive = appHasEds3 && appHasFsrPipeline;
            d.gdpa = nextGdpa;
            d.DestroyDevice              = reinterpret_cast<PFN_vkDestroyDevice>(nextGdpa(*pDevice, "vkDestroyDevice"));
            d.CreateShaderModule         = reinterpret_cast<PFN_vkCreateShaderModule>(nextGdpa(*pDevice, "vkCreateShaderModule"));
            d.CreatePipelineLayout       = reinterpret_cast<PFN_vkCreatePipelineLayout>(nextGdpa(*pDevice, "vkCreatePipelineLayout"));
            d.DestroyPipelineLayout      = reinterpret_cast<PFN_vkDestroyPipelineLayout>(nextGdpa(*pDevice, "vkDestroyPipelineLayout"));
            d.CreateGraphicsPipelines    = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(nextGdpa(*pDevice, "vkCreateGraphicsPipelines"));
            d.CreateImage                = reinterpret_cast<PFN_vkCreateImage>(nextGdpa(*pDevice, "vkCreateImage"));
            d.DestroyImage               = reinterpret_cast<PFN_vkDestroyImage>(nextGdpa(*pDevice, "vkDestroyImage"));
            d.CreateImageView            = reinterpret_cast<PFN_vkCreateImageView>(nextGdpa(*pDevice, "vkCreateImageView"));
            d.DestroyImageView           = reinterpret_cast<PFN_vkDestroyImageView>(nextGdpa(*pDevice, "vkDestroyImageView"));
            d.FreeCommandBuffers         = reinterpret_cast<PFN_vkFreeCommandBuffers>(nextGdpa(*pDevice, "vkFreeCommandBuffers"));
            d.ResetCommandBuffer         = reinterpret_cast<PFN_vkResetCommandBuffer>(nextGdpa(*pDevice, "vkResetCommandBuffer"));
            d.BeginCommandBuffer         = reinterpret_cast<PFN_vkBeginCommandBuffer>(nextGdpa(*pDevice, "vkBeginCommandBuffer"));
            d.CmdBeginRendering          = reinterpret_cast<PFN_vkCmdBeginRendering>(nextGdpa(*pDevice, "vkCmdBeginRendering"));
            if (!d.CmdBeginRendering) {
                d.CmdBeginRendering      = reinterpret_cast<PFN_vkCmdBeginRendering>(nextGdpa(*pDevice, "vkCmdBeginRenderingKHR"));
            }
            d.CmdEndRendering            = reinterpret_cast<PFN_vkCmdEndRendering>(nextGdpa(*pDevice, "vkCmdEndRendering"));
            if (!d.CmdEndRendering) {
                d.CmdEndRendering        = reinterpret_cast<PFN_vkCmdEndRendering>(nextGdpa(*pDevice, "vkCmdEndRenderingKHR"));
            }
            d.CmdSetViewport             = reinterpret_cast<PFN_vkCmdSetViewport>(nextGdpa(*pDevice, "vkCmdSetViewport"));
            d.CmdSetViewportWithCount    = reinterpret_cast<PFN_vkCmdSetViewportWithCount>(nextGdpa(*pDevice, "vkCmdSetViewportWithCount"));
            if (!d.CmdSetViewportWithCount) {
                d.CmdSetViewportWithCount= reinterpret_cast<PFN_vkCmdSetViewportWithCount>(nextGdpa(*pDevice, "vkCmdSetViewportWithCountEXT"));
            }
            d.CmdPushConstants           = reinterpret_cast<PFN_vkCmdPushConstants>(nextGdpa(*pDevice, "vkCmdPushConstants"));
            d.CmdBindDescriptorSets      = reinterpret_cast<PFN_vkCmdBindDescriptorSets>(nextGdpa(*pDevice, "vkCmdBindDescriptorSets"));
            d.CmdSetRasterizationSamples = reinterpret_cast<PFN_vkCmdSetRasterizationSamplesEXT>(nextGdpa(*pDevice, "vkCmdSetRasterizationSamplesEXT"));
            d.CmdSetSampleMask           = reinterpret_cast<PFN_vkCmdSetSampleMaskEXT>(nextGdpa(*pDevice, "vkCmdSetSampleMaskEXT"));
            d.CmdSetConservMode          = reinterpret_cast<PFN_vkCmdSetConservativeRasterizationModeEXT>(nextGdpa(*pDevice, "vkCmdSetConservativeRasterizationModeEXT"));
            d.CmdSetConservExtra         = reinterpret_cast<PFN_vkCmdSetExtraPrimitiveOverestimationSizeEXT>(nextGdpa(*pDevice, "vkCmdSetExtraPrimitiveOverestimationSizeEXT"));
            if (appHasFsrExt) {
                d.CmdSetFragmentShadingRate = reinterpret_cast<PFN_vkCmdSetFragmentShadingRateKHR>(nextGdpa(*pDevice, "vkCmdSetFragmentShadingRateKHR"));
            }
            if (!d.CmdBeginRendering || !d.CmdEndRendering || !d.CmdSetFragmentShadingRate) {
                d.vrsPipelineActive = false;
            }
            if (!d.CmdBeginRendering || !d.CmdEndRendering || !d.CmdSetRasterizationSamples) {
                d.active = false;
            }
            if (!d.CmdBeginRendering || !d.CmdEndRendering || !d.CreateGraphicsPipelines || !d.CmdSetConservMode || !d.CmdSetConservExtra) {
                d.conservActive = false;
            }
            if (d.active || d.conservActive) {
                logMsg("MSRTSS/Conserv Vulkan layer attached to DXVK device %p (msrtss=%dx conserv=%d)",
                       reinterpret_cast<void*>(*pDevice), gTargetMsrtss, gTargetConserv);
            }
            break;
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyDevice pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroyDevice;
            if (d->active) {
                logMsg("MSRTSS Vulkan layer detaching device %p (upgradedPasses=%llu taggedImages=%llu)",
                       reinterpret_cast<void*>(device),
                       static_cast<unsigned long long>(d->upgradedPasses),
                       static_cast<unsigned long long>(d->taggedImages));
            }
            memset(d, 0, sizeof(*d));
        }
    }
    if (pfn) pfn(device, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateInstanceLayerProperties(
    uint32_t* pPropertyCount, VkLayerProperties* pProperties
) {
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED;
    if (!pProperties) { *pPropertyCount = 1; return VK_SUCCESS; }
    if (*pPropertyCount < 1) return VK_INCOMPLETE;
    *pPropertyCount = 1;
    VkLayerProperties& lp = pProperties[0];
    memset(&lp, 0, sizeof(lp));
    strncpy(lp.layerName, "VK_LAYER_SF_vr_msrtss", sizeof(lp.layerName) - 1);
    strncpy(lp.description, "Steam Frame Adreno GMEM Tile MSRTSS Layer", sizeof(lp.description) - 1);
    lp.specVersion = VK_API_VERSION_1_3;
    lp.implementationVersion = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateInstanceExtensionProperties(
    const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* /*pProperties*/
) {
    if (pLayerName && strcmp(pLayerName, "VK_LAYER_SF_vr_msrtss") == 0) {
        if (pPropertyCount) *pPropertyCount = 0;
        return VK_SUCCESS;
    }
    return VK_ERROR_LAYER_NOT_PRESENT;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateDeviceLayerProperties(
    VkPhysicalDevice /*physicalDevice*/, uint32_t* pPropertyCount, VkLayerProperties* pProperties
) {
    return layer_EnumerateInstanceLayerProperties(pPropertyCount, pProperties);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice, const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* pProperties
) {
    if (pLayerName && strcmp(pLayerName, "VK_LAYER_SF_vr_msrtss") == 0) {
        if (pPropertyCount) *pPropertyCount = 0;
        return VK_SUCCESS;
    }
    InstanceSlot* inst = nullptr;
    {
        LockGuard lk(gLock);
        inst = findInstanceLocked(physicalDevice);
    }
    if (inst && inst->EnumDevExts) {
        return inst->EnumDevExts(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }
    return VK_ERROR_LAYER_NOT_PRESENT;
}

} // namespace

extern "C" {

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sf_msrtss_GetDeviceProcAddr(VkDevice device, const char* pName);

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sf_msrtss_GetInstanceProcAddr(VkInstance instance, const char* pName);

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sf_msrtss_GetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!pName) return nullptr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)            return reinterpret_cast<PFN_vkVoidFunction>(&sf_msrtss_GetDeviceProcAddr);
    if (strcmp(pName, "vkDestroyDevice") == 0)                return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyDevice);
    if (strcmp(pName, "vkCreateShaderModule") == 0)           return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateShaderModule);
    if (strcmp(pName, "vkCreatePipelineLayout") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreatePipelineLayout);
    if (strcmp(pName, "vkDestroyPipelineLayout") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyPipelineLayout);
    if (strcmp(pName, "vkCreateGraphicsPipelines") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateGraphicsPipelines);
    if (strcmp(pName, "vkCreateImage") == 0)                  return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateImage);
    if (strcmp(pName, "vkDestroyImage") == 0)                 return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyImage);
    if (strcmp(pName, "vkCreateImageView") == 0)              return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateImageView);
    if (strcmp(pName, "vkDestroyImageView") == 0)             return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyImageView);
    if (strcmp(pName, "vkFreeCommandBuffers") == 0)           return reinterpret_cast<PFN_vkFreeCommandBuffers>(&layer_FreeCommandBuffers) ? reinterpret_cast<PFN_vkVoidFunction>(&layer_FreeCommandBuffers) : nullptr;
    if (strcmp(pName, "vkResetCommandBuffer") == 0)           return reinterpret_cast<PFN_vkVoidFunction>(&layer_ResetCommandBuffer);
    if (strcmp(pName, "vkBeginCommandBuffer") == 0)           return reinterpret_cast<PFN_vkVoidFunction>(&layer_BeginCommandBuffer);
    if (strcmp(pName, "vkCmdBeginRendering") == 0 ||
        strcmp(pName, "vkCmdBeginRenderingKHR") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBeginRendering);
    if (strcmp(pName, "vkCmdEndRendering") == 0 ||
        strcmp(pName, "vkCmdEndRenderingKHR") == 0)           return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdEndRendering);
    if (strcmp(pName, "vkCmdSetViewport") == 0)               return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetViewport);
    if (strcmp(pName, "vkCmdSetViewportWithCount") == 0 ||
        strcmp(pName, "vkCmdSetViewportWithCountEXT") == 0)   return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetViewportWithCount);
    if (strcmp(pName, "vkCmdPushConstants") == 0)             return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdPushConstants);
    if (strcmp(pName, "vkCmdBindDescriptorSets") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBindDescriptorSets);
    if (strcmp(pName, "vkCmdSetRasterizationSamplesEXT") == 0)return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetRasterizationSamplesEXT);
    if (strcmp(pName, "vkCmdSetSampleMaskEXT") == 0)          return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetSampleMaskEXT);
    if (strcmp(pName, "vkCmdSetFragmentShadingRateKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetFragmentShadingRateKHR);

    PFN_vkGetDeviceProcAddr nextGdpa = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) nextGdpa = d->gdpa;
    }
    return nextGdpa ? nextGdpa(device, pName) : nullptr;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sf_msrtss_GetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) return nullptr;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0)                return reinterpret_cast<PFN_vkVoidFunction>(&sf_msrtss_GetInstanceProcAddr);
    if (strcmp(pName, "vkCreateInstance") == 0)                     return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateInstance);
    if (strcmp(pName, "vkDestroyInstance") == 0)                    return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyInstance);
    if (strcmp(pName, "vkCreateDevice") == 0)                       return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateDevice);
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0)   return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateInstanceLayerProperties);
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0)return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateInstanceExtensionProperties);
    if (strcmp(pName, "vkEnumerateDeviceLayerProperties") == 0)     return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateDeviceLayerProperties);
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateDeviceExtensionProperties);
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)                  return reinterpret_cast<PFN_vkVoidFunction>(&sf_msrtss_GetDeviceProcAddr);

    // Device-level intercepts queried via vkGetInstanceProcAddr
    if (strcmp(pName, "vkDestroyDevice") == 0 ||
        strcmp(pName, "vkCreateShaderModule") == 0 ||
        strcmp(pName, "vkCreatePipelineLayout") == 0 ||
        strcmp(pName, "vkDestroyPipelineLayout") == 0 ||
        strcmp(pName, "vkCreateGraphicsPipelines") == 0 ||
        strcmp(pName, "vkCreateImage") == 0 ||
        strcmp(pName, "vkDestroyImage") == 0 ||
        strcmp(pName, "vkCreateImageView") == 0 ||
        strcmp(pName, "vkDestroyImageView") == 0 ||
        strcmp(pName, "vkFreeCommandBuffers") == 0 ||
        strcmp(pName, "vkResetCommandBuffer") == 0 ||
        strcmp(pName, "vkBeginCommandBuffer") == 0 ||
        strcmp(pName, "vkCmdBeginRendering") == 0 ||
        strcmp(pName, "vkCmdBeginRenderingKHR") == 0 ||
        strcmp(pName, "vkCmdEndRendering") == 0 ||
        strcmp(pName, "vkCmdEndRenderingKHR") == 0 ||
        strcmp(pName, "vkCmdSetViewport") == 0 ||
        strcmp(pName, "vkCmdSetViewportWithCount") == 0 ||
        strcmp(pName, "vkCmdSetViewportWithCountEXT") == 0 ||
        strcmp(pName, "vkCmdPushConstants") == 0 ||
        strcmp(pName, "vkCmdBindDescriptorSets") == 0 ||
        strcmp(pName, "vkCmdSetRasterizationSamplesEXT") == 0 ||
        strcmp(pName, "vkCmdSetSampleMaskEXT") == 0 ||
        strcmp(pName, "vkCmdSetFragmentShadingRateKHR") == 0) {
        return sf_msrtss_GetDeviceProcAddr(VK_NULL_HANDLE, pName);
    }

    PFN_vkGetInstanceProcAddr nextGipa = nullptr;
    {
        LockGuard lk(gLock);
        InstanceSlot* s = findInstanceLocked(instance);
        if (s) nextGipa = s->gipa;
    }
    return nextGipa ? nextGipa(instance, pName) : nullptr;
}

__attribute__((visibility("default")))
VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion > CURRENT_LOADER_LAYER_INTERFACE_VERSION) {
        pVersionStruct->loaderLayerInterfaceVersion = CURRENT_LOADER_LAYER_INTERFACE_VERSION;
    }
    pVersionStruct->pfnGetInstanceProcAddr = &sf_msrtss_GetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = &sf_msrtss_GetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

} // extern "C"
