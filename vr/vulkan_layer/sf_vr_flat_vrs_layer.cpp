/* Steam Frame Theater Eye-Tracked Foveated Rendering Vulkan Layer (VK_LAYER_SF_vr_flat_vrs)
 *
 * Architectural invariants (Astra 6.3 High reviewed):
 *   1. Freestanding C++17 (-fno-exceptions -fno-rtti -fno-threadsafe-statics, zero libstdc++,
 *      DT_NEEDED: libc.so.6, libm.so.6 only) for pressure-vessel / SteamLinuxRuntime_4-arm64 safety.
 *   2. Zero WSI replacement: observes swapchain extent/cadence without wrapping VkSwapchainKHR so
 *      VK_LAYER_FROG_gamescope_wsi_aarch64 owns Wayland/DMA-BUF presentation untouched.
 *   3. Static FSR pipeline injection ({1,1}, {KEEP, REPLACE}) + attachment creation flag across
 *      monolithic dynamic-rendering pipelines, VK_EXT_graphics_pipeline_library subsets, and
 *      VK_KHR_maintenance5 flags2. Unattached passes render at 100% native 1x1 automatically.
 *   4. Command-buffer-owned FlatRateResource (8x8 R8_UINT tiles + mapped staging), populated at
 *      vkQueueSubmit / vkQueueSubmit2 from the 192-byte lock-free theater gaze snapshot, recycled
 *      strictly on legal command-buffer / command-pool reset or free (zero present-ring races,
 *      zero vkQueueWaitIdle).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include "../core/flat_config.h"
#include "../core/flat_vrs.h"
#include "../core/theater_session.h"
#include "flat_debug_ring_frag_spv.h"
#include "upscale_fullscreen_vert_spv.h"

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

static uint64_t nowMonoNs() {
    timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static inline void* dispatchKey(const void* obj) {
    return obj ? *reinterpret_cast<void* const*>(obj) : nullptr;
}

static SpinLock gLock;

struct ProcessGate {
    bool     checked = false;
    bool     allowed = false;
    uint32_t appid   = 0u;
    int32_t  pid     = 0;
    uint64_t nonce   = 0ULL;
    char     flatDir[384]   = {};
    char     livePath[448]  = {};
    char     sessPath[448]  = {};
    char     gazePath[448]  = {};
    char     statPath[448]  = {};
    char     comm[64]       = {};
    int      gazeFd         = -1;
    SfTheaterGazePacket* gazeShm = nullptr;
};

static ProcessGate gGate;

static bool strEndsWithCase(const char* s, const char* suf) {
    size_t ls = strlen(s), lsu = strlen(suf);
    if (ls < lsu) return false;
    const char* p = s + (ls - lsu);
    for (size_t i = 0; i < lsu; ++i) {
        char a = p[i], b = suf[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
        if (a != b) return false;
    }
    return true;
}

static bool strEqCase(const char* a, const char* b) {
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

static bool isRejectedProcess(const char* comm, const char* exeBase) {
    static const char* const kDenyExact[] = {
        "vrcompositor", "vrserver", "vrmonitor", "vrdashboard", "vrwebhelper", "vrstartup",
        "gamescope", "gamescope-wl", "steam", "steamwebhelper", "sf_vr_hud", "sf_vr_record",
        "reaper", "srt-bwrap", "pv-adverb", "pressure-vessel-wrap", "bwrap",
        "python", "python3", "bash", "sh", "zsh", "env", "taskset",
        "wineserver", "wineboot.exe", "services.exe", "winedevice.exe", "plugplay.exe",
        "svchost.exe", "rpcss.exe", "tabtip.exe", "explorer.exe", "conhost.exe", "steam.exe",
        "start.exe", "cmd.exe", "xalia.exe", "unrealcefsubprocess.exe", "cefprocess.exe",
        "crashreportclient.exe", "unitycrashhandler64.exe", "unitycrashhandler32.exe",
        "fossilize_replay", "crashpad_handler",
    };
    for (size_t i = 0; i < sizeof(kDenyExact) / sizeof(kDenyExact[0]); ++i) {
        if (strEqCase(comm, kDenyExact[i]) || (exeBase[0] && strEqCase(exeBase, kDenyExact[i]))) {
            return true;
        }
    }
    return false;
}

static void extractCmdExeBase(char outExe[128]) {
    outExe[0] = '\0';
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[2048] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    // Scan argv tokens for a .exe payload (Proton) or argv[0] basename (native Linux)
    char firstBase[128] = {};
    size_t start = 0;
    for (ssize_t i = 0; i <= n; ++i) {
        if (i == n || buf[i] == '\0') {
            const char* tok = buf + start;
            if (tok[0]) {
                const char* slash = strrchr(tok, '/');
                const char* bslash = strrchr(tok, '\\');
                const char* base = tok;
                if (slash && slash + 1 > base) base = slash + 1;
                if (bslash && bslash + 1 > base) base = bslash + 1;
                if (!firstBase[0]) {
                    strncpy(firstBase, base, sizeof(firstBase) - 1);
                }
                if (strEndsWithCase(base, ".exe") && !isRejectedProcess("", base)) {
                    strncpy(outExe, base, 127);
                    outExe[127] = '\0';
                    return;
                }
            }
            start = static_cast<size_t>(i + 1);
        }
    }
    strncpy(outExe, firstBase, 127);
    outExe[127] = '\0';
}

static void ensureProcessGateLocked() {
    if (gGate.checked) return;
    gGate.checked = true;
    gGate.allowed = false;

    const char* dis = getenv(kSfEnvDisableFlatVrs);
    if (dis && strcmp(dis, "1") == 0) return;
    const char* en = getenv(kSfEnvEnableFlatVrs);
    if (!en || strcmp(en, "1") != 0) return;

    // Never activate if any SRL VR activation variable is present!
    const char* vrOxr = getenv("SF_VR_ENABLE_OPENXR");
    const char* vrOvr = getenv("SF_VR_ENABLE_OPENVR");
    const char* vrLep = getenv("LEPTON_ENV_SF_VR_ENABLE_OPENXR");
    if ((vrOxr && strcmp(vrOxr, "1") == 0) ||
        (vrOvr && strcmp(vrOvr, "1") == 0) ||
        (vrLep && strcmp(vrLep, "1") == 0)) {
        return;
    }

    const char* appStr = getenv(kSfEnvFlatAppId);
    const char* dirStr = getenv(kSfEnvFlatDir);
    if (!appStr || !appStr[0] || !dirStr || dirStr[0] != '/') return;
    uint32_t appid = 0u;
    if (!sfFlatParseUint(appStr, strlen(appStr), appid) || appid == 0u) return;

    // Cross-check SteamAppId if Steam set it in environment
    const char* steamAppEnv = getenv("SteamAppId");
    if (steamAppEnv && steamAppEnv[0]) {
        uint32_t envId = 0u;
        if (sfFlatParseUint(steamAppEnv, strlen(steamAppEnv), envId) && envId != 0u && envId != appid) {
            return;
        }
    }

    int cfd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
    if (cfd >= 0) {
        ssize_t n = read(cfd, gGate.comm, sizeof(gGate.comm) - 1);
        close(cfd);
        while (n > 0 && (gGate.comm[n - 1] == '\n' || gGate.comm[n - 1] == '\r')) gGate.comm[--n] = '\0';
    }
    char exeBase[128] = {};
    extractCmdExeBase(exeBase);

    const char* testProc = getenv("SF_VR_FLAT_TEST_PROCESS");
    bool isTest = (testProc && strcmp(testProc, "1") == 0);
    if (!isTest && isRejectedProcess(gGate.comm, exeBase)) {
        return;
    }

    size_t dirLen = strlen(dirStr);
    if (dirLen >= sizeof(gGate.flatDir) - 1) return;
    memcpy(gGate.flatDir, dirStr, dirLen + 1);
    while (dirLen > 1 && gGate.flatDir[dirLen - 1] == '/') gGate.flatDir[--dirLen] = '\0';
    mkdir(gGate.flatDir, 0755);

    gGate.appid = appid;
    gGate.pid = static_cast<int32_t>(getpid());
    uint64_t tns = nowMonoNs();
    gGate.nonce = (static_cast<uint64_t>(static_cast<uint32_t>(gGate.pid)) << 32u) ^ (tns & 0xFFFFFFFFULL);
    if (gGate.nonce == 0ULL) gGate.nonce = 1ULL;

    snprintf(gGate.livePath, sizeof(gGate.livePath), "%s/live.ini", gGate.flatDir);
    snprintf(gGate.sessPath, sizeof(gGate.sessPath), "%s/session_%d_%llx.json",
             gGate.flatDir, gGate.pid, static_cast<unsigned long long>(gGate.nonce));
    snprintf(gGate.gazePath, sizeof(gGate.gazePath), "%s/gaze_%llx.bin",
             gGate.flatDir, static_cast<unsigned long long>(gGate.nonce));
    snprintf(gGate.statPath, sizeof(gGate.statPath), "%s/status_%llx.json",
             gGate.flatDir, static_cast<unsigned long long>(gGate.nonce));

    int gfd = open(gGate.gazePath, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (gfd >= 0) {
        if (ftruncate(gfd, static_cast<off_t>(sizeof(SfTheaterGazePacket))) == 0) {
            void* mp = mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, gfd, 0);
            if (mp != MAP_FAILED) {
                gGate.gazeShm = static_cast<SfTheaterGazePacket*>(mp);
            }
        }
        gGate.gazeFd = gfd;
    }
    gGate.allowed = true;
}

static void writeAtomicTextFile(const char* path, const char* content, size_t len) {
    if (!path || !path[0]) return;
    char tmp[480];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    ssize_t wr = write(fd, content, len);
    close(fd);
    if (wr == static_cast<ssize_t>(len)) {
        rename(tmp, path);
    } else {
        unlink(tmp);
    }
}

static void publishSessionJsonUnlocked(uint32_t width, uint32_t height, uint64_t scGen) {
    if (!gGate.allowed || !gGate.sessPath[0]) return;
    char buf[640];
    int n = snprintf(
        buf, sizeof(buf),
        "{\n"
        "  \"schema\": 1,\n"
        "  \"appid\": %u,\n"
        "  \"pid\": %d,\n"
        "  \"nonce\": \"%llx\",\n"
        "  \"nonce_u64\": %llu,\n"
        "  \"comm\": \"%s\",\n"
        "  \"swapchain_gen\": %llu,\n"
        "  \"width\": %u,\n"
        "  \"height\": %u\n"
        "}\n",
        gGate.appid, gGate.pid,
        static_cast<unsigned long long>(gGate.nonce),
        static_cast<unsigned long long>(gGate.nonce),
        gGate.comm,
        static_cast<unsigned long long>(scGen),
        width, height);
    if (n > 0 && static_cast<size_t>(n) < sizeof(buf)) {
        writeAtomicTextFile(gGate.sessPath, buf, static_cast<size_t>(n));
    }
}

static constexpr uint32_t kMaxInstances     = 8u;
static constexpr uint32_t kMaxDevices       = 8u;
static constexpr uint32_t kMaxImages        = 1024u;
static constexpr uint32_t kMaxImageViews    = 4096u;
static constexpr uint32_t kMaxCmdPools      = 256u;
static constexpr uint32_t kMaxCmdBuffers    = 1024u;
static constexpr uint32_t kMaxRateResources = 64u;
static constexpr uint32_t kMaxCbExtents     = 4u;
static constexpr uint32_t kMaxSwapImages    = 16u;
static constexpr uint32_t kNumTsPairs       = 32u;
static constexpr VkDeviceSize kDebugUboStride = 256u;

struct alignas(16) SfFlatDebugRingUniforms {
    float uResAndCos[4];     // invW, invH, cosFovea, cosMid
    float uGazeAndMode[4];   // gazeU, gazeV, mode (0=off, 1=eyetrack, 2=fixed, 3=no_eye), showMidRing
    float uBaseMinusEye[4];  // screenOrigin - eyeOrigin, .w = foveaRadNormH
    float uAxisU[4];         // screenAxisU, .w = midRadNormH
    float uAxisV[4];         // screenAxisV, .w = aspect
    float uGazeDir[4];       // gazeDirection, .w = 0
};
static_assert(sizeof(SfFlatDebugRingUniforms) == 96, "SfFlatDebugRingUniforms std140 ABI");

struct InstanceSlot {
    void*                     key = nullptr;
    VkInstance                instance = VK_NULL_HANDLE;
    uint32_t                  apiVersion = VK_API_VERSION_1_0;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkDestroyInstance     DestroyInstance = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties       EnumDevExts = nullptr;
    PFN_vkGetPhysicalDeviceProperties              GetPhysProps = nullptr;
    PFN_vkGetPhysicalDeviceProperties2             GetPhysProps2 = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2               GetPhysFeat2 = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties        GetFmtProps = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties        GetMemProps = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties   GetQueueProps = nullptr;
    PFN_vkGetPhysicalDeviceFragmentShadingRatesKHR GetShadingRates = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR  GetSurfCaps = nullptr;
};

struct ImageMeta {
    VkImage           image = VK_NULL_HANDLE;
    uint32_t          width = 0u;
    uint32_t          height = 0u;
    uint32_t          mipLevels = 0u;
    uint32_t          arrayLayers = 0u;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkFormat          format = VK_FORMAT_UNDEFINED;
};

struct ViewMeta {
    VkImageView       view = VK_NULL_HANDLE;
    VkImage           image = VK_NULL_HANDLE;
    VkImageViewType   type = VK_IMAGE_VIEW_TYPE_2D;
    VkFormat          format = VK_FORMAT_UNDEFINED;
    bool              isSwapchain = false;
    uint32_t          baseMip = 0u;
    uint32_t          levelCount = 1u;
    uint32_t          baseLayer = 0u;
    uint32_t          layerCount = 1u;
    uint32_t          width = 0u;
    uint32_t          height = 0u;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
};

struct CmdPoolMeta {
    VkCommandPool pool = VK_NULL_HANDLE;
    bool          graphicsCapable = true;
};

struct CmdBufMeta {
    void*           key = nullptr;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandPool   pool = VK_NULL_HANDLE;
    bool            isPrimary = false;
    bool            recording = false;
    bool            oneTimeSubmit = false;
    bool            drewDebugRing = false;
    uint64_t        recordingGen = 0ULL;
    int32_t         boundResIdx[kMaxCbExtents] = {-1, -1, -1, -1};
    int32_t         tsPairSlot = -1;
    VkImageView     activeSwapView = VK_NULL_HANDLE;
    VkImage         activeSwapImage = VK_NULL_HANDLE;
    VkFormat        activeSwapFormat = VK_FORMAT_UNDEFINED;
    VkImageLayout   activeSwapLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t        activeSwapW = 0u;
    uint32_t        activeSwapH = 0u;
};

struct FlatRateResource {
    bool            allocated = false;
    bool            inUse = false;
    bool            submitted = false;
    bool            hostCoherent = true;
    bool            needVrsMap = false;
    bool            needDebugUbo = false;
    VkImage         image = VK_NULL_HANDLE;
    VkImageView     view = VK_NULL_HANDLE;
    VkDeviceMemory  imageMem = VK_NULL_HANDLE;
    VkBuffer        stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory  stagingMem = VK_NULL_HANDLE;
    VkDescriptorSet debugDs = VK_NULL_HANDLE;
    uint8_t*        mapped = nullptr;
    VkDeviceSize    allocBytes = 0u;
    uint32_t        renderW = 0u;
    uint32_t        renderH = 0u;
    uint32_t        rateW = 0u;
    uint32_t        rateH = 0u;
    VkCommandBuffer ownerCb = VK_NULL_HANDLE;
    VkCommandPool   ownerPool = VK_NULL_HANDLE;
    uint64_t        ownerGen = 0ULL;
};

struct DeviceSlot {
    void*                 key = nullptr;
    VkDevice              device = VK_NULL_HANDLE;
    VkPhysicalDevice      physDev = VK_NULL_HANDLE;
    InstanceSlot*         inst = nullptr;
    bool                  allowedProcess = false;
    bool                  vrsCapable = false;
    bool                  applicationVrs = false;
    bool                  hwHas4x4 = false;
    bool                  sawGpl = false;
    VkDeviceSize          nonCoherentAtomSize = 64u;
    VkPhysicalDeviceMemoryProperties memProps{};
    uint64_t              graphicsQueueMask = 0xFFFFFFFFFFFFFFFFULL;

    uint32_t              swapchainW = 0u;
    uint32_t              swapchainH = 0u;
    VkFormat              swapchainFormat = VK_FORMAT_UNDEFINED;
    uint64_t              swapchainGen = 0ULL;
    VkSwapchainKHR        lastSwapchain = VK_NULL_HANDLE;
    uint32_t              swapchainImgCount = 0u;
    VkImage               swapchainImages[kMaxSwapImages]{};
    VkImageView           swapchainDebugViews[kMaxSwapImages]{};

    // Non-blocking GPU timestamp query pool (32 CB pairs = 64 queries)
    float                 timestampPeriodNs = 0.0f;
    VkQueryPool           tsPool = VK_NULL_HANDLE;
    uint32_t              nextTsPair = 0u;
    bool                  tsSubmitted[kNumTsPairs]{};
    double                accumGpuMs = 0.0;
    uint32_t              presentsSinceGpuHarvest = 0u;
    float                 frameGpuMs = 0.0f;

    // Lazy Foveal HUD debug ring pipeline (built only when debug=1)
    VkDescriptorSetLayout debugDsl = VK_NULL_HANDLE;
    VkDescriptorPool      debugDp = VK_NULL_HANDLE;
    VkPipelineLayout      debugPipeLayout = VK_NULL_HANDLE;
    VkShaderModule        debugVertMod = VK_NULL_HANDLE;
    VkShaderModule        debugFragMod = VK_NULL_HANDLE;
    VkPipeline            debugPipe = VK_NULL_HANDLE;
    VkFormat              debugPipeFormat = VK_FORMAT_UNDEFINED;

    SfFlatConfig          cfg{};
    uint64_t              lastCfgPollNs = 0ULL;
    uint64_t              lastStatusWriteNs = 0ULL;
    uint64_t              lastPresentWindowNs = 0ULL;
    uint32_t              presentsInWindow = 0u;
    float                 presentFps = 0.0f;

    // Telemetry counters
    uint64_t              totalPipelines = 0ULL;
    uint64_t              patchedPipelines = 0ULL;
    uint64_t              gplSubsets = 0ULL;
    uint64_t              legacyRenderPasses = 0ULL;
    uint64_t              renderingInstances = 0ULL;
    uint64_t              candidateInstances = 0ULL;
    uint64_t              selectedInstances = 0ULL;
    uint64_t              secondaryInstances = 0ULL;
    uint64_t              mapUploads = 0ULL;
    uint64_t              debugRingDraws = 0ULL;
    uint64_t              neutralFallbacks = 0ULL;
    uint64_t              poolExhaustions = 0ULL;
    uint64_t              rejNoDepth = 0ULL;
    uint64_t              rejExtent = 0ULL;
    uint64_t              rejFlags = 0ULL;
    uint64_t              rejView = 0ULL;
    uint64_t              rejPNext = 0ULL;
    uint32_t              lastSceneW = 0u;
    uint32_t              lastSceneH = 0u;
    int32_t               suspendedResIdx = -1;
    uint32_t              highWaterResources = 0u;
    float                 lastCov1x1 = 1.0f;
    float                 lastCov2x2 = 0.0f;
    float                 lastCov4x4 = 0.0f;
    float                 lastCpuMapUs = 0.0f;
    float                 lastGazeAgeMs = 0.0f;
    char                  statusReason[48] = "init";

    ImageMeta             images[kMaxImages]{};
    uint32_t              imageCursor = 0u;
    ViewMeta              views[kMaxImageViews]{};
    uint32_t              viewCursor = 0u;
    CmdPoolMeta           pools[kMaxCmdPools]{};
    CmdBufMeta            cbs[kMaxCmdBuffers]{};
    FlatRateResource      resources[kMaxRateResources]{};

    PFN_vkGetDeviceProcAddr         gdpa = nullptr;
    PFN_vkDestroyDevice             DestroyDevice = nullptr;
    PFN_vkCreateGraphicsPipelines   CreateGraphicsPipelines = nullptr;
    PFN_vkCreateSwapchainKHR        CreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR       DestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR     GetSwapchainImagesKHR = nullptr;
    PFN_vkQueuePresentKHR           QueuePresentKHR = nullptr;
    PFN_vkCreateShaderModule        CreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule       DestroyShaderModule = nullptr;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout = nullptr;
    PFN_vkCreateDescriptorPool      CreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool     DestroyDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets    AllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets      UpdateDescriptorSets = nullptr;
    PFN_vkCreatePipelineLayout      CreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout     DestroyPipelineLayout = nullptr;
    PFN_vkDestroyPipeline           DestroyPipeline = nullptr;
    PFN_vkCreateQueryPool           CreateQueryPool = nullptr;
    PFN_vkDestroyQueryPool          DestroyQueryPool = nullptr;
    PFN_vkGetQueryPoolResults       GetQueryPoolResults = nullptr;
    PFN_vkCmdResetQueryPool         CmdResetQueryPool = nullptr;
    PFN_vkCmdWriteTimestamp         CmdWriteTimestamp = nullptr;
    PFN_vkCreateImage               CreateImage = nullptr;
    PFN_vkDestroyImage              DestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements = nullptr;
    PFN_vkCreateImageView           CreateImageView = nullptr;
    PFN_vkDestroyImageView          DestroyImageView = nullptr;
    PFN_vkCreateBuffer              CreateBuffer = nullptr;
    PFN_vkDestroyBuffer             DestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
    PFN_vkAllocateMemory            AllocateMemory = nullptr;
    PFN_vkFreeMemory                FreeMemory = nullptr;
    PFN_vkBindImageMemory           BindImageMemory = nullptr;
    PFN_vkBindBufferMemory          BindBufferMemory = nullptr;
    PFN_vkMapMemory                 MapMemory = nullptr;
    PFN_vkUnmapMemory               UnmapMemory = nullptr;
    PFN_vkFlushMappedMemoryRanges   FlushMappedMemoryRanges = nullptr;
    PFN_vkCreateCommandPool         CreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool        DestroyCommandPool = nullptr;
    PFN_vkResetCommandPool          ResetCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers    AllocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers        FreeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer        BeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer          EndCommandBuffer = nullptr;
    PFN_vkResetCommandBuffer        ResetCommandBuffer = nullptr;
    PFN_vkCmdBeginRendering         CmdBeginRendering = nullptr;
    PFN_vkCmdEndRendering           CmdEndRendering = nullptr;
    PFN_vkCmdBindPipeline           CmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets     CmdBindDescriptorSets = nullptr;
    PFN_vkCmdSetViewport            CmdSetViewport = nullptr;
    PFN_vkCmdSetScissor             CmdSetScissor = nullptr;
    PFN_vkCmdDraw                   CmdDraw = nullptr;
    PFN_vkCmdBeginRenderPass        CmdBeginRenderPass = nullptr;
    PFN_vkCmdBeginRenderPass2       CmdBeginRenderPass2 = nullptr;
    PFN_vkCmdPipelineBarrier        CmdPipelineBarrier = nullptr;
    PFN_vkCmdCopyBufferToImage      CmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImage              CmdCopyImage = nullptr;
    PFN_vkCmdCopyImage2             CmdCopyImage2 = nullptr;
    PFN_vkCmdBlitImage              CmdBlitImage = nullptr;
    PFN_vkCmdBlitImage2             CmdBlitImage2 = nullptr;
    PFN_vkCmdSetFragmentShadingRateKHR CmdSetFragmentShadingRateKHR = nullptr;
    PFN_vkQueueSubmit               QueueSubmit = nullptr;
    PFN_vkQueueSubmit2              QueueSubmit2 = nullptr;
};

static InstanceSlot gInstances[kMaxInstances];
static DeviceSlot   gDevices[kMaxDevices];

static InstanceSlot* findInstanceLocked(const void* handle) {
    void* k = dispatchKey(handle);
    if (!k) return nullptr;
    for (uint32_t i = 0; i < kMaxInstances; ++i) {
        if (gInstances[i].key == k) return &gInstances[i];
    }
    return nullptr;
}

static DeviceSlot* findDeviceLocked(const void* handle) {
    void* k = dispatchKey(handle);
    if (!k) return nullptr;
    for (uint32_t i = 0; i < kMaxDevices; ++i) {
        if (gDevices[i].key == k) return &gDevices[i];
    }
    return nullptr;
}

static CmdBufMeta* findCmdBufLocked(DeviceSlot& d, VkCommandBuffer cb) {
    for (uint32_t i = 0; i < kMaxCmdBuffers; ++i) {
        if (d.cbs[i].cb == cb) return &d.cbs[i];
    }
    return nullptr;
}

static const ViewMeta* findViewLocked(const DeviceSlot& d, VkImageView v) {
    if (v == VK_NULL_HANDLE) return nullptr;
    for (uint32_t i = 0; i < kMaxImageViews; ++i) {
        if (d.views[i].view == v) return &d.views[i];
    }
    return nullptr;
}

static uint32_t findMemoryType(const VkPhysicalDeviceMemoryProperties& mp, uint32_t typeBits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
    }
    return UINT32_MAX;
}

static void releaseCmdBufResourceLocked(DeviceSlot& d, CmdBufMeta& cbm) {
    for (uint32_t s = 0; s < kMaxCbExtents; ++s) {
        int32_t idx = cbm.boundResIdx[s];
        if (idx >= 0 && static_cast<uint32_t>(idx) < kMaxRateResources) {
            FlatRateResource& r = d.resources[idx];
            if (r.ownerCb == cbm.cb && r.ownerGen == cbm.recordingGen) {
                r.inUse = false;
                r.submitted = false;
                r.needVrsMap = false;
                r.needDebugUbo = false;
                r.ownerCb = VK_NULL_HANDLE;
                r.ownerPool = VK_NULL_HANDLE;
                r.ownerGen = 0ULL;
            }
        }
        cbm.boundResIdx[s] = -1;
    }
    cbm.drewDebugRing = false;
    cbm.activeSwapView = VK_NULL_HANDLE;
    cbm.activeSwapImage = VK_NULL_HANDLE;
}

static void destroyRateResourceLocked(DeviceSlot& d, FlatRateResource& r) {
    if (!r.allocated) return;
    if (r.mapped && d.UnmapMemory) d.UnmapMemory(d.device, r.stagingMem);
    if (r.view && d.DestroyImageView) d.DestroyImageView(d.device, r.view, nullptr);
    if (r.image && d.DestroyImage) d.DestroyImage(d.device, r.image, nullptr);
    if (r.imageMem && d.FreeMemory) d.FreeMemory(d.device, r.imageMem, nullptr);
    if (r.stagingBuf && d.DestroyBuffer) d.DestroyBuffer(d.device, r.stagingBuf, nullptr);
    if (r.stagingMem && d.FreeMemory) d.FreeMemory(d.device, r.stagingMem, nullptr);
    r = FlatRateResource{};
}

static int32_t acquireRateResourceLocked(
    DeviceSlot& d, CmdBufMeta& cbm, uint32_t renderW, uint32_t renderH
) {
    // Check if this command buffer already owns a resource for (renderW, renderH)
    int32_t freeCbSlot = -1;
    for (uint32_t s = 0; s < kMaxCbExtents; ++s) {
        int32_t bi = cbm.boundResIdx[s];
        if (bi >= 0 && static_cast<uint32_t>(bi) < kMaxRateResources &&
            d.resources[bi].allocated && d.resources[bi].renderW == renderW && d.resources[bi].renderH == renderH) {
            return bi;
        }
        if (bi < 0 && freeCbSlot < 0) freeCbSlot = static_cast<int32_t>(s);
    }
    if (freeCbSlot < 0) return -1;

    uint32_t rateW = 0u, rateH = 0u;
    sfFlatVrsRateExtent(renderW, renderH, rateW, rateH);
    if (rateW == 0u || rateH == 0u) return -1;

    int32_t freeSlot = -1;
    int32_t evictSlot = -1;
    for (uint32_t i = 0; i < kMaxRateResources; ++i) {
        FlatRateResource& r = d.resources[i];
        if (r.allocated && !r.inUse && r.rateW == rateW && r.rateH == rateH) {
            r.inUse = true;
            r.submitted = false;
            r.needVrsMap = false;
            r.needDebugUbo = false;
            r.renderW = renderW;
            r.renderH = renderH;
            r.ownerCb = cbm.cb;
            r.ownerPool = cbm.pool;
            r.ownerGen = cbm.recordingGen;
            cbm.boundResIdx[freeCbSlot] = static_cast<int32_t>(i);
            return static_cast<int32_t>(i);
        }
        if (!r.allocated && freeSlot < 0) freeSlot = static_cast<int32_t>(i);
        if (r.allocated && !r.inUse && evictSlot < 0) evictSlot = static_cast<int32_t>(i);
    }

    int32_t idx = (freeSlot >= 0) ? freeSlot : evictSlot;
    if (idx < 0) {
        d.poolExhaustions++;
        return -1;
    }
    if (d.resources[idx].allocated) {
        destroyRateResourceLocked(d, d.resources[idx]);
    }

    FlatRateResource nr{};
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8_UINT;
    ici.extent = {rateW, rateH, 1u};
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (d.CreateImage(d.device, &ici, nullptr, &nr.image) != VK_SUCCESS) return -1;

    VkMemoryRequirements imr{};
    d.GetImageMemoryRequirements(d.device, nr.image, &imr);
    uint32_t imt = findMemoryType(d.memProps, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imt == UINT32_MAX) imt = findMemoryType(d.memProps, imr.memoryTypeBits, 0);
    if (imt == UINT32_MAX) {
        d.DestroyImage(d.device, nr.image, nullptr);
        return -1;
    }
    VkMemoryAllocateInfo iai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, imr.size, imt};
    if (d.AllocateMemory(d.device, &iai, nullptr, &nr.imageMem) != VK_SUCCESS) {
        d.DestroyImage(d.device, nr.image, nullptr);
        return -1;
    }
    d.BindImageMemory(d.device, nr.image, nr.imageMem, 0);

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = nr.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8_UINT;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (d.CreateImageView(d.device, &vci, nullptr, &nr.view) != VK_SUCCESS) {
        d.DestroyImage(d.device, nr.image, nullptr);
        d.FreeMemory(d.device, nr.imageMem, nullptr);
        return -1;
    }

    VkDeviceSize rawBytes = kDebugUboStride + static_cast<VkDeviceSize>(rateW) * static_cast<VkDeviceSize>(rateH);
    VkDeviceSize atom = d.nonCoherentAtomSize > 0u ? d.nonCoherentAtomSize : 64u;
    VkDeviceSize bufBytes = ((rawBytes + atom - 1u) / atom) * atom;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = bufBytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d.CreateBuffer(d.device, &bci, nullptr, &nr.stagingBuf) != VK_SUCCESS) {
        d.DestroyImageView(d.device, nr.view, nullptr);
        d.DestroyImage(d.device, nr.image, nullptr);
        d.FreeMemory(d.device, nr.imageMem, nullptr);
        return -1;
    }

    VkMemoryRequirements bmr{};
    d.GetBufferMemoryRequirements(d.device, nr.stagingBuf, &bmr);
    bool coherent = true;
    uint32_t bmt = findMemoryType(d.memProps, bmr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (bmt == UINT32_MAX) {
        coherent = false;
        bmt = findMemoryType(d.memProps, bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    }
    if (bmt == UINT32_MAX) {
        d.DestroyBuffer(d.device, nr.stagingBuf, nullptr);
        d.DestroyImageView(d.device, nr.view, nullptr);
        d.DestroyImage(d.device, nr.image, nullptr);
        d.FreeMemory(d.device, nr.imageMem, nullptr);
        return -1;
    }
    VkMemoryAllocateInfo bai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bmr.size, bmt};
    if (d.AllocateMemory(d.device, &bai, nullptr, &nr.stagingMem) != VK_SUCCESS) {
        d.DestroyBuffer(d.device, nr.stagingBuf, nullptr);
        d.DestroyImageView(d.device, nr.view, nullptr);
        d.DestroyImage(d.device, nr.image, nullptr);
        d.FreeMemory(d.device, nr.imageMem, nullptr);
        return -1;
    }
    d.BindBufferMemory(d.device, nr.stagingBuf, nr.stagingMem, 0);
    void* ptr = nullptr;
    if (d.MapMemory(d.device, nr.stagingMem, 0, bufBytes, 0, &ptr) != VK_SUCCESS || !ptr) {
        d.DestroyBuffer(d.device, nr.stagingBuf, nullptr);
        d.FreeMemory(d.device, nr.stagingMem, nullptr);
        d.DestroyImageView(d.device, nr.view, nullptr);
        d.DestroyImage(d.device, nr.image, nullptr);
        d.FreeMemory(d.device, nr.imageMem, nullptr);
        return -1;
    }
    memset(ptr, 0, static_cast<size_t>(bufBytes));
    nr.allocated = true;
    nr.inUse = true;
    nr.submitted = false;
    nr.hostCoherent = coherent;
    nr.mapped = static_cast<uint8_t*>(ptr);
    nr.allocBytes = bufBytes;
    nr.renderW = renderW;
    nr.renderH = renderH;
    nr.rateW = rateW;
    nr.rateH = rateH;
    nr.ownerCb = cbm.cb;
    nr.ownerPool = cbm.pool;
    nr.ownerGen = cbm.recordingGen;
    d.resources[idx] = nr;
    cbm.boundResIdx[freeCbSlot] = idx;

    uint32_t usedCnt = 0u;
    for (uint32_t i = 0; i < kMaxRateResources; ++i) {
        if (d.resources[i].allocated) ++usedCnt;
    }
    if (usedCnt > d.highWaterResources) d.highWaterResources = usedCnt;
    return idx;
}

static void pollLiveConfigIfNeeded(DeviceSlot& d, uint64_t nowNs) {
    if (!d.allowedProcess) return;
    if (d.lastCfgPollNs != 0ULL && (nowNs - d.lastCfgPollNs) < 200000000ULL) return;
    d.lastCfgPollNs = nowNs;

    char path[448] = {};
    {
        LockGuard lk(gLock);
        memcpy(path, gGate.livePath, sizeof(path));
    }
    if (!path[0]) return;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[1024] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) {
        SfFlatConfig parsed{};
        sfParseFlatConfigIni(buf, static_cast<size_t>(n), parsed);
        LockGuard lk(gLock);
        d.cfg = parsed;
    }
}

static void maybePublishStatusUnlocked(DeviceSlot& d, uint64_t nowNs) {
    if (!d.allowedProcess) return;
    char path[448] = {};
    char reason[48] = {};
    SfFlatConfig cfg{};
    uint32_t swW = 0, swH = 0, scW = 0, scH = 0, hwRes = 0;
    bool vrsCap = false, appVrs = false, sawGpl = false;
    uint64_t totPipe = 0, patPipe = 0, gplSub = 0, legRp = 0, rInst = 0, cInst = 0, sInst = 0, secInst = 0, mUp = 0, dbgDrw = 0, nFb = 0, pEx = 0;
    uint64_t rjDep = 0, rjExt = 0, rjFlg = 0, rjVw = 0, rjPn = 0;
    float pFps = 0, gpuMs = 0, cov1 = 1, cov2 = 0, cov4 = 0, cpuUs = 0, gazeMs = 0;
    {
        LockGuard lk(gLock);
        if (d.lastStatusWriteNs != 0ULL && (nowNs - d.lastStatusWriteNs) < 250000000ULL) return;
        d.lastStatusWriteNs = nowNs;
        memcpy(path, gGate.statPath, sizeof(path));
        memcpy(reason, d.statusReason, sizeof(reason));
        cfg = d.cfg;
        swW = d.swapchainW; swH = d.swapchainH;
        scW = d.lastSceneW; scH = d.lastSceneH;
        vrsCap = d.vrsCapable; appVrs = d.applicationVrs; sawGpl = d.sawGpl;
        totPipe = d.totalPipelines; patPipe = d.patchedPipelines; gplSub = d.gplSubsets;
        legRp = d.legacyRenderPasses; rInst = d.renderingInstances; cInst = d.candidateInstances;
        sInst = d.selectedInstances; secInst = d.secondaryInstances; mUp = d.mapUploads;
        dbgDrw = d.debugRingDraws;
        nFb = d.neutralFallbacks; pEx = d.poolExhaustions; hwRes = d.highWaterResources;
        rjDep = d.rejNoDepth; rjExt = d.rejExtent; rjFlg = d.rejFlags; rjVw = d.rejView; rjPn = d.rejPNext;
        pFps = d.presentFps; gpuMs = d.frameGpuMs;
        cov1 = d.lastCov1x1; cov2 = d.lastCov2x2; cov4 = d.lastCov4x4;
        cpuUs = d.lastCpuMapUs; gazeMs = d.lastGazeAgeMs;
    }
    if (!path[0]) return;
    uint32_t rw = 0, rh = 0;
    sfFlatVrsRateExtent(scW > 0u ? scW : swW, scH > 0u ? scH : swH, rw, rh);
    char buf[2048];
    int n = snprintf(
        buf, sizeof(buf),
        "{\n"
        "  \"schema\": 1,\n"
        "  \"backend\": \"flat_vrs\",\n"
        "  \"appid\": %u,\n"
        "  \"pid\": %d,\n"
        "  \"mode\": \"%s\",\n"
        "  \"enabled\": %s,\n"
        "  \"debug\": %s,\n"
        "  \"vrs_capable\": %s,\n"
        "  \"application_vrs\": %s,\n"
        "  \"gpl\": %s,\n"
        "  \"swapchain\": [%u, %u],\n"
        "  \"scene_extent\": [%u, %u],\n"
        "  \"tile_extent\": [8, 8],\n"
        "  \"rate_image\": [%u, %u],\n"
        "  \"present_fps\": %.2f,\n"
        "  \"gpu_ms\": %.2f,\n"
        "  \"gaze_age_ms\": %.2f,\n"
        "  \"cpu_map_us\": %.1f,\n"
        "  \"pipelines_total\": %llu,\n"
        "  \"pipelines_patched\": %llu,\n"
        "  \"gpl_subsets\": %llu,\n"
        "  \"legacy_renderpasses\": %llu,\n"
        "  \"rendering_instances\": %llu,\n"
        "  \"candidate_instances\": %llu,\n"
        "  \"selected_instances\": %llu,\n"
        "  \"secondary_instances\": %llu,\n"
        "  \"map_uploads\": %llu,\n"
        "  \"debug_ring_draws\": %llu,\n"
        "  \"neutral_fallbacks\": %llu,\n"
        "  \"pool_exhaustions\": %llu,\n"
        "  \"resources_high_water\": %u,\n"
        "  \"rejects\": {\"no_depth\": %llu, \"extent\": %llu, \"flags\": %llu, \"view\": %llu, \"pnext\": %llu},\n"
        "  \"coverage_1x1\": %.4f,\n"
        "  \"coverage_2x2\": %.4f,\n"
        "  \"coverage_4x4\": %.4f,\n"
        "  \"reason\": \"%s\"\n"
        "}\n",
        gGate.appid, gGate.pid, sfFlatModeName(cfg.mode),
        cfg.enabled ? "true" : "false",
        cfg.debug ? "true" : "false",
        vrsCap ? "true" : "false",
        appVrs ? "true" : "false",
        sawGpl ? "true" : "false",
        swW, swH, scW, scH, rw, rh, pFps, gpuMs, gazeMs, cpuUs,
        static_cast<unsigned long long>(totPipe),
        static_cast<unsigned long long>(patPipe),
        static_cast<unsigned long long>(gplSub),
        static_cast<unsigned long long>(legRp),
        static_cast<unsigned long long>(rInst),
        static_cast<unsigned long long>(cInst),
        static_cast<unsigned long long>(sInst),
        static_cast<unsigned long long>(secInst),
        static_cast<unsigned long long>(mUp),
        static_cast<unsigned long long>(dbgDrw),
        static_cast<unsigned long long>(nFb),
        static_cast<unsigned long long>(pEx),
        hwRes,
        static_cast<unsigned long long>(rjDep),
        static_cast<unsigned long long>(rjExt),
        static_cast<unsigned long long>(rjFlg),
        static_cast<unsigned long long>(rjVw),
        static_cast<unsigned long long>(rjPn),
        cov1, cov2, cov4, reason);
    if (n > 0 && static_cast<size_t>(n) < sizeof(buf)) {
        writeAtomicTextFile(path, buf, static_cast<size_t>(n));
    }
}

// ============================================================================================
// Vulkan Layer Intercepts
// ============================================================================================

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(
    const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkInstance* pInstance
) {
    VkLayerInstanceCreateInfo* chain = nullptr;
    if (pCreateInfo) {
        auto* cur = reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(pCreateInfo->pNext));
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && cur->function == VK_LAYER_LINK_INFO) {
                chain = cur;
                break;
            }
            cur = reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(cur->pNext));
        }
    }
    if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr nextGipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

    auto pfnCreate = reinterpret_cast<PFN_vkCreateInstance>(nextGipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!pfnCreate) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = pfnCreate(pCreateInfo, pAllocator, pInstance);
    if (res != VK_SUCCESS) return res;

    LockGuard lk(gLock);
    ensureProcessGateLocked();
    void* k = dispatchKey(*pInstance);
    for (uint32_t i = 0; i < kMaxInstances; ++i) {
        if (gInstances[i].key == nullptr || gInstances[i].key == k) {
            InstanceSlot& s = gInstances[i];
            s = InstanceSlot{};
            s.key = k;
            s.instance = *pInstance;
            s.apiVersion = (pCreateInfo->pApplicationInfo && pCreateInfo->pApplicationInfo->apiVersion != 0u)
                               ? pCreateInfo->pApplicationInfo->apiVersion
                               : VK_API_VERSION_1_0;
            s.gipa = nextGipa;
            s.DestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(nextGipa(*pInstance, "vkDestroyInstance"));
            s.EnumDevExts     = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(nextGipa(*pInstance, "vkEnumerateDeviceExtensionProperties"));
            s.GetPhysProps    = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(nextGipa(*pInstance, "vkGetPhysicalDeviceProperties"));
            s.GetPhysProps2   = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(nextGipa(*pInstance, "vkGetPhysicalDeviceProperties2"));
            if (!s.GetPhysProps2) {
                s.GetPhysProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(nextGipa(*pInstance, "vkGetPhysicalDeviceProperties2KHR"));
            }
            s.GetPhysFeat2    = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(nextGipa(*pInstance, "vkGetPhysicalDeviceFeatures2"));
            if (!s.GetPhysFeat2) {
                s.GetPhysFeat2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(nextGipa(*pInstance, "vkGetPhysicalDeviceFeatures2KHR"));
            }
            s.GetFmtProps     = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(nextGipa(*pInstance, "vkGetPhysicalDeviceFormatProperties"));
            s.GetMemProps     = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(nextGipa(*pInstance, "vkGetPhysicalDeviceMemoryProperties"));
            s.GetQueueProps   = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(nextGipa(*pInstance, "vkGetPhysicalDeviceQueueFamilyProperties"));
            s.GetShadingRates = reinterpret_cast<PFN_vkGetPhysicalDeviceFragmentShadingRatesKHR>(nextGipa(*pInstance, "vkGetPhysicalDeviceFragmentShadingRatesKHR"));
            s.GetSurfCaps     = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(nextGipa(*pInstance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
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
    VkLayerDeviceCreateInfo* chain = nullptr;
    if (pCreateInfo) {
        auto* cur = reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(pCreateInfo->pNext));
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && cur->function == VK_LAYER_LINK_INFO) {
                chain = cur;
                break;
            }
            cur = reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(cur->pNext));
        }
    }
    if (!chain || !chain->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr nextGipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr   nextGdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

    InstanceSlot* inst = nullptr;
    bool procAllowed = false;
    {
        LockGuard lk(gLock);
        ensureProcessGateLocked();
        procAllowed = gGate.allowed;
        inst = findInstanceLocked(physicalDevice);
    }
    auto pfnCreate = reinterpret_cast<PFN_vkCreateDevice>(
        nextGipa(inst ? inst->instance : VK_NULL_HANDLE, "vkCreateDevice"));
    if (!pfnCreate) return VK_ERROR_INITIALIZATION_FAILED;

    bool appHasFsrExt = false, appHasFdmExt = false, appHasCrp2Ext = false, appHasMultiviewExt = false;
    bool appUsesFdm = false;
    bool appAlreadyEnabledVrs = false;
    bool appRequestsDynRender = false;
    const VkPhysicalDeviceFragmentShadingRateFeaturesKHR* existingFsrNode = nullptr;

    if (procAllowed && pCreateInfo) {
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
            const char* ext = pCreateInfo->ppEnabledExtensionNames[i];
            if (!ext) continue;
            if (strcmp(ext, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME) == 0) appHasFsrExt = true;
            else if (strcmp(ext, "VK_EXT_fragment_density_map") == 0 ||
                     strcmp(ext, "VK_EXT_fragment_density_map2") == 0)         appHasFdmExt = true;
            else if (strcmp(ext, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME) == 0) appHasCrp2Ext = true;
            else if (strcmp(ext, VK_KHR_MULTIVIEW_EXTENSION_NAME) == 0)        appHasMultiviewExt = true;
        }
        if (appHasFdmExt) appUsesFdm = true;

        const auto* cur = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo->pNext);
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR) {
                existingFsrNode = reinterpret_cast<const VkPhysicalDeviceFragmentShadingRateFeaturesKHR*>(cur);
                // Note: vkd3d-proton (D3D12) unconditionally enables FSR features at vkCreateDevice to advertise
                // D3D12 VRS Tier 2 support even when the game never binds a VRS image! Accept pre-enabled FSR
                // devices and detect true app-owned VRS attachments dynamically per pass in vkCmdBeginRendering.
                if (existingFsrNode->pipelineFragmentShadingRate &&
                    existingFsrNode->attachmentFragmentShadingRate && appHasFsrExt) {
                    appAlreadyEnabledVrs = true;
                }
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT) {
                appUsesFdm = true;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
                const auto* v13 = reinterpret_cast<const VkPhysicalDeviceVulkan13Features*>(cur);
                if (v13->dynamicRendering) appRequestsDynRender = true;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR) {
                const auto* dr = reinterpret_cast<const VkPhysicalDeviceDynamicRenderingFeaturesKHR*>(cur);
                if (dr->dynamicRendering) appRequestsDynRender = true;
            }
            cur = cur->pNext;
        }
    }

    bool driverSupportsVrs = false;
    bool hwHas4x4 = false;
    if (procAllowed && !appUsesFdm && appRequestsDynRender && inst &&
        inst->EnumDevExts && inst->GetPhysProps2 && inst->GetPhysFeat2 && inst->GetFmtProps) {
        uint32_t cnt = 0u;
        bool hasFsrExtOnDev = false;
        if (inst->EnumDevExts(physicalDevice, nullptr, &cnt, nullptr) == VK_SUCCESS && cnt > 0u) {
            VkExtensionProperties props[512];
            uint32_t q = cnt > 512u ? 512u : cnt;
            inst->EnumDevExts(physicalDevice, nullptr, &q, props);
            for (uint32_t i = 0; i < q; ++i) {
                if (strcmp(props[i].extensionName, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME) == 0) {
                    hasFsrExtOnDev = true;
                    break;
                }
            }
        }
        if (hasFsrExtOnDev) {
            VkPhysicalDeviceFragmentShadingRateFeaturesKHR qFeat{};
            qFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR;
            VkPhysicalDeviceFeatures2 f2{};
            f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            f2.pNext = &qFeat;
            inst->GetPhysFeat2(physicalDevice, &f2);

            VkPhysicalDeviceFragmentShadingRatePropertiesKHR qProps{};
            qProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR;
            VkPhysicalDeviceProperties2 p2{};
            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            p2.pNext = &qProps;
            inst->GetPhysProps2(physicalDevice, &p2);

            VkFormatProperties fmtP{};
            inst->GetFmtProps(physicalDevice, VK_FORMAT_R8_UINT, &fmtP);
            bool fmtOk = (fmtP.optimalTilingFeatures &
                          (VK_FORMAT_FEATURE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR |
                           VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) ==
                         (VK_FORMAT_FEATURE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR |
                          VK_FORMAT_FEATURE_TRANSFER_DST_BIT);

            bool has2x2 = true;
            if (inst->GetShadingRates) {
                has2x2 = false;
                uint32_t rc = 0u;
                if (inst->GetShadingRates(physicalDevice, &rc, nullptr) == VK_SUCCESS && rc > 0u && rc <= 64u) {
                    VkPhysicalDeviceFragmentShadingRateKHR rlist[64]{};
                    for (uint32_t i = 0; i < rc; ++i) {
                        rlist[i].sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_KHR;
                    }
                    if (inst->GetShadingRates(physicalDevice, &rc, rlist) == VK_SUCCESS) {
                        for (uint32_t i = 0; i < rc; ++i) {
                            if (rlist[i].sampleCounts & VK_SAMPLE_COUNT_1_BIT) {
                                if (rlist[i].fragmentSize.width == 2u && rlist[i].fragmentSize.height == 2u) has2x2 = true;
                                if (rlist[i].fragmentSize.width == 4u && rlist[i].fragmentSize.height == 4u) hwHas4x4 = true;
                            }
                        }
                    }
                }
            }
            if (qFeat.attachmentFragmentShadingRate && qFeat.pipelineFragmentShadingRate &&
                qProps.minFragmentShadingRateAttachmentTexelSize.width == kSfFlatVrsTileSize &&
                qProps.minFragmentShadingRateAttachmentTexelSize.height == kSfFlatVrsTileSize &&
                qProps.maxFragmentShadingRateAttachmentTexelSize.width == kSfFlatVrsTileSize &&
                qProps.maxFragmentShadingRateAttachmentTexelSize.height == kSfFlatVrsTileSize &&
                fmtOk && has2x2) {
                driverSupportsVrs = true;
            }
        }
    }

    const char* extList[256] = {};
    VkDeviceCreateInfo modDci = *pCreateInfo;
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR injectedFsr{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR,
        nullptr,
        VK_TRUE,   // pipelineFragmentShadingRate
        VK_FALSE,  // primitiveFragmentShadingRate (unused)
        VK_TRUE    // attachmentFragmentShadingRate
    };
    uint64_t cloneArena[256] = {};
    bool vrsDeviceReady = false;
    bool wantAugment = procAllowed && driverSupportsVrs && !appUsesFdm && !appAlreadyEnabledVrs &&
                       pCreateInfo->enabledExtensionCount < 250u;

    if (procAllowed && driverSupportsVrs && !appUsesFdm && appAlreadyEnabledVrs) {
        // vkd3d-proton already enabled VK_KHR_fragment_shading_rate + attachmentFragmentShadingRate + pipelineFragmentShadingRate!
        vrsDeviceReady = true;
    } else if (wantAugment) {
        uint32_t nExt = pCreateInfo->enabledExtensionCount;
        for (uint32_t i = 0; i < nExt; ++i) extList[i] = pCreateInfo->ppEnabledExtensionNames[i];
        if (inst && inst->apiVersion < VK_API_VERSION_1_2) {
            if (!appHasMultiviewExt) extList[nExt++] = VK_KHR_MULTIVIEW_EXTENSION_NAME;
            if (!appHasCrp2Ext)      extList[nExt++] = VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME;
        }
        if (!appHasFsrExt) extList[nExt++] = VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
        modDci.enabledExtensionCount = nExt;
        modDci.ppEnabledExtensionNames = extList;

        if (!existingFsrNode) {
            injectedFsr.pNext = const_cast<void*>(modDci.pNext);
            modDci.pNext = &injectedFsr;
            vrsDeviceReady = true;
        } else {
            wantAugment = false;
            (void)cloneArena;
        }
    }

    VkResult res = pfnCreate(physicalDevice, wantAugment ? &modDci : pCreateInfo, pAllocator, pDevice);
    if (res != VK_SUCCESS && wantAugment) {
        wantAugment = false;
        vrsDeviceReady = false;
        res = pfnCreate(physicalDevice, pCreateInfo, pAllocator, pDevice);
    }
    if (res != VK_SUCCESS) return res;

    LockGuard lk(gLock);
    void* k = dispatchKey(*pDevice);
    for (uint32_t i = 0; i < kMaxDevices; ++i) {
        if (gDevices[i].key == nullptr || gDevices[i].key == k) {
            DeviceSlot& d = gDevices[i];
            d = DeviceSlot{};
            d.key = k;
            d.device = *pDevice;
            d.physDev = physicalDevice;
            d.inst = inst;
            d.allowedProcess = procAllowed;
            d.vrsCapable = vrsDeviceReady;
            d.applicationVrs = appUsesFdm;
            d.hwHas4x4 = hwHas4x4;
            d.lastCov1x1 = 1.0f;
            strncpy(d.statusReason,
                    !procAllowed ? "process_filtered"
                    : appUsesFdm ? "app_owned_vrs"
                    : vrsDeviceReady ? "ready" : "unsupported_device",
                    sizeof(d.statusReason) - 1);

            if (inst && inst->GetMemProps) inst->GetMemProps(physicalDevice, &d.memProps);
            if (inst && inst->GetPhysProps) {
                VkPhysicalDeviceProperties pp{};
                inst->GetPhysProps(physicalDevice, &pp);
                if (pp.limits.nonCoherentAtomSize > 0u) d.nonCoherentAtomSize = pp.limits.nonCoherentAtomSize;
                if (pp.limits.timestampComputeAndGraphics) d.timestampPeriodNs = pp.limits.timestampPeriod;
            }
            bool anyTsBits = false;
            if (inst && inst->GetQueueProps) {
                uint32_t qfc = 0u;
                inst->GetQueueProps(physicalDevice, &qfc, nullptr);
                if (qfc > 0u && qfc <= 64u) {
                    VkQueueFamilyProperties qfp[64];
                    inst->GetQueueProps(physicalDevice, &qfc, qfp);
                    d.graphicsQueueMask = 0ULL;
                    for (uint32_t qf = 0; qf < qfc; ++qf) {
                        if (qfp[qf].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                            d.graphicsQueueMask |= (1ULL << qf);
                            if (qfp[qf].timestampValidBits >= 32u) anyTsBits = true;
                        }
                    }
                }
            }
            if (!anyTsBits) d.timestampPeriodNs = 0.0f;

            d.gdpa = nextGdpa;
            d.DestroyDevice              = reinterpret_cast<PFN_vkDestroyDevice>(nextGdpa(*pDevice, "vkDestroyDevice"));
            d.CreateGraphicsPipelines    = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(nextGdpa(*pDevice, "vkCreateGraphicsPipelines"));
            d.DestroyPipeline            = reinterpret_cast<PFN_vkDestroyPipeline>(nextGdpa(*pDevice, "vkDestroyPipeline"));
            d.CreateSwapchainKHR         = reinterpret_cast<PFN_vkCreateSwapchainKHR>(nextGdpa(*pDevice, "vkCreateSwapchainKHR"));
            d.DestroySwapchainKHR        = reinterpret_cast<PFN_vkDestroySwapchainKHR>(nextGdpa(*pDevice, "vkDestroySwapchainKHR"));
            d.GetSwapchainImagesKHR      = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(nextGdpa(*pDevice, "vkGetSwapchainImagesKHR"));
            d.QueuePresentKHR            = reinterpret_cast<PFN_vkQueuePresentKHR>(nextGdpa(*pDevice, "vkQueuePresentKHR"));
            d.CreateShaderModule         = reinterpret_cast<PFN_vkCreateShaderModule>(nextGdpa(*pDevice, "vkCreateShaderModule"));
            d.DestroyShaderModule        = reinterpret_cast<PFN_vkDestroyShaderModule>(nextGdpa(*pDevice, "vkDestroyShaderModule"));
            d.CreateDescriptorSetLayout  = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(nextGdpa(*pDevice, "vkCreateDescriptorSetLayout"));
            d.DestroyDescriptorSetLayout = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(nextGdpa(*pDevice, "vkDestroyDescriptorSetLayout"));
            d.CreateDescriptorPool       = reinterpret_cast<PFN_vkCreateDescriptorPool>(nextGdpa(*pDevice, "vkCreateDescriptorPool"));
            d.DestroyDescriptorPool      = reinterpret_cast<PFN_vkDestroyDescriptorPool>(nextGdpa(*pDevice, "vkDestroyDescriptorPool"));
            d.AllocateDescriptorSets     = reinterpret_cast<PFN_vkAllocateDescriptorSets>(nextGdpa(*pDevice, "vkAllocateDescriptorSets"));
            d.UpdateDescriptorSets       = reinterpret_cast<PFN_vkUpdateDescriptorSets>(nextGdpa(*pDevice, "vkUpdateDescriptorSets"));
            d.CreatePipelineLayout       = reinterpret_cast<PFN_vkCreatePipelineLayout>(nextGdpa(*pDevice, "vkCreatePipelineLayout"));
            d.DestroyPipelineLayout      = reinterpret_cast<PFN_vkDestroyPipelineLayout>(nextGdpa(*pDevice, "vkDestroyPipelineLayout"));
            d.CreateQueryPool            = reinterpret_cast<PFN_vkCreateQueryPool>(nextGdpa(*pDevice, "vkCreateQueryPool"));
            d.DestroyQueryPool           = reinterpret_cast<PFN_vkDestroyQueryPool>(nextGdpa(*pDevice, "vkDestroyQueryPool"));
            d.GetQueryPoolResults        = reinterpret_cast<PFN_vkGetQueryPoolResults>(nextGdpa(*pDevice, "vkGetQueryPoolResults"));
            d.CmdResetQueryPool          = reinterpret_cast<PFN_vkCmdResetQueryPool>(nextGdpa(*pDevice, "vkCmdResetQueryPool"));
            d.CmdWriteTimestamp          = reinterpret_cast<PFN_vkCmdWriteTimestamp>(nextGdpa(*pDevice, "vkCmdWriteTimestamp"));
            d.CreateImage                = reinterpret_cast<PFN_vkCreateImage>(nextGdpa(*pDevice, "vkCreateImage"));
            d.DestroyImage               = reinterpret_cast<PFN_vkDestroyImage>(nextGdpa(*pDevice, "vkDestroyImage"));
            d.GetImageMemoryRequirements = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(nextGdpa(*pDevice, "vkGetImageMemoryRequirements"));
            d.CreateImageView            = reinterpret_cast<PFN_vkCreateImageView>(nextGdpa(*pDevice, "vkCreateImageView"));
            d.DestroyImageView           = reinterpret_cast<PFN_vkDestroyImageView>(nextGdpa(*pDevice, "vkDestroyImageView"));
            d.CreateBuffer               = reinterpret_cast<PFN_vkCreateBuffer>(nextGdpa(*pDevice, "vkCreateBuffer"));
            d.DestroyBuffer              = reinterpret_cast<PFN_vkDestroyBuffer>(nextGdpa(*pDevice, "vkDestroyBuffer"));
            d.GetBufferMemoryRequirements= reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(nextGdpa(*pDevice, "vkGetBufferMemoryRequirements"));
            d.AllocateMemory             = reinterpret_cast<PFN_vkAllocateMemory>(nextGdpa(*pDevice, "vkAllocateMemory"));
            d.FreeMemory                 = reinterpret_cast<PFN_vkFreeMemory>(nextGdpa(*pDevice, "vkFreeMemory"));
            d.BindImageMemory            = reinterpret_cast<PFN_vkBindImageMemory>(nextGdpa(*pDevice, "vkBindImageMemory"));
            d.BindBufferMemory           = reinterpret_cast<PFN_vkBindBufferMemory>(nextGdpa(*pDevice, "vkBindBufferMemory"));
            d.MapMemory                  = reinterpret_cast<PFN_vkMapMemory>(nextGdpa(*pDevice, "vkMapMemory"));
            d.UnmapMemory                = reinterpret_cast<PFN_vkUnmapMemory>(nextGdpa(*pDevice, "vkUnmapMemory"));
            d.FlushMappedMemoryRanges    = reinterpret_cast<PFN_vkFlushMappedMemoryRanges>(nextGdpa(*pDevice, "vkFlushMappedMemoryRanges"));
            d.CreateCommandPool          = reinterpret_cast<PFN_vkCreateCommandPool>(nextGdpa(*pDevice, "vkCreateCommandPool"));
            d.DestroyCommandPool         = reinterpret_cast<PFN_vkDestroyCommandPool>(nextGdpa(*pDevice, "vkDestroyCommandPool"));
            d.ResetCommandPool           = reinterpret_cast<PFN_vkResetCommandPool>(nextGdpa(*pDevice, "vkResetCommandPool"));
            d.AllocateCommandBuffers     = reinterpret_cast<PFN_vkAllocateCommandBuffers>(nextGdpa(*pDevice, "vkAllocateCommandBuffers"));
            d.FreeCommandBuffers         = reinterpret_cast<PFN_vkFreeCommandBuffers>(nextGdpa(*pDevice, "vkFreeCommandBuffers"));
            d.BeginCommandBuffer         = reinterpret_cast<PFN_vkBeginCommandBuffer>(nextGdpa(*pDevice, "vkBeginCommandBuffer"));
            d.EndCommandBuffer           = reinterpret_cast<PFN_vkEndCommandBuffer>(nextGdpa(*pDevice, "vkEndCommandBuffer"));
            d.ResetCommandBuffer         = reinterpret_cast<PFN_vkResetCommandBuffer>(nextGdpa(*pDevice, "vkResetCommandBuffer"));
            d.CmdBeginRendering          = reinterpret_cast<PFN_vkCmdBeginRendering>(nextGdpa(*pDevice, "vkCmdBeginRendering"));
            if (!d.CmdBeginRendering) {
                d.CmdBeginRendering      = reinterpret_cast<PFN_vkCmdBeginRendering>(nextGdpa(*pDevice, "vkCmdBeginRenderingKHR"));
            }
            d.CmdEndRendering            = reinterpret_cast<PFN_vkCmdEndRendering>(nextGdpa(*pDevice, "vkCmdEndRendering"));
            if (!d.CmdEndRendering) {
                d.CmdEndRendering        = reinterpret_cast<PFN_vkCmdEndRendering>(nextGdpa(*pDevice, "vkCmdEndRenderingKHR"));
            }
            d.CmdBindPipeline            = reinterpret_cast<PFN_vkCmdBindPipeline>(nextGdpa(*pDevice, "vkCmdBindPipeline"));
            d.CmdBindDescriptorSets      = reinterpret_cast<PFN_vkCmdBindDescriptorSets>(nextGdpa(*pDevice, "vkCmdBindDescriptorSets"));
            d.CmdSetViewport             = reinterpret_cast<PFN_vkCmdSetViewport>(nextGdpa(*pDevice, "vkCmdSetViewport"));
            d.CmdSetScissor              = reinterpret_cast<PFN_vkCmdSetScissor>(nextGdpa(*pDevice, "vkCmdSetScissor"));
            d.CmdDraw                    = reinterpret_cast<PFN_vkCmdDraw>(nextGdpa(*pDevice, "vkCmdDraw"));
            d.CmdBeginRenderPass         = reinterpret_cast<PFN_vkCmdBeginRenderPass>(nextGdpa(*pDevice, "vkCmdBeginRenderPass"));
            d.CmdBeginRenderPass2        = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(nextGdpa(*pDevice, "vkCmdBeginRenderPass2"));
            if (!d.CmdBeginRenderPass2) {
                d.CmdBeginRenderPass2    = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(nextGdpa(*pDevice, "vkCmdBeginRenderPass2KHR"));
            }
            d.CmdPipelineBarrier         = reinterpret_cast<PFN_vkCmdPipelineBarrier>(nextGdpa(*pDevice, "vkCmdPipelineBarrier"));
            d.CmdCopyBufferToImage       = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(nextGdpa(*pDevice, "vkCmdCopyBufferToImage"));
            d.CmdCopyImage               = reinterpret_cast<PFN_vkCmdCopyImage>(nextGdpa(*pDevice, "vkCmdCopyImage"));
            d.CmdCopyImage2              = reinterpret_cast<PFN_vkCmdCopyImage2>(nextGdpa(*pDevice, "vkCmdCopyImage2"));
            if (!d.CmdCopyImage2) {
                d.CmdCopyImage2          = reinterpret_cast<PFN_vkCmdCopyImage2>(nextGdpa(*pDevice, "vkCmdCopyImage2KHR"));
            }
            d.CmdBlitImage               = reinterpret_cast<PFN_vkCmdBlitImage>(nextGdpa(*pDevice, "vkCmdBlitImage"));
            d.CmdBlitImage2              = reinterpret_cast<PFN_vkCmdBlitImage2>(nextGdpa(*pDevice, "vkCmdBlitImage2"));
            if (!d.CmdBlitImage2) {
                d.CmdBlitImage2          = reinterpret_cast<PFN_vkCmdBlitImage2>(nextGdpa(*pDevice, "vkCmdBlitImage2KHR"));
            }
            d.CmdSetFragmentShadingRateKHR = reinterpret_cast<PFN_vkCmdSetFragmentShadingRateKHR>(nextGdpa(*pDevice, "vkCmdSetFragmentShadingRateKHR"));
            d.QueueSubmit                = reinterpret_cast<PFN_vkQueueSubmit>(nextGdpa(*pDevice, "vkQueueSubmit"));
            d.QueueSubmit2               = reinterpret_cast<PFN_vkQueueSubmit2>(nextGdpa(*pDevice, "vkQueueSubmit2"));
            if (!d.QueueSubmit2) {
                d.QueueSubmit2           = reinterpret_cast<PFN_vkQueueSubmit2>(nextGdpa(*pDevice, "vkQueueSubmit2KHR"));
            }

            if (d.allowedProcess && d.timestampPeriodNs > 0.0f &&
                d.CreateQueryPool && d.GetQueryPoolResults && d.CmdResetQueryPool && d.CmdWriteTimestamp) {
                VkQueryPoolCreateInfo qpci{};
                qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
                qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qpci.queryCount = kNumTsPairs * 2u;
                if (d.CreateQueryPool(*pDevice, &qpci, nullptr, &d.tsPool) != VK_SUCCESS) {
                    d.tsPool = VK_NULL_HANDLE;
                }
            }

            if (!d.CmdBeginRendering || !d.CmdPipelineBarrier || !d.CmdCopyBufferToImage ||
                !d.CreateImage || !d.CreateImageView || !d.CreateBuffer || !d.AllocateMemory || !d.MapMemory) {
                d.vrsCapable = false;
                strncpy(d.statusReason, "missing_vk_entrypoints", sizeof(d.statusReason) - 1);
            }
            break;
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyDevice pfn = nullptr;
    char unlinkSess[448] = {};
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroyDevice;
            for (uint32_t i = 0; i < kMaxRateResources; ++i) {
                destroyRateResourceLocked(*d, d->resources[i]);
            }
            for (uint32_t i = 0; i < kMaxSwapImages; ++i) {
                if (d->swapchainDebugViews[i] && d->DestroyImageView) {
                    d->DestroyImageView(device, d->swapchainDebugViews[i], nullptr);
                    d->swapchainDebugViews[i] = VK_NULL_HANDLE;
                }
            }
            if (d->debugPipe && d->DestroyPipeline) d->DestroyPipeline(device, d->debugPipe, nullptr);
            if (d->debugPipeLayout && d->DestroyPipelineLayout) d->DestroyPipelineLayout(device, d->debugPipeLayout, nullptr);
            if (d->debugVertMod && d->DestroyShaderModule) d->DestroyShaderModule(device, d->debugVertMod, nullptr);
            if (d->debugFragMod && d->DestroyShaderModule) d->DestroyShaderModule(device, d->debugFragMod, nullptr);
            if (d->debugDp && d->DestroyDescriptorPool) d->DestroyDescriptorPool(device, d->debugDp, nullptr);
            if (d->debugDsl && d->DestroyDescriptorSetLayout) d->DestroyDescriptorSetLayout(device, d->debugDsl, nullptr);
            if (d->tsPool && d->DestroyQueryPool) d->DestroyQueryPool(device, d->tsPool, nullptr);
            if (d->allowedProcess && gGate.sessPath[0]) {
                memcpy(unlinkSess, gGate.sessPath, sizeof(unlinkSess));
            }
            *d = DeviceSlot{};
        }
    }
    if (unlinkSess[0]) unlink(unlinkSess);
    if (pfn) pfn(device, pAllocator);
}

// Clones pNext chain up to `targetNode` (exclusive) into `arena` so caller structs are NEVER mutated!
static const void* clonePNextPrefixToTarget(
    const void* head, const void* targetNode, uint8_t* arena, size_t arenaCap, size_t& arenaUsed, const void* newTail
) {
    if (head == targetNode) return newTail;
    // Measure known sType struct sizes for prefix nodes commonly placed ahead of Flags2 by DXVK/drivers
    const auto* cur = reinterpret_cast<const VkBaseInStructure*>(head);
    VkBaseOutStructure* clonedHead = nullptr;
    VkBaseOutStructure* clonedPrev = nullptr;
    while (cur && reinterpret_cast<const void*>(cur) != targetNode) {
        size_t sz = 0u;
        switch (cur->sType) {
            case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO:
                sz = sizeof(VkPipelineRenderingCreateInfo); break;
            case VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT:
                sz = sizeof(VkGraphicsPipelineLibraryCreateInfoEXT); break;
            case VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR:
                sz = sizeof(VkPipelineLibraryCreateInfoKHR); break;
            case VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO:
                sz = sizeof(VkPipelineCreationFeedbackCreateInfo); break;
            case VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR:
                sz = sizeof(VkPipelineFragmentShadingRateStateCreateInfoKHR); break;
            case VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT:
                sz = sizeof(VkPipelineRobustnessCreateInfoEXT); break;
            default:
                return nullptr;  // Unknown prefix struct before Flags2 -> abort safe clone
        }
        size_t aligned = (sz + 7u) & ~size_t(7u);
        if (arenaUsed + aligned > arenaCap) return nullptr;
        auto* dst = reinterpret_cast<VkBaseOutStructure*>(arena + arenaUsed);
        arenaUsed += aligned;
        memcpy(dst, cur, sz);
        dst->pNext = nullptr;
        if (!clonedHead) clonedHead = dst;
        if (clonedPrev) clonedPrev->pNext = dst;
        clonedPrev = dst;
        cur = cur->pNext;
    }
    if (reinterpret_cast<const void*>(cur) != targetNode) return nullptr;
    if (clonedPrev) clonedPrev->pNext = reinterpret_cast<VkBaseOutStructure*>(const_cast<void*>(newTail));
    return clonedHead ? reinterpret_cast<const void*>(clonedHead) : newTail;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateGraphicsPipelines(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo* pCreateInfos, const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines
) {
    PFN_vkCreateGraphicsPipelines pfn = nullptr;
    bool transform = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->CreateGraphicsPipelines;
            d->totalPipelines += createInfoCount;
            transform = d->vrsCapable && !d->applicationVrs;
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    if (!transform || createInfoCount == 0u || createInfoCount > 64u || !pCreateInfos) {
        return pfn(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    }

    VkGraphicsPipelineCreateInfo modCis[64];
    VkPipelineFragmentShadingRateStateCreateInfoKHR fsrStates[64];
    VkPipelineCreateFlags2CreateInfoKHR flags2Nodes[64];
    alignas(8) uint8_t prefixArena[8192];
    size_t arenaUsed = 0u;
    uint64_t patchedCnt = 0ULL, gplCnt = 0ULL;
    bool sawGplAny = false;
    bool sawAppVrsConflict = false;

    for (uint32_t i = 0; i < createInfoCount; ++i) {
        const VkGraphicsPipelineCreateInfo& src = pCreateInfos[i];
        modCis[i] = src;

        // Leave legacy VkRenderPass pipelines untouched (we only inject into dynamic rendering!)
        if (src.renderPass != VK_NULL_HANDLE) continue;

        bool hasDynFsrState = false;
        if (src.pDynamicState) {
            for (uint32_t ds = 0; ds < src.pDynamicState->dynamicStateCount; ++ds) {
                if (src.pDynamicState->pDynamicStates[ds] == VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR) {
                    hasDynFsrState = true;
                }
            }
        }

        bool isGplPart = false;
        bool isGplLink = false;
        VkGraphicsPipelineLibraryFlagsEXT gplFlags = 0u;
        const VkPipelineCreateFlags2CreateInfoKHR* origFlags2 = nullptr;
        const VkPipelineFragmentShadingRateStateCreateInfoKHR* origStaticFsr = nullptr;

        const auto* cur = reinterpret_cast<const VkBaseInStructure*>(src.pNext);
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR) {
                origStaticFsr = reinterpret_cast<const VkPipelineFragmentShadingRateStateCreateInfoKHR*>(cur);
            } else if (cur->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) {
                isGplPart = true;
                gplFlags = reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(cur)->flags;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
                const auto* pl = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(cur);
                if (pl->libraryCount > 0u) isGplLink = true;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR) {
                origFlags2 = reinterpret_cast<const VkPipelineCreateFlags2CreateInfoKHR*>(cur);
            }
            cur = cur->pNext;
        }

        VkPipelineCreateFlags effFlags = origFlags2 ? static_cast<VkPipelineCreateFlags>(origFlags2->flags) : src.flags;
        bool isLib = (effFlags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) != 0u;

        bool needStaticFsr = false;
        bool needAttachBit = false;
        if (isGplPart || isLib) {
            sawGplAny = true;
            ++gplCnt;
            if (gplFlags & (VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
                            VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)) {
                needStaticFsr = true;
            }
            if (gplFlags & (VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
                            VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)) {
                needAttachBit = true;
            }
            if (isGplLink && !isLib) {
                needAttachBit = true;
            }
        } else if (isGplLink) {
            sawGplAny = true;
            needAttachBit = true;
        } else {
            // Monolithic dynamic-rendering pipeline
            needStaticFsr = true;
            needAttachBit = true;
        }

        // Prepend default {1,1} + {KEEP, REPLACE} static FSR state whenever caller omitted it (Turnip uses it for GMEM VRS setup),
        // and also upgrade dynamic vkCmdSetFragmentShadingRateKHR({1,1}, {KEEP, KEEP}) calls at record time for vkd3d-proton!
        if (origStaticFsr != nullptr) {
            needStaticFsr = false;
        }
        // Skip cloning Flags2 if vkd3d-proton already set RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR!
        if (needAttachBit && origFlags2 &&
            (origFlags2->flags & VK_PIPELINE_CREATE_2_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR) != 0ULL) {
            needAttachBit = false;
        }

        if (!needStaticFsr && !needAttachBit) {
            ++patchedCnt;
            continue;
        }

        const void* newHead = src.pNext;
        if (needAttachBit) {
            if (origFlags2) {
                flags2Nodes[i] = *origFlags2;
                flags2Nodes[i].flags |= VK_PIPELINE_CREATE_2_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
                const void* cloned = clonePNextPrefixToTarget(
                    src.pNext, origFlags2, prefixArena, sizeof(prefixArena), arenaUsed, &flags2Nodes[i]);
                if (!cloned) {
                    // Cannot safely clone unknown prefix before Flags2 -> disable VRS injection safely!
                    sawAppVrsConflict = true;
                    break;
                }
                newHead = cloned;
            } else {
                modCis[i].flags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
            }
        }
        if (needStaticFsr) {
            fsrStates[i] = {
                VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR,
                const_cast<void*>(newHead),
                {1u, 1u},
                {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR}};
            newHead = &fsrStates[i];
        }
        modCis[i].pNext = newHead;
        ++patchedCnt;
    }

    if (sawAppVrsConflict) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            d->applicationVrs = true;
            d->vrsCapable = false;
            strncpy(d->statusReason, "pipeline_vrs_conflict", sizeof(d->statusReason) - 1);
        }
        return pfn(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    }

    VkResult r = pfn(device, pipelineCache, createInfoCount, modCis, pAllocator, pPipelines);
    if (r != VK_SUCCESS) {
        // Safe fallback to untouched caller pipelines; mark VRS disabled so no incompatible draw can occur!
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            d->vrsCapable = false;
            strncpy(d->statusReason, "pipeline_patch_fallback", sizeof(d->statusReason) - 1);
        }
        return pfn(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    }

    LockGuard lk(gLock);
    DeviceSlot* d = findDeviceLocked(device);
    if (d) {
        d->patchedPipelines += patchedCnt;
        d->gplSubsets += gplCnt;
        if (sawGplAny) d->sawGpl = true;
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain
) {
    PFN_vkCreateSwapchainKHR pfn = nullptr;
    VkPhysicalDevice physDev = VK_NULL_HANDLE;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR pfnSurfCaps = nullptr;
    bool allowed = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->CreateSwapchainKHR;
            physDev = d->physDev;
            allowed = d->allowedProcess;
            if (d->inst) pfnSurfCaps = d->inst->GetSurfCaps;
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;

    // Trim redundant extra FIFO backbuffers (e.g. DXVK's minImageCount+1 = 4) down to surface minimum
    // and ensure COLOR_ATTACHMENT_BIT when supported so Foveal HUD ring works even on Copy/Blit presenters (vkd3d-proton).
    VkSwapchainCreateInfoKHR trimmedSci{};
    const VkSwapchainCreateInfoKHR* useSci = pCreateInfo;
    if (allowed && pCreateInfo && pCreateInfo->surface != VK_NULL_HANDLE &&
        physDev != VK_NULL_HANDLE && pfnSurfCaps) {
        VkSurfaceCapabilitiesKHR caps{};
        if (pfnSurfCaps(physDev, pCreateInfo->surface, &caps) == VK_SUCCESS) {
            trimmedSci = *pCreateInfo;
            bool modified = false;
            if (pCreateInfo->presentMode == VK_PRESENT_MODE_FIFO_KHR && pCreateInfo->minImageCount > 2u) {
                uint32_t targetCount = caps.minImageCount > 2u ? caps.minImageCount : 2u;
                if (caps.maxImageCount > 0u && targetCount > caps.maxImageCount) {
                    targetCount = caps.maxImageCount;
                }
                if (targetCount < pCreateInfo->minImageCount) {
                    trimmedSci.minImageCount = targetCount;
                    modified = true;
                }
            }
            if ((caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
                !(trimmedSci.imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
                trimmedSci.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
                modified = true;
            }
            if (modified) useSci = &trimmedSci;
        }
    }

    VkResult r = pfn(device, useSci, pAllocator, pSwapchain);
    if (r != VK_SUCCESS && useSci != pCreateInfo) {
        useSci = pCreateInfo;
        r = pfn(device, pCreateInfo, pAllocator, pSwapchain);
    }
    if (r != VK_SUCCESS || !pCreateInfo || !pSwapchain) return r;

    uint32_t w = pCreateInfo->imageExtent.width;
    uint32_t h = pCreateInfo->imageExtent.height;
    uint64_t scGen = 0ULL;
    bool doPublish = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d && d->allowedProcess && w >= 320u && h >= 240u) {
            for (uint32_t i = 0; i < kMaxSwapImages; ++i) {
                if (d->swapchainDebugViews[i] && d->DestroyImageView) {
                    d->DestroyImageView(device, d->swapchainDebugViews[i], nullptr);
                    d->swapchainDebugViews[i] = VK_NULL_HANDLE;
                }
            }
            d->swapchainW = w;
            d->swapchainH = h;
            d->swapchainFormat = pCreateInfo->imageFormat;
            d->swapchainGen++;
            d->lastSwapchain = *pSwapchain;
            d->swapchainImgCount = 0u;
            bool canColorAttach = ((useSci->imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u) && d->CreateImageView;
            if (d->GetSwapchainImagesKHR) {
                uint32_t ic = 0u;
                if (d->GetSwapchainImagesKHR(device, *pSwapchain, &ic, nullptr) == VK_SUCCESS && ic > 0u) {
                    if (ic > kMaxSwapImages) ic = kMaxSwapImages;
                    if (d->GetSwapchainImagesKHR(device, *pSwapchain, &ic, d->swapchainImages) == VK_SUCCESS) {
                        d->swapchainImgCount = ic;
                        if (canColorAttach) {
                            for (uint32_t i = 0; i < ic; ++i) {
                                VkImageViewCreateInfo ivci{};
                                ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                                ivci.image = d->swapchainImages[i];
                                ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                                ivci.format = pCreateInfo->imageFormat;
                                ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                                d->CreateImageView(device, &ivci, nullptr, &d->swapchainDebugViews[i]);
                            }
                        }
                    }
                }
            }
            scGen = d->swapchainGen;
            doPublish = true;
        }
    }
    if (doPublish) publishSessionJsonUnlocked(w, h, scGen);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroySwapchainKHR(
    VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroySwapchainKHR pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroySwapchainKHR;
            if (d->lastSwapchain == swapchain) d->lastSwapchain = VK_NULL_HANDLE;
        }
    }
    if (pfn) pfn(device, swapchain, pAllocator);
}

static void harvestSubmittedTimestampsLocked(DeviceSlot& d) {
    if (d.tsPool == VK_NULL_HANDLE || !d.GetQueryPoolResults || d.timestampPeriodNs <= 0.0f) return;
    for (uint32_t p = 0; p < kNumTsPairs; ++p) {
        if (!d.tsSubmitted[p]) continue;
        uint64_t ts[2] = {0ULL, 0ULL};
        VkResult qr = d.GetQueryPoolResults(
            d.device, d.tsPool, p * 2u, 2u, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        if (qr == VK_SUCCESS) {
            d.tsSubmitted[p] = false;
            if (ts[1] > ts[0]) {
                double ms = static_cast<double>(ts[1] - ts[0]) * static_cast<double>(d.timestampPeriodNs) * 1e-6;
                if (ms >= 0.0 && ms < 250.0) d.accumGpuMs += ms;
            }
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
    PFN_vkQueuePresentKHR pfn = nullptr;
    DeviceSlot* devPtr = nullptr;
    uint64_t nowNs = nowMonoNs();
    {
        LockGuard lk(gLock);
        void* k = dispatchKey(queue);
        for (uint32_t i = 0; i < kMaxDevices; ++i) {
            if (gDevices[i].key == k) {
                devPtr = &gDevices[i];
                pfn = devPtr->QueuePresentKHR;
                harvestSubmittedTimestampsLocked(*devPtr);
                devPtr->presentsSinceGpuHarvest++;
                if (devPtr->accumGpuMs > 0.0 && devPtr->presentsSinceGpuHarvest > 0u) {
                    float perFrame = static_cast<float>(devPtr->accumGpuMs / static_cast<double>(devPtr->presentsSinceGpuHarvest));
                    devPtr->frameGpuMs = (devPtr->frameGpuMs <= 0.01f) ? perFrame : (0.25f * perFrame + 0.75f * devPtr->frameGpuMs);
                    devPtr->accumGpuMs = 0.0;
                    devPtr->presentsSinceGpuHarvest = 0u;
                }
                devPtr->presentsInWindow++;
                if (devPtr->lastPresentWindowNs == 0ULL) {
                    devPtr->lastPresentWindowNs = nowNs;
                } else if (nowNs - devPtr->lastPresentWindowNs >= 500000000ULL) {
                    double sec = static_cast<double>(nowNs - devPtr->lastPresentWindowNs) * 1e-9;
                    devPtr->presentFps = static_cast<float>(static_cast<double>(devPtr->presentsInWindow) / sec);
                    devPtr->presentsInWindow = 0u;
                    devPtr->lastPresentWindowNs = nowNs;
                }
                break;
            }
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    if (devPtr) {
        pollLiveConfigIfNeeded(*devPtr, nowNs);
        maybePublishStatusUnlocked(*devPtr, nowNs);
    }
    return pfn(queue, pPresentInfo);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateImage(
    VkDevice device, const VkImageCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkImage* pImage
) {
    PFN_vkCreateImage pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) pfn = d->CreateImage;
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = pfn(device, pCreateInfo, pAllocator, pImage);
    if (r == VK_SUCCESS && pCreateInfo && pImage) {
        uint32_t pubW = 0u, pubH = 0u;
        uint64_t pubGen = 0ULL;
        {
            LockGuard lk(gLock);
            DeviceSlot* d = findDeviceLocked(device);
            if (d && d->allowedProcess) {
                // Also infer target render extent for headless tests that have no VkSwapchainKHR
                if (d->swapchainW == 0u &&
                    (pCreateInfo->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
                    pCreateInfo->extent.width >= 640u && pCreateInfo->extent.height >= 360u &&
                    pCreateInfo->samples == VK_SAMPLE_COUNT_1_BIT && pCreateInfo->arrayLayers == 1u) {
                    const char* testProc = getenv("SF_VR_FLAT_TEST_PROCESS");
                    if (testProc && strcmp(testProc, "1") == 0) {
                        d->swapchainW = pCreateInfo->extent.width;
                        d->swapchainH = pCreateInfo->extent.height;
                        d->swapchainFormat = pCreateInfo->format;
                        if (d->swapchainImgCount < kMaxSwapImages) {
                            uint32_t sIdx = d->swapchainImgCount++;
                            d->swapchainImages[sIdx] = *pImage;
                            if (d->CreateImageView) {
                                VkImageViewCreateInfo ivci{};
                                ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                                ivci.image = *pImage;
                                ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                                ivci.format = pCreateInfo->format;
                                ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                                d->CreateImageView(device, &ivci, nullptr, &d->swapchainDebugViews[sIdx]);
                            }
                        }
                        if (d->swapchainGen == 0ULL) d->swapchainGen = 1ULL;
                        pubW = d->swapchainW;
                        pubH = d->swapchainH;
                        pubGen = d->swapchainGen;
                    }
                } else if (d->swapchainW > 0u &&
                           (pCreateInfo->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
                           pCreateInfo->extent.width == d->swapchainW &&
                           pCreateInfo->extent.height == d->swapchainH &&
                           pCreateInfo->samples == VK_SAMPLE_COUNT_1_BIT && pCreateInfo->arrayLayers == 1u) {
                    const char* testProc = getenv("SF_VR_FLAT_TEST_PROCESS");
                    if (testProc && strcmp(testProc, "1") == 0 && d->swapchainImgCount < kMaxSwapImages) {
                        d->swapchainImages[d->swapchainImgCount++] = *pImage;
                    }
                }
                // Only track render-target / depth images so thousands of D3D12 texture SRVs never evict RTV/DSV metadata!
                if (pCreateInfo->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
                    uint32_t slot = d->imageCursor++ & (kMaxImages - 1u);
                    for (uint32_t i = 0; i < kMaxImages; ++i) {
                        if (d->images[i].image == VK_NULL_HANDLE || d->images[i].image == *pImage) {
                            slot = i;
                            break;
                        }
                    }
                    d->images[slot] = {*pImage, pCreateInfo->extent.width, pCreateInfo->extent.height,
                                       pCreateInfo->mipLevels, pCreateInfo->arrayLayers,
                                       pCreateInfo->samples, pCreateInfo->format};
                }
            }
        }
        if (pubW > 0u) publishSessionJsonUnlocked(pubW, pubH, pubGen);
    }
    return r;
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
            for (uint32_t i = 0; i < kMaxImages; ++i) {
                if (d->images[i].image == image) d->images[i] = ImageMeta{};
            }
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
    VkResult r = pfn(device, pCreateInfo, pAllocator, pView);
    if (r == VK_SUCCESS && pCreateInfo && pView) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d && d->allowedProcess) {
            uint32_t w = 0u, h = 0u;
            VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
            bool isSwap = false;
            bool isTrackedRt = false;
            for (uint32_t s = 0; s < d->swapchainImgCount; ++s) {
                if (d->swapchainImages[s] == pCreateInfo->image) {
                    isSwap = true;
                    isTrackedRt = true;
                    w = d->swapchainW;
                    h = d->swapchainH;
                    break;
                }
            }
            for (uint32_t i = 0; i < kMaxImages; ++i) {
                if (d->images[i].image == pCreateInfo->image) {
                    isTrackedRt = true;
                    w = d->images[i].width;
                    h = d->images[i].height;
                    samples = d->images[i].samples;
                    break;
                }
            }
            if (isTrackedRt) {
                uint32_t slot = d->viewCursor++ & (kMaxImageViews - 1u);
                for (uint32_t i = 0; i < kMaxImageViews; ++i) {
                    if (d->views[i].view == VK_NULL_HANDLE || d->views[i].view == *pView) {
                        slot = i;
                        break;
                    }
                }
                d->views[slot] = {
                    *pView,
                    pCreateInfo->image,
                    pCreateInfo->viewType,
                    pCreateInfo->format,
                    isSwap,
                    pCreateInfo->subresourceRange.baseMipLevel,
                    pCreateInfo->subresourceRange.levelCount,
                    pCreateInfo->subresourceRange.baseArrayLayer,
                    pCreateInfo->subresourceRange.layerCount,
                    w,
                    h,
                    samples,
                };
            }
        }
    }
    return r;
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
            for (uint32_t i = 0; i < kMaxImageViews; ++i) {
                if (d->views[i].view == imageView) d->views[i] = ViewMeta{};
            }
        }
    }
    if (pfn) pfn(device, imageView, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateCommandPool(
    VkDevice device, const VkCommandPoolCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkCommandPool* pCommandPool
) {
    PFN_vkCreateCommandPool pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) pfn = d->CreateCommandPool;
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = pfn(device, pCreateInfo, pAllocator, pCommandPool);
    if (r == VK_SUCCESS && pCreateInfo && pCommandPool) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d && d->allowedProcess) {
            bool gfx = (pCreateInfo->queueFamilyIndex < 64u) &&
                       ((d->graphicsQueueMask & (1ULL << pCreateInfo->queueFamilyIndex)) != 0ULL);
            for (uint32_t i = 0; i < kMaxCmdPools; ++i) {
                if (d->pools[i].pool == VK_NULL_HANDLE || d->pools[i].pool == *pCommandPool) {
                    d->pools[i] = {*pCommandPool, gfx};
                    break;
                }
            }
        }
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_ResetCommandPool(
    VkDevice device, VkCommandPool commandPool, VkCommandPoolResetFlags flags
) {
    PFN_vkResetCommandPool pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->ResetCommandPool;
            for (uint32_t i = 0; i < kMaxCmdBuffers; ++i) {
                if (d->cbs[i].pool == commandPool) {
                    releaseCmdBufResourceLocked(*d, d->cbs[i]);
                    d->cbs[i].recording = false;
                }
            }
        }
    }
    return pfn ? pfn(device, commandPool, flags) : VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyCommandPool(
    VkDevice device, VkCommandPool commandPool, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroyCommandPool pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroyCommandPool;
            for (uint32_t i = 0; i < kMaxCmdBuffers; ++i) {
                if (d->cbs[i].pool == commandPool) {
                    releaseCmdBufResourceLocked(*d, d->cbs[i]);
                    d->cbs[i] = CmdBufMeta{};
                }
            }
            for (uint32_t i = 0; i < kMaxCmdPools; ++i) {
                if (d->pools[i].pool == commandPool) d->pools[i] = CmdPoolMeta{};
            }
        }
    }
    if (pfn) pfn(device, commandPool, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_AllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCommandBuffers
) {
    PFN_vkAllocateCommandBuffers pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) pfn = d->AllocateCommandBuffers;
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = pfn(device, pAllocateInfo, pCommandBuffers);
    if (r == VK_SUCCESS && pAllocateInfo && pCommandBuffers) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d && d->allowedProcess) {
            bool gfx = true;
            for (uint32_t p = 0; p < kMaxCmdPools; ++p) {
                if (d->pools[p].pool == pAllocateInfo->commandPool) {
                    gfx = d->pools[p].graphicsCapable;
                    break;
                }
            }
            bool isPrim = (pAllocateInfo->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY) && gfx;
            for (uint32_t c = 0; c < pAllocateInfo->commandBufferCount; ++c) {
                VkCommandBuffer cb = pCommandBuffers[c];
                for (uint32_t i = 0; i < kMaxCmdBuffers; ++i) {
                    if (d->cbs[i].cb == VK_NULL_HANDLE || d->cbs[i].cb == cb) {
                        CmdBufMeta m{};
                        m.key = dispatchKey(cb);
                        m.cb = cb;
                        m.pool = pAllocateInfo->commandPool;
                        m.isPrimary = isPrim;
                        d->cbs[i] = m;
                        break;
                    }
                }
            }
        }
    }
    return r;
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
                for (uint32_t c = 0; c < commandBufferCount; ++c) {
                    CmdBufMeta* cbm = findCmdBufLocked(*d, pCommandBuffers[c]);
                    if (cbm) {
                        releaseCmdBufResourceLocked(*d, *cbm);
                        *cbm = CmdBufMeta{};
                    }
                }
            }
        }
    }
    if (pfn) pfn(device, commandPool, commandBufferCount, pCommandBuffers);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_ResetCommandBuffer(
    VkCommandBuffer commandBuffer, VkCommandBufferResetFlags flags
) {
    PFN_vkResetCommandBuffer pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->ResetCommandBuffer;
            CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
            if (cbm) {
                releaseCmdBufResourceLocked(*d, *cbm);
                cbm->recording = false;
            }
        }
    }
    return pfn ? pfn(commandBuffer, flags) : VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_BeginCommandBuffer(
    VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo* pBeginInfo
) {
    PFN_vkBeginCommandBuffer pfn = nullptr;
    PFN_vkCmdResetQueryPool pfnResetQ = nullptr;
    PFN_vkCmdWriteTimestamp pfnWriteTs = nullptr;
    VkQueryPool qpool = VK_NULL_HANDLE;
    int32_t tsSlot = -1;
    DeviceSlot* dPtr = nullptr;
    {
        LockGuard lk(gLock);
        dPtr = findDeviceLocked(commandBuffer);
        if (dPtr) {
            pfn = dPtr->BeginCommandBuffer;
            CmdBufMeta* cbm = findCmdBufLocked(*dPtr, commandBuffer);
            if (cbm) {
                // Implicit reset of prior recording on this command buffer
                releaseCmdBufResourceLocked(*dPtr, *cbm);
                cbm->recording = true;
                cbm->recordingGen++;
                cbm->tsPairSlot = -1;
                VkCommandBufferUsageFlags u = pBeginInfo ? pBeginInfo->flags : 0u;
                // Accept both ONE_TIME_SUBMIT (DXVK) and flags=0 reusable non-simultaneous CBs (vkd3d-proton D3D12)!
                cbm->oneTimeSubmit = ((u & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) == 0u);
                if (dPtr->allowedProcess && cbm->isPrimary && cbm->oneTimeSubmit && dPtr->tsPool != VK_NULL_HANDLE) {
                    harvestSubmittedTimestampsLocked(*dPtr);
                    uint32_t cand = dPtr->nextTsPair & (kNumTsPairs - 1u);
                    if (!dPtr->tsSubmitted[cand]) {
                        dPtr->nextTsPair++;
                        cbm->tsPairSlot = static_cast<int32_t>(cand);
                        tsSlot = cbm->tsPairSlot;
                        qpool = dPtr->tsPool;
                        pfnResetQ = dPtr->CmdResetQueryPool;
                        pfnWriteTs = dPtr->CmdWriteTimestamp;
                    }
                }
            }
        }
    }
    if (dPtr) pollLiveConfigIfNeeded(*dPtr, nowMonoNs());
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = pfn(commandBuffer, pBeginInfo);
    if (r == VK_SUCCESS && tsSlot >= 0 && qpool != VK_NULL_HANDLE && pfnResetQ && pfnWriteTs) {
        pfnResetQ(commandBuffer, qpool, static_cast<uint32_t>(tsSlot) * 2u, 2u);
        pfnWriteTs(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, static_cast<uint32_t>(tsSlot) * 2u);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EndCommandBuffer(VkCommandBuffer commandBuffer) {
    PFN_vkEndCommandBuffer pfn = nullptr;
    PFN_vkCmdWriteTimestamp pfnWriteTs = nullptr;
    VkQueryPool qpool = VK_NULL_HANDLE;
    int32_t tsSlot = -1;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->EndCommandBuffer;
            CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
            if (cbm) {
                cbm->recording = false;
                cbm->activeSwapView = VK_NULL_HANDLE;
                if (cbm->tsPairSlot >= 0 && d->tsPool != VK_NULL_HANDLE) {
                    tsSlot = cbm->tsPairSlot;
                    qpool = d->tsPool;
                    pfnWriteTs = d->CmdWriteTimestamp;
                }
            }
        }
    }
    if (tsSlot >= 0 && qpool != VK_NULL_HANDLE && pfnWriteTs) {
        pfnWriteTs(commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, static_cast<uint32_t>(tsSlot) * 2u + 1u);
    }
    return pfn ? pfn(commandBuffer) : VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBeginRenderPass(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, VkSubpassContents contents
) {
    PFN_vkCmdBeginRenderPass pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdBeginRenderPass;
            d->legacyRenderPasses++;
        }
    }
    if (pfn) pfn(commandBuffer, pRenderPassBegin, contents);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBeginRenderPass2(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, const VkSubpassBeginInfo* pSubpassBeginInfo
) {
    PFN_vkCmdBeginRenderPass2 pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdBeginRenderPass2;
            d->legacyRenderPasses++;
        }
    }
    if (pfn) pfn(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
}

static bool ensureDebugRingPipelineLocked(DeviceSlot& d, VkFormat colorFmt) {
    if (colorFmt == VK_FORMAT_UNDEFINED) return false;
    if (!d.CreateShaderModule || !d.CreateDescriptorSetLayout || !d.CreateDescriptorPool ||
        !d.AllocateDescriptorSets || !d.UpdateDescriptorSets || !d.CreatePipelineLayout ||
        !d.CreateGraphicsPipelines || !d.CmdBindPipeline || !d.CmdBindDescriptorSets ||
        !d.CmdSetViewport || !d.CmdSetScissor || !d.CmdDraw || !d.CmdEndRendering) {
        return false;
    }
    if (d.debugPipe != VK_NULL_HANDLE && d.debugPipeFormat == colorFmt) return true;

    if (d.debugDsl == VK_NULL_HANDLE) {
        VkDescriptorSetLayoutBinding b{};
        b.binding = 0u;
        b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        b.descriptorCount = 1u;
        b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo dlci{};
        dlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dlci.bindingCount = 1u;
        dlci.pBindings = &b;
        if (d.CreateDescriptorSetLayout(d.device, &dlci, nullptr, &d.debugDsl) != VK_SUCCESS) return false;
    }
    if (d.debugDp == VK_NULL_HANDLE) {
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kMaxRateResources * 2u};
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = kMaxRateResources * 2u;
        dpci.poolSizeCount = 1u;
        dpci.pPoolSizes = &ps;
        if (d.CreateDescriptorPool(d.device, &dpci, nullptr, &d.debugDp) != VK_SUCCESS) return false;
    }
    if (d.debugPipeLayout == VK_NULL_HANDLE) {
        VkPipelineLayoutCreateInfo plci{};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1u;
        plci.pSetLayouts = &d.debugDsl;
        if (d.CreatePipelineLayout(d.device, &plci, nullptr, &d.debugPipeLayout) != VK_SUCCESS) return false;
    }
    if (d.debugVertMod == VK_NULL_HANDLE) {
        VkShaderModuleCreateInfo smci{};
        smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = sizeof(kUpscaleVertSpv);
        smci.pCode = kUpscaleVertSpv;
        if (d.CreateShaderModule(d.device, &smci, nullptr, &d.debugVertMod) != VK_SUCCESS) return false;
    }
    if (d.debugFragMod == VK_NULL_HANDLE) {
        VkShaderModuleCreateInfo smci{};
        smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = sizeof(kFlatDebugRingFragSpv);
        smci.pCode = kFlatDebugRingFragSpv;
        if (d.CreateShaderModule(d.device, &smci, nullptr, &d.debugFragMod) != VK_SUCCESS) return false;
    }

    if (d.debugPipe != VK_NULL_HANDLE && d.DestroyPipeline) {
        d.DestroyPipeline(d.device, d.debugPipe, nullptr);
        d.debugPipe = VK_NULL_HANDLE;
    }

    VkPipelineRenderingCreateInfo prci{};
    prci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    prci.colorAttachmentCount = 1u;
    prci.pColorAttachmentFormats = &colorFmt;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = d.debugVertMod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = d.debugFragMod;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vis{};
    vis.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ias{};
    ias.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ias.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1u;
    vps.scissorCount = 1u;
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo dss{};
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;

    VkPipelineColorBlendAttachmentState cba{};
    cba.blendEnable = VK_TRUE;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cbs{};
    cbs.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cbs.attachmentCount = 1u;
    cbs.pAttachments = &cba;

    VkDynamicState dynS[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyns{};
    dyns.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyns.dynamicStateCount = 2u;
    dyns.pDynamicStates = dynS;

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.pNext = &prci;
    gpci.stageCount = 2u;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vis;
    gpci.pInputAssemblyState = &ias;
    gpci.pViewportState = &vps;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &dss;
    gpci.pColorBlendState = &cbs;
    gpci.pDynamicState = &dyns;
    gpci.layout = d.debugPipeLayout;

    if (d.CreateGraphicsPipelines(d.device, VK_NULL_HANDLE, 1u, &gpci, nullptr, &d.debugPipe) != VK_SUCCESS) {
        d.debugPipe = VK_NULL_HANDLE;
        return false;
    }
    d.debugPipeFormat = colorFmt;
    return true;
}

static bool ensureResourceDebugDescriptorSetLocked(DeviceSlot& d, FlatRateResource& r) {
    if (r.debugDs != VK_NULL_HANDLE) return true;
    if (!d.debugDp || !d.debugDsl || !d.AllocateDescriptorSets || !d.UpdateDescriptorSets) return false;
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = d.debugDp;
    dsai.descriptorSetCount = 1u;
    dsai.pSetLayouts = &d.debugDsl;
    if (d.AllocateDescriptorSets(d.device, &dsai, &r.debugDs) != VK_SUCCESS) {
        r.debugDs = VK_NULL_HANDLE;
        return false;
    }
    VkDescriptorBufferInfo dbi{};
    dbi.buffer = r.stagingBuf;
    dbi.offset = 0u;
    dbi.range = sizeof(SfFlatDebugRingUniforms);
    VkWriteDescriptorSet wds{};
    wds.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds.dstSet = r.debugDs;
    wds.dstBinding = 0u;
    wds.descriptorCount = 1u;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    wds.pBufferInfo = &dbi;
    d.UpdateDescriptorSets(d.device, 1u, &wds, 0u, nullptr);
    return true;
}
static VKAPI_ATTR void VKAPI_CALL layer_CmdSetFragmentShadingRateKHR(
    VkCommandBuffer commandBuffer, const VkExtent2D* pFragmentSize,
    const VkFragmentShadingRateCombinerOpKHR combinerOps[2]
) {
    PFN_vkCmdSetFragmentShadingRateKHR pfn = nullptr;
    bool upgradeCombiner = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetFragmentShadingRateKHR;
            upgradeCombiner = d->allowedProcess && d->vrsCapable && !d->applicationVrs && d->cfg.enabled &&
                              (d->cfg.mode == SF_FLAT_MODE_NEUTRAL ||
                               d->cfg.mode == SF_FLAT_MODE_FIXED ||
                               d->cfg.mode == SF_FLAT_MODE_THEATER_VRS);
        }
    }
    if (!pfn) return;
    if (upgradeCombiner && pFragmentSize && combinerOps) {
        VkFragmentShadingRateCombinerOpKHR modOps[2] = {combinerOps[0], combinerOps[1]};
        if (pFragmentSize->width == 1u && pFragmentSize->height == 1u &&
            modOps[1] == VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR) {
            // Upgrade vkd3d-proton's default {1,1} + {KEEP, KEEP} so our VRS attachment takes effect on scene passes
            // (passes without a VRS attachment automatically evaluate attachment rate as {1,1} per Vulkan spec!).
            modOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR;
        } else if ((pFragmentSize->width > 1u || pFragmentSize->height > 1u) &&
                   modOps[1] == VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR) {
            modOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_MAX_KHR;
        }
        pfn(commandBuffer, pFragmentSize, modOps);
        return;
    }
    pfn(commandBuffer, pFragmentSize, combinerOps);
}

static void maybeDrawDebugRingOnTransferredSwapchain(
    VkCommandBuffer commandBuffer, VkImage dstImage, VkImageLayout dstImageLayout
) {
    PFN_vkCmdBeginRendering pfnBegin = nullptr;
    PFN_vkCmdEndRendering pfnEnd = nullptr;
    PFN_vkCmdPipelineBarrier pfnBar = nullptr;
    PFN_vkCmdBindPipeline pfnBindPipe = nullptr;
    PFN_vkCmdBindDescriptorSets pfnBindDs = nullptr;
    PFN_vkCmdSetViewport pfnSetVp = nullptr;
    PFN_vkCmdSetScissor pfnSetSc = nullptr;
    PFN_vkCmdDraw pfnDraw = nullptr;
    VkPipeline dbgPipe = VK_NULL_HANDLE;
    VkPipelineLayout dbgLayout = VK_NULL_HANDLE;
    VkDescriptorSet dbgDs = VK_NULL_HANDLE;
    VkImageView swapView = VK_NULL_HANDLE;
    uint32_t swapW = 0u, swapH = 0u;

    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (!d || !d->allowedProcess || !d->cfg.enabled || !d->cfg.debug) return;
        CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
        if (!cbm || !cbm->isPrimary || !cbm->recording || !cbm->oneTimeSubmit || cbm->drewDebugRing) return;

        int32_t sIdx = -1;
        for (uint32_t i = 0; i < d->swapchainImgCount; ++i) {
            if (d->swapchainImages[i] == dstImage && d->swapchainDebugViews[i] != VK_NULL_HANDLE) {
                sIdx = static_cast<int32_t>(i);
                break;
            }
        }
        if (sIdx < 0 || !ensureDebugRingPipelineLocked(*d, d->swapchainFormat)) return;

        int32_t rIdx = acquireRateResourceLocked(*d, *cbm, d->swapchainW, d->swapchainH);
        if (rIdx < 0 || static_cast<uint32_t>(rIdx) >= kMaxRateResources ||
            !ensureResourceDebugDescriptorSetLocked(*d, d->resources[rIdx])) {
            return;
        }
        FlatRateResource& res = d->resources[rIdx];
        res.needDebugUbo = true;
        cbm->drewDebugRing = true;
        d->debugRingDraws++;
        pfnBegin = d->CmdBeginRendering;
        pfnEnd = d->CmdEndRendering;
        pfnBar = d->CmdPipelineBarrier;
        pfnBindPipe = d->CmdBindPipeline;
        pfnBindDs = d->CmdBindDescriptorSets;
        pfnSetVp = d->CmdSetViewport;
        pfnSetSc = d->CmdSetScissor;
        pfnDraw = d->CmdDraw;
        dbgPipe = d->debugPipe;
        dbgLayout = d->debugPipeLayout;
        dbgDs = res.debugDs;
        swapView = d->swapchainDebugViews[sIdx];
        swapW = d->swapchainW;
        swapH = d->swapchainH;
    }

    if (swapView == VK_NULL_HANDLE || !pfnBegin || !pfnEnd || !pfnBar || !pfnBindPipe ||
        !pfnBindDs || !pfnSetVp || !pfnSetSc || !pfnDraw) {
        return;
    }

    VkImageMemoryBarrier toCol{};
    toCol.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toCol.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toCol.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    toCol.oldLayout = dstImageLayout;
    toCol.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    toCol.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toCol.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toCol.image = dstImage;
    toCol.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    pfnBar(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
           0u, 0u, nullptr, 0u, nullptr, 1u, &toCol);

    VkRenderingAttachmentInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    cai.imageView = swapView;
    cai.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    cai.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    cai.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = {{0, 0}, {swapW, swapH}};
    ri.layerCount = 1u;
    ri.colorAttachmentCount = 1u;
    ri.pColorAttachments = &cai;

    pfnBegin(commandBuffer, &ri);
    pfnBindPipe(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, dbgPipe);
    pfnBindDs(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, dbgLayout, 0u, 1u, &dbgDs, 0u, nullptr);
    VkViewport vp{0.0f, 0.0f, static_cast<float>(swapW), static_cast<float>(swapH), 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, {swapW, swapH}};
    pfnSetVp(commandBuffer, 0u, 1u, &vp);
    pfnSetSc(commandBuffer, 0u, 1u, &sc);
    pfnDraw(commandBuffer, 3u, 1u, 0u, 0u);
    pfnEnd(commandBuffer);

    VkImageMemoryBarrier restore{};
    restore.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    restore.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    restore.dstAccessMask = (dstImageLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) ? VK_ACCESS_TRANSFER_WRITE_BIT : 0u;
    restore.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    restore.newLayout = dstImageLayout;
    restore.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    restore.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    restore.image = dstImage;
    restore.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    pfnBar(commandBuffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
           0u, 0u, nullptr, 0u, nullptr, 1u, &restore);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdCopyImage(
    VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout,
    VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageCopy* pRegions
) {
    PFN_vkCmdCopyImage pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) pfn = d->CmdCopyImage;
    }
    if (!pfn) return;
    pfn(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
    maybeDrawDebugRingOnTransferredSwapchain(commandBuffer, dstImage, dstImageLayout);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdCopyImage2(
    VkCommandBuffer commandBuffer, const VkCopyImageInfo2* pCopyImageInfo
) {
    PFN_vkCmdCopyImage2 pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) pfn = d->CmdCopyImage2;
    }
    if (!pfn || !pCopyImageInfo) return;
    pfn(commandBuffer, pCopyImageInfo);
    maybeDrawDebugRingOnTransferredSwapchain(commandBuffer, pCopyImageInfo->dstImage, pCopyImageInfo->dstImageLayout);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBlitImage(
    VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout,
    VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageBlit* pRegions, VkFilter filter
) {
    PFN_vkCmdBlitImage pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) pfn = d->CmdBlitImage;
    }
    if (!pfn) return;
    pfn(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, filter);
    maybeDrawDebugRingOnTransferredSwapchain(commandBuffer, dstImage, dstImageLayout);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBlitImage2(
    VkCommandBuffer commandBuffer, const VkBlitImageInfo2* pBlitImageInfo
) {
    PFN_vkCmdBlitImage2 pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) pfn = d->CmdBlitImage2;
    }
    if (!pfn || !pBlitImageInfo) return;
    pfn(commandBuffer, pBlitImageInfo);
    maybeDrawDebugRingOnTransferredSwapchain(commandBuffer, pBlitImageInfo->dstImage, pBlitImageInfo->dstImageLayout);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBeginRendering(
    VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo
) {
    PFN_vkCmdBeginRendering pfnBegin = nullptr;
    PFN_vkCmdPipelineBarrier pfnBar = nullptr;
    PFN_vkCmdCopyBufferToImage pfnCopy = nullptr;
    PFN_vkCmdSetFragmentShadingRateKHR pfnSetFsr = nullptr;
    VkImage rateImg = VK_NULL_HANDLE;
    VkImageView rateView = VK_NULL_HANDLE;
    VkBuffer stageBuf = VK_NULL_HANDLE;
    uint32_t rateW = 0u, rateH = 0u;
    bool needUploadBarriers = false;

    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (!d) return;
        pfnBegin = d->CmdBeginRendering;
        pfnBar = d->CmdPipelineBarrier;
        pfnCopy = d->CmdCopyBufferToImage;
        pfnSetFsr = d->CmdSetFragmentShadingRateKHR;
        if (!pRenderingInfo || !d->allowedProcess) {
            // Fast exit outside lock below
        } else {
            d->renderingInstances++;
            if (pRenderingInfo->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) {
                d->secondaryInstances++;
            }

            CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
            if (cbm) {
                cbm->activeSwapView = VK_NULL_HANDLE;
                if (cbm->isPrimary && cbm->recording && cbm->oneTimeSubmit && !cbm->drewDebugRing &&
                    d->cfg.enabled && d->cfg.debug &&
                    pRenderingInfo->colorAttachmentCount == 1u &&
                    pRenderingInfo->pColorAttachments != nullptr &&
                    pRenderingInfo->pColorAttachments[0].imageView != VK_NULL_HANDLE &&
                    pRenderingInfo->pColorAttachments[0].storeOp == VK_ATTACHMENT_STORE_OP_STORE &&
                    pRenderingInfo->renderArea.offset.x == 0 &&
                    pRenderingInfo->renderArea.offset.y == 0 &&
                    pRenderingInfo->renderArea.extent.width == d->swapchainW &&
                    pRenderingInfo->renderArea.extent.height == d->swapchainH) {
                    const ViewMeta* svm = findViewLocked(*d, pRenderingInfo->pColorAttachments[0].imageView);
                    if (svm && svm->isSwapchain && svm->samples == VK_SAMPLE_COUNT_1_BIT) {
                        cbm->activeSwapView = svm->view;
                        cbm->activeSwapImage = svm->image;
                        cbm->activeSwapFormat = (svm->format != VK_FORMAT_UNDEFINED) ? svm->format : d->swapchainFormat;
                        cbm->activeSwapLayout = pRenderingInfo->pColorAttachments[0].imageLayout;
                        cbm->activeSwapW = d->swapchainW;
                        cbm->activeSwapH = d->swapchainH;
                    }
                }
            }

            // Conservative scene pass eligibility check (supports DXVK + vkd3d-proton SUSPENDING/RESUMING + 50..200% render scale)
            bool pNextClean = (pRenderingInfo->pNext == nullptr);
            if (pRenderingInfo->pNext != nullptr) {
                const auto* rn = reinterpret_cast<const VkBaseInStructure*>(pRenderingInfo->pNext);
                if (rn->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR) {
                    const auto* rfsr = reinterpret_cast<const VkRenderingFragmentShadingRateAttachmentInfoKHR*>(rn);
                    if (rfsr->imageView != VK_NULL_HANDLE) {
                        d->applicationVrs = true;
                        strncpy(d->statusReason, "app_owned_vrs", sizeof(d->statusReason) - 1);
                    } else if (rn->pNext == nullptr) {
                        pNextClean = true;
                    }
                }
            }

            const uint32_t extW = pRenderingInfo->renderArea.extent.width;
            const uint32_t extH = pRenderingInfo->renderArea.extent.height;
            bool extentMatchesScene = false;
            if (d->swapchainW >= 640u && d->swapchainH >= 360u &&
                extW >= (d->swapchainW / 2u) && extW <= (d->swapchainW * 2u) &&
                extH >= (d->swapchainH / 2u) && extH <= (d->swapchainH * 2u)) {
                uint64_t lhs = static_cast<uint64_t>(extW) * static_cast<uint64_t>(d->swapchainH);
                uint64_t rhs = static_cast<uint64_t>(extH) * static_cast<uint64_t>(d->swapchainW);
                uint64_t diff = (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
                extentMatchesScene = (diff * 16ULL <= lhs);  // Aspect ratio within <= 6.25% (rejects square shadow maps!)
            }

            const VkRenderingFlags allowedFlags =
                VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT |
                VK_RENDERING_SUSPENDING_BIT |
                VK_RENDERING_RESUMING_BIT;
            const bool isResuming   = (pRenderingInfo->flags & VK_RENDERING_RESUMING_BIT) != 0u;
            const bool isSuspending = (pRenderingInfo->flags & VK_RENDERING_SUSPENDING_BIT) != 0u;

            auto isSingle2DView = [](const ViewMeta* vm) -> bool {
                if (!vm) return false;
                if (vm->type != VK_IMAGE_VIEW_TYPE_2D && vm->type != VK_IMAGE_VIEW_TYPE_2D_ARRAY) return false;
                if (vm->samples != VK_SAMPLE_COUNT_1_BIT || vm->baseMip != 0u) return false;
                if (vm->layerCount != 1u && vm->layerCount != VK_REMAINING_ARRAY_LAYERS) return false;
                return true;
            };
            auto isHdrSceneFloatFormat = [](VkFormat fmt) -> bool {
                switch (fmt) {
                    case VK_FORMAT_R16_SFLOAT:
                    case VK_FORMAT_R16G16_SFLOAT:
                    case VK_FORMAT_R16G16B16_SFLOAT:
                    case VK_FORMAT_R16G16B16A16_SFLOAT:
                    case VK_FORMAT_R32_SFLOAT:
                    case VK_FORMAT_R32G32_SFLOAT:
                    case VK_FORMAT_R32G32B32A32_SFLOAT:
                    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
                    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
                        return true;
                    default:
                        return false;
                }
            };

            bool hasValidDepth = (pRenderingInfo->pDepthAttachment != nullptr &&
                                  pRenderingInfo->pDepthAttachment->imageView != VK_NULL_HANDLE &&
                                  pRenderingInfo->pDepthAttachment->resolveMode == VK_RESOLVE_MODE_NONE);
            // Also include offscreen floating-point HDR scene passes (UE4/UE5 Deferred Lighting, SSR, SSAO,
            // Volumetric Clouds/Fog, Sky Atmosphere) while keeping 8-bit/10-bit UNORM/SRGB & swapchain UI at 1x1!
            bool isHdrOffscreenScene = false;
            if (!hasValidDepth && pRenderingInfo->pStencilAttachment == nullptr &&
                pRenderingInfo->colorAttachmentCount >= 1u && pRenderingInfo->pColorAttachments != nullptr &&
                pRenderingInfo->pColorAttachments[0].imageView != VK_NULL_HANDLE &&
                pRenderingInfo->pColorAttachments[0].resolveMode == VK_RESOLVE_MODE_NONE) {
                const ViewMeta* cvm0 = findViewLocked(*d, pRenderingInfo->pColorAttachments[0].imageView);
                if (cvm0 && !cvm0->isSwapchain && isSingle2DView(cvm0) && isHdrSceneFloatFormat(cvm0->format)) {
                    isHdrOffscreenScene = true;
                }
            }
            bool flagsClean = (pRenderingInfo->flags & ~allowedFlags) == 0u;

            if (!hasValidDepth && !isHdrOffscreenScene) d->rejNoDepth++;
            else if (!extentMatchesScene || pRenderingInfo->renderArea.offset.x != 0 || pRenderingInfo->renderArea.offset.y != 0) d->rejExtent++;
            else if (!flagsClean) d->rejFlags++;
            else if (!pNextClean) d->rejPNext++;

            bool ok = d->vrsCapable && !d->applicationVrs &&
                      pNextClean &&
                      flagsClean &&
                      pRenderingInfo->renderArea.offset.x == 0 &&
                      pRenderingInfo->renderArea.offset.y == 0 &&
                      extentMatchesScene &&
                      pRenderingInfo->layerCount == 1u &&
                      pRenderingInfo->viewMask == 0u &&
                      pRenderingInfo->colorAttachmentCount >= 1u &&
                      pRenderingInfo->pColorAttachments != nullptr &&
                      (hasValidDepth || isHdrOffscreenScene);

            if (ok) {
                if (hasValidDepth) {
                    const ViewMeta* dvm = findViewLocked(*d, pRenderingInfo->pDepthAttachment->imageView);
                    if (!isSingle2DView(dvm)) {
                        ok = false;
                        d->rejView++;
                    }
                }
                for (uint32_t c = 0; ok && c < pRenderingInfo->colorAttachmentCount; ++c) {
                    const VkRenderingAttachmentInfo& ca = pRenderingInfo->pColorAttachments[c];
                    if (ca.imageView == VK_NULL_HANDLE) continue;
                    if (ca.resolveMode != VK_RESOLVE_MODE_NONE) { ok = false; d->rejView++; break; }
                    const ViewMeta* cvm = findViewLocked(*d, ca.imageView);
                    if (!isSingle2DView(cvm)) {
                        ok = false;
                        d->rejView++;
                        break;
                    }
                }
            }

            if (ok) {
                if (!cbm || !cbm->isPrimary || !cbm->recording || !cbm->oneTimeSubmit) {
                    ok = false;
                } else {
                    d->lastSceneW = extW;
                    d->lastSceneH = extH;
                    d->candidateInstances++;
                    bool activeInject = d->cfg.enabled &&
                                        (d->cfg.mode == SF_FLAT_MODE_NEUTRAL ||
                                         d->cfg.mode == SF_FLAT_MODE_FIXED ||
                                         d->cfg.mode == SF_FLAT_MODE_THEATER_VRS);
                    if (activeInject) {
                        if (isResuming) {
                            int32_t sIdx = d->suspendedResIdx;
                            if (sIdx >= 0 && static_cast<uint32_t>(sIdx) < kMaxRateResources &&
                                d->resources[sIdx].allocated &&
                                d->resources[sIdx].renderW == extW &&
                                d->resources[sIdx].renderH == extH) {
                                rateView = d->resources[sIdx].view;
                                needUploadBarriers = false;
                                d->selectedInstances++;
                                strncpy(d->statusReason, "active", sizeof(d->statusReason) - 1);
                            }
                            if (!isSuspending) {
                                d->suspendedResIdx = -1;
                            }
                        } else {
                            int32_t rIdx = acquireRateResourceLocked(*d, *cbm, extW, extH);
                            if (rIdx >= 0 && static_cast<uint32_t>(rIdx) < kMaxRateResources) {
                                FlatRateResource& res = d->resources[rIdx];
                                if (!res.needVrsMap) {
                                    res.needVrsMap = true;
                                    rateImg = res.image;
                                    stageBuf = res.stagingBuf;
                                    rateW = res.rateW;
                                    rateH = res.rateH;
                                    needUploadBarriers = true;
                                }
                                rateView = res.view;
                                if (isSuspending) d->suspendedResIdx = rIdx;
                                else d->suspendedResIdx = -1;
                                d->selectedInstances++;
                                strncpy(d->statusReason, "active", sizeof(d->statusReason) - 1);
                            }
                        }
                    } else if (d->cfg.enabled && d->cfg.mode == SF_FLAT_MODE_OBSERVE) {
                        d->suspendedResIdx = -1;
                        strncpy(d->statusReason, "observing", sizeof(d->statusReason) - 1);
                    } else {
                        d->suspendedResIdx = -1;
                        strncpy(d->statusReason, "disabled", sizeof(d->statusReason) - 1);
                    }
                }
            } else if (!isResuming) {
                d->suspendedResIdx = -1;
            }
        }
    }

    if (!pfnBegin) return;
    if (rateView == VK_NULL_HANDLE) {
        pfnBegin(commandBuffer, pRenderingInfo);
        return;
    }

    if (needUploadBarriers && pfnBar && pfnCopy) {
        VkImageMemoryBarrier toDst{};
        toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toDst.srcAccessMask = 0u;
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = rateImg;
        toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        pfnBar(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               0u, 0u, nullptr, 0u, nullptr, 1u, &toDst);

        VkBufferImageCopy bic{};
        bic.bufferOffset = kDebugUboStride;
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        bic.imageExtent = {rateW, rateH, 1u};
        pfnCopy(commandBuffer, stageBuf, rateImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);

        VkImageMemoryBarrier toFsr{};
        toFsr.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toFsr.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toFsr.dstAccessMask = VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR;
        toFsr.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toFsr.newLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        toFsr.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toFsr.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toFsr.image = rateImg;
        toFsr.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        pfnBar(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR,
               0u, 0u, nullptr, 0u, nullptr, 1u, &toFsr);
    }

    if (pfnSetFsr) {
        const VkExtent2D kOneByOne{1u, 1u};
        const VkFragmentShadingRateCombinerOpKHR kOps[2] = {
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR,
        };
        pfnSetFsr(commandBuffer, &kOneByOne, kOps);
    }

    VkRenderingFragmentShadingRateAttachmentInfoKHR fsrAtt{
        VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR,
        nullptr,
        rateView,
        VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
        {kSfFlatVrsTileSize, kSfFlatVrsTileSize}};
    VkRenderingInfo modRi = *pRenderingInfo;
    modRi.pNext = &fsrAtt;
    pfnBegin(commandBuffer, &modRi);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdEndRendering(VkCommandBuffer commandBuffer) {
    PFN_vkCmdEndRendering pfnEnd = nullptr;
    PFN_vkCmdBeginRendering pfnBegin = nullptr;
    PFN_vkCmdPipelineBarrier pfnBar = nullptr;
    PFN_vkCmdBindPipeline pfnBindPipe = nullptr;
    PFN_vkCmdBindDescriptorSets pfnBindDs = nullptr;
    PFN_vkCmdSetViewport pfnSetVp = nullptr;
    PFN_vkCmdSetScissor pfnSetSc = nullptr;
    PFN_vkCmdDraw pfnDraw = nullptr;
    VkPipeline dbgPipe = VK_NULL_HANDLE;
    VkPipelineLayout dbgLayout = VK_NULL_HANDLE;
    VkDescriptorSet dbgDs = VK_NULL_HANDLE;
    VkImage swapImg = VK_NULL_HANDLE;
    VkImageView swapView = VK_NULL_HANDLE;
    VkImageLayout swapLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t swapW = 0u, swapH = 0u;

    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (!d) return;
        pfnEnd = d->CmdEndRendering;
        if (d->allowedProcess) {
            CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
            if (cbm && cbm->activeSwapView != VK_NULL_HANDLE) {
                VkImageView sv = cbm->activeSwapView;
                VkImage si = cbm->activeSwapImage;
                VkFormat sf = cbm->activeSwapFormat;
                VkImageLayout sl = cbm->activeSwapLayout;
                uint32_t sw = cbm->activeSwapW;
                uint32_t sh = cbm->activeSwapH;
                cbm->activeSwapView = VK_NULL_HANDLE;

                if (d->cfg.enabled && d->cfg.debug && !cbm->drewDebugRing &&
                    ensureDebugRingPipelineLocked(*d, sf)) {
                    int32_t rIdx = acquireRateResourceLocked(*d, *cbm, sw, sh);
                    if (rIdx >= 0 && static_cast<uint32_t>(rIdx) < kMaxRateResources &&
                        ensureResourceDebugDescriptorSetLocked(*d, d->resources[rIdx])) {
                        FlatRateResource& res = d->resources[rIdx];
                        res.needDebugUbo = true;
                        cbm->drewDebugRing = true;
                        d->debugRingDraws++;
                        pfnBegin = d->CmdBeginRendering;
                        pfnBar = d->CmdPipelineBarrier;
                        pfnBindPipe = d->CmdBindPipeline;
                        pfnBindDs = d->CmdBindDescriptorSets;
                        pfnSetVp = d->CmdSetViewport;
                        pfnSetSc = d->CmdSetScissor;
                        pfnDraw = d->CmdDraw;
                        dbgPipe = d->debugPipe;
                        dbgLayout = d->debugPipeLayout;
                        dbgDs = res.debugDs;
                        swapImg = si;
                        swapView = sv;
                        swapLayout = sl;
                        swapW = sw;
                        swapH = sh;
                    }
                }
            }
        }
    }

    if (!pfnEnd) return;
    pfnEnd(commandBuffer);

    if (swapView != VK_NULL_HANDLE && dbgPipe != VK_NULL_HANDLE && dbgDs != VK_NULL_HANDLE &&
        pfnBegin && pfnBar && pfnBindPipe && pfnBindDs && pfnSetVp && pfnSetSc && pfnDraw) {
        VkImageMemoryBarrier selfBar{};
        selfBar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        selfBar.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        selfBar.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        selfBar.oldLayout = swapLayout;
        selfBar.newLayout = swapLayout;
        selfBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        selfBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        selfBar.image = swapImg;
        selfBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        pfnBar(commandBuffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &selfBar);

        VkRenderingAttachmentInfo cai{};
        cai.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        cai.imageView = swapView;
        cai.imageLayout = swapLayout;
        cai.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        cai.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo ri{};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = {{0, 0}, {swapW, swapH}};
        ri.layerCount = 1u;
        ri.colorAttachmentCount = 1u;
        ri.pColorAttachments = &cai;

        pfnBegin(commandBuffer, &ri);
        pfnBindPipe(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, dbgPipe);
        pfnBindDs(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, dbgLayout, 0u, 1u, &dbgDs, 0u, nullptr);
        VkViewport vp{0.0f, 0.0f, static_cast<float>(swapW), static_cast<float>(swapH), 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {swapW, swapH}};
        pfnSetVp(commandBuffer, 0u, 1u, &vp);
        pfnSetSc(commandBuffer, 0u, 1u, &sc);
        pfnDraw(commandBuffer, 3u, 1u, 0u, 0u);
        pfnEnd(commandBuffer);
    }
}

static void populateOneRateResource(
    DeviceSlot& d, int32_t resIdx, VkCommandBuffer cb, uint64_t submitMonoNs
) {
    uint8_t* mapped = nullptr;
    VkDeviceMemory stageMem = VK_NULL_HANDLE;
    VkDeviceSize allocBytes = 0u;
    bool hostCoherent = true;
    bool needVrsMap = false;
    bool needDebugUbo = false;
    uint32_t renderW = 0u, renderH = 0u, rateW = 0u, rateH = 0u, swapW = 0u, swapH = 0u;
    uint64_t scGen = 0ULL;
    SfFlatConfig cfg{};
    bool hwHas4x4 = false;
    const SfTheaterGazePacket* gazeShm = nullptr;
    uint64_t nonce = 0ULL;
    uint32_t appid = 0u;

    {
        LockGuard lk(gLock);
        if (resIdx < 0 || static_cast<uint32_t>(resIdx) >= kMaxRateResources) return;
        FlatRateResource& r = d.resources[resIdx];
        if (!r.allocated || !r.inUse || r.submitted || r.ownerCb != cb) return;
        r.submitted = true;
        mapped = r.mapped;
        stageMem = r.stagingMem;
        allocBytes = r.allocBytes;
        hostCoherent = r.hostCoherent;
        needVrsMap = r.needVrsMap;
        needDebugUbo = r.needDebugUbo;
        renderW = r.renderW;
        renderH = r.renderH;
        rateW = r.rateW;
        rateH = r.rateH;
        swapW = d.swapchainW > 0u ? d.swapchainW : renderW;
        swapH = d.swapchainH > 0u ? d.swapchainH : renderH;
        scGen = d.swapchainGen;
        cfg = d.cfg;
        hwHas4x4 = d.hwHas4x4;
        gazeShm = gGate.gazeShm;
        nonce = gGate.nonce;
        appid = gGate.appid;
    }
    if (!mapped || rateW == 0u || rateH == 0u) return;

    uint64_t t0 = nowMonoNs();
    SfFlatVrsMapStats stats{};
    bool usedFallBack = false;
    float gazeAgeMs = 0.0f;
    uint8_t* vrsDst = mapped + kDebugUboStride;

    SfTheaterGazePacket pkt{};
    bool validGazePkt = (cfg.mode == SF_FLAT_MODE_THEATER_VRS && cfg.eyetrack && gazeShm &&
                         sfReadTheaterGazePacket(gazeShm, pkt) &&
                         sfValidateTheaterGazePacket(pkt, nonce, appid, swapW, swapH, scGen, submitMonoNs));

    if (needDebugUbo) {
        SfFlatDebugRingUniforms ubo{};
        ubo.uResAndCos[0] = (renderW > 0u) ? (1.0f / static_cast<float>(renderW)) : 0.0f;
        ubo.uResAndCos[1] = (renderH > 0u) ? (1.0f / static_cast<float>(renderH)) : 0.0f;
        ubo.uAxisV[3] = (renderH > 0u) ? (static_cast<float>(renderW) / static_cast<float>(renderH)) : (16.0f / 9.0f);
        ubo.uBaseMinusEye[3] = 0.24f;
        ubo.uAxisU[3] = 0.45f;
        bool show4x4 = (cfg.maxFragment >= 4u && hwHas4x4);
        ubo.uGazeAndMode[3] = show4x4 ? 1.0f : 0.0f;

        if (!cfg.enabled || !cfg.debug || cfg.mode == SF_FLAT_MODE_OFF) {
            ubo.uGazeAndMode[2] = 0.0f;
        } else if (validGazePkt) {
            ubo.uResAndCos[2] = pkt.cosFovea;
            ubo.uResAndCos[3] = pkt.cosMid;
            ubo.uGazeAndMode[0] = pkt.gazeUV[0];
            ubo.uGazeAndMode[1] = pkt.gazeUV[1];
            ubo.uGazeAndMode[2] = 1.0f;  // Live 3D eye-tracked ring + reticle
            ubo.uBaseMinusEye[0] = pkt.screenOrigin[0] - pkt.eyeOrigin[0];
            ubo.uBaseMinusEye[1] = pkt.screenOrigin[1] - pkt.eyeOrigin[1];
            ubo.uBaseMinusEye[2] = pkt.screenOrigin[2] - pkt.eyeOrigin[2];
            ubo.uAxisU[0] = pkt.screenAxisU[0]; ubo.uAxisU[1] = pkt.screenAxisU[1]; ubo.uAxisU[2] = pkt.screenAxisU[2];
            ubo.uAxisV[0] = pkt.screenAxisV[0]; ubo.uAxisV[1] = pkt.screenAxisV[1]; ubo.uAxisV[2] = pkt.screenAxisV[2];
            ubo.uGazeDir[0] = pkt.gazeDirection[0]; ubo.uGazeDir[1] = pkt.gazeDirection[1]; ubo.uGazeDir[2] = pkt.gazeDirection[2];
        } else if (cfg.mode == SF_FLAT_MODE_FIXED) {
            ubo.uGazeAndMode[0] = 0.5f;
            ubo.uGazeAndMode[1] = 0.5f;
            ubo.uGazeAndMode[2] = 2.0f;  // Fixed center test ring
        } else {
            ubo.uGazeAndMode[0] = 0.5f;
            ubo.uGazeAndMode[1] = 0.5f;
            ubo.uGazeAndMode[2] = 3.0f;  // Dashed amber no-eye 1x1 indicator
        }
        memcpy(mapped, &ubo, sizeof(ubo));
    }

    if (needVrsMap) {
        if (!cfg.enabled || cfg.mode == SF_FLAT_MODE_OFF || cfg.mode == SF_FLAT_MODE_NEUTRAL) {
            sfFlatVrsFillNeutral(vrsDst, rateW * rateH, &stats);
        } else if (cfg.mode == SF_FLAT_MODE_FIXED) {
            sfFlatVrsGenerateFixedCenterMap(vrsDst, renderW, renderH, 0.24f, 0.45f,
                                            cfg.maxFragment, hwHas4x4, &stats);
        } else if (cfg.mode == SF_FLAT_MODE_THEATER_VRS) {
            if (validGazePkt) {
                gazeAgeMs = (submitMonoNs > pkt.sampleMonoNs)
                                ? static_cast<float>(static_cast<double>(submitMonoNs - pkt.sampleMonoNs) * 1e-6)
                                : 0.0f;
                uint32_t effMaxFrag = (pkt.maxFragmentSize >= 4u && cfg.maxFragment >= 4u) ? 4u : 2u;
                sfFlatVrsGenerateAngularMap(
                    vrsDst, renderW, renderH,
                    pkt.eyeOrigin, pkt.gazeDirection,
                    pkt.screenOrigin, pkt.screenAxisU, pkt.screenAxisV,
                    pkt.cosFovea, pkt.cosMid, pkt.contentRect,
                    effMaxFrag, hwHas4x4, &stats);
            } else {
                sfFlatVrsFillNeutral(vrsDst, rateW * rateH, &stats);
                usedFallBack = true;
            }
        } else {
            sfFlatVrsFillNeutral(vrsDst, rateW * rateH, &stats);
        }
    }

    if (!hostCoherent && d.FlushMappedMemoryRanges) {
        VkMappedMemoryRange rng{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, stageMem, 0u, allocBytes};
        d.FlushMappedMemoryRanges(d.device, 1u, &rng);
    }
    uint64_t t1 = nowMonoNs();

    if (needVrsMap) {
        LockGuard lk(gLock);
        d.mapUploads++;
        if (usedFallBack) d.neutralFallbacks++;
        if (stats.totalTiles > 0u) {
            float invT = 1.0f / static_cast<float>(stats.totalTiles);
            d.lastCov1x1 = static_cast<float>(stats.tiles1x1) * invT;
            d.lastCov2x2 = static_cast<float>(stats.tiles2x2) * invT;
            d.lastCov4x4 = static_cast<float>(stats.tiles4x4) * invT;
        }
        d.lastCpuMapUs = static_cast<float>(static_cast<double>(t1 - t0) * 1e-3);
        d.lastGazeAgeMs = gazeAgeMs;
        if (usedFallBack && cfg.mode == SF_FLAT_MODE_THEATER_VRS) {
            strncpy(d.statusReason, "gaze_unavailable_1x1", sizeof(d.statusReason) - 1);
        }
    }
}

static void populateSubmittedCmdBufRateMap(DeviceSlot& d, VkCommandBuffer cb, uint64_t submitMonoNs) {
    int32_t idxs[kMaxCbExtents] = {-1, -1, -1, -1};
    {
        LockGuard lk(gLock);
        CmdBufMeta* cbm = findCmdBufLocked(d, cb);
        if (!cbm) return;
        if (cbm->tsPairSlot >= 0 && static_cast<uint32_t>(cbm->tsPairSlot) < kNumTsPairs) {
            d.tsSubmitted[cbm->tsPairSlot] = true;
        }
        for (uint32_t s = 0; s < kMaxCbExtents; ++s) idxs[s] = cbm->boundResIdx[s];
    }
    for (uint32_t s = 0; s < kMaxCbExtents; ++s) {
        if (idxs[s] >= 0) populateOneRateResource(d, idxs[s], cb, submitMonoNs);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence
) {
    PFN_vkQueueSubmit pfn = nullptr;
    DeviceSlot* dPtr = nullptr;
    {
        LockGuard lk(gLock);
        dPtr = findDeviceLocked(queue);
        if (dPtr) pfn = dPtr->QueueSubmit;
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    if (dPtr && dPtr->allowedProcess && pSubmits) {
        uint64_t nowNs = nowMonoNs();
        for (uint32_t s = 0; s < submitCount; ++s) {
            for (uint32_t c = 0; c < pSubmits[s].commandBufferCount; ++c) {
                populateSubmittedCmdBufRateMap(*dPtr, pSubmits[s].pCommandBuffers[c], nowNs);
            }
        }
    }
    return pfn(queue, submitCount, pSubmits, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit2(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, VkFence fence
) {
    PFN_vkQueueSubmit2 pfn = nullptr;
    DeviceSlot* dPtr = nullptr;
    {
        LockGuard lk(gLock);
        dPtr = findDeviceLocked(queue);
        if (dPtr) pfn = dPtr->QueueSubmit2;
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    if (dPtr && dPtr->allowedProcess && pSubmits) {
        uint64_t nowNs = nowMonoNs();
        for (uint32_t s = 0; s < submitCount; ++s) {
            for (uint32_t c = 0; c < pSubmits[s].commandBufferInfoCount; ++c) {
                populateSubmittedCmdBufRateMap(*dPtr, pSubmits[s].pCommandBufferInfos[c].commandBuffer, nowNs);
            }
        }
    }
    return pfn(queue, submitCount, pSubmits, fence);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateInstanceLayerProperties(
    uint32_t* pPropertyCount, VkLayerProperties* pProperties
) {
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED;
    if (!pProperties) { *pPropertyCount = 1u; return VK_SUCCESS; }
    if (*pPropertyCount < 1u) return VK_INCOMPLETE;
    *pPropertyCount = 1u;
    VkLayerProperties& lp = pProperties[0];
    memset(&lp, 0, sizeof(lp));
    strncpy(lp.layerName, "VK_LAYER_SF_vr_flat_vrs", sizeof(lp.layerName) - 1);
    strncpy(lp.description, "Steam Frame Theater Eye-Tracked Foveated Rendering Layer", sizeof(lp.description) - 1);
    lp.specVersion = VK_API_VERSION_1_3;
    lp.implementationVersion = 1u;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateInstanceExtensionProperties(
    const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* /*pProperties*/
) {
    if (pLayerName && strcmp(pLayerName, "VK_LAYER_SF_vr_flat_vrs") == 0) {
        if (pPropertyCount) *pPropertyCount = 0u;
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
    if (pLayerName && strcmp(pLayerName, "VK_LAYER_SF_vr_flat_vrs") == 0) {
        if (pPropertyCount) *pPropertyCount = 0u;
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

__attribute__((destructor))
static void cleanupProcessGate() {
    if (gGate.sessPath[0]) unlink(gGate.sessPath);
    if (gGate.gazeShm) {
        munmap(gGate.gazeShm, sizeof(SfTheaterGazePacket));
        gGate.gazeShm = nullptr;
    }
    if (gGate.gazeFd >= 0) {
        close(gGate.gazeFd);
        gGate.gazeFd = -1;
    }
}

}  // namespace

extern "C" {

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sf_flat_GetDeviceProcAddr(VkDevice device, const char* pName);

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sf_flat_GetInstanceProcAddr(VkInstance instance, const char* pName);

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sf_flat_GetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!pName) return nullptr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)       return reinterpret_cast<PFN_vkVoidFunction>(&sf_flat_GetDeviceProcAddr);
    if (strcmp(pName, "vkDestroyDevice") == 0)           return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyDevice);
    if (strcmp(pName, "vkCreateGraphicsPipelines") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateGraphicsPipelines);
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateSwapchainKHR);
    if (strcmp(pName, "vkDestroySwapchainKHR") == 0)     return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroySwapchainKHR);
    if (strcmp(pName, "vkQueuePresentKHR") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&layer_QueuePresentKHR);
    if (strcmp(pName, "vkCreateImage") == 0)             return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateImage);
    if (strcmp(pName, "vkDestroyImage") == 0)            return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyImage);
    if (strcmp(pName, "vkCreateImageView") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateImageView);
    if (strcmp(pName, "vkDestroyImageView") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyImageView);
    if (strcmp(pName, "vkCreateCommandPool") == 0)       return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateCommandPool);
    if (strcmp(pName, "vkResetCommandPool") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_ResetCommandPool);
    if (strcmp(pName, "vkDestroyCommandPool") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyCommandPool);
    if (strcmp(pName, "vkAllocateCommandBuffers") == 0)  return reinterpret_cast<PFN_vkVoidFunction>(&layer_AllocateCommandBuffers);
    if (strcmp(pName, "vkFreeCommandBuffers") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_FreeCommandBuffers);
    if (strcmp(pName, "vkResetCommandBuffer") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_ResetCommandBuffer);
    if (strcmp(pName, "vkBeginCommandBuffer") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_BeginCommandBuffer);
    if (strcmp(pName, "vkEndCommandBuffer") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_EndCommandBuffer);
    if (strcmp(pName, "vkCmdBeginRendering") == 0 ||
        strcmp(pName, "vkCmdBeginRenderingKHR") == 0)    return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBeginRendering);
    if (strcmp(pName, "vkCmdEndRendering") == 0 ||
        strcmp(pName, "vkCmdEndRenderingKHR") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdEndRendering);
    if (strcmp(pName, "vkCmdBeginRenderPass") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBeginRenderPass);
    if (strcmp(pName, "vkCmdBeginRenderPass2") == 0 ||
        strcmp(pName, "vkCmdBeginRenderPass2KHR") == 0)  return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBeginRenderPass2);
    if (strcmp(pName, "vkCmdSetFragmentShadingRateKHR") == 0)
                                                         return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetFragmentShadingRateKHR);
    if (strcmp(pName, "vkCmdCopyImage") == 0)            return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdCopyImage);
    if (strcmp(pName, "vkCmdCopyImage2") == 0 ||
        strcmp(pName, "vkCmdCopyImage2KHR") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdCopyImage2);
    if (strcmp(pName, "vkCmdBlitImage") == 0)            return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBlitImage);
    if (strcmp(pName, "vkCmdBlitImage2") == 0 ||
        strcmp(pName, "vkCmdBlitImage2KHR") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBlitImage2);
    if (strcmp(pName, "vkQueueSubmit") == 0)             return reinterpret_cast<PFN_vkVoidFunction>(&layer_QueueSubmit);
    if (strcmp(pName, "vkQueueSubmit2") == 0 ||
        strcmp(pName, "vkQueueSubmit2KHR") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&layer_QueueSubmit2);

    PFN_vkGetDeviceProcAddr nextGdpa = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) nextGdpa = d->gdpa;
    }
    return nextGdpa ? nextGdpa(device, pName) : nullptr;
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL sf_flat_GetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) return nullptr;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0)                 return reinterpret_cast<PFN_vkVoidFunction>(&sf_flat_GetInstanceProcAddr);
    if (strcmp(pName, "vkCreateInstance") == 0)                      return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateInstance);
    if (strcmp(pName, "vkDestroyInstance") == 0)                     return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyInstance);
    if (strcmp(pName, "vkCreateDevice") == 0)                        return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateDevice);
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0)    return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateInstanceLayerProperties);
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0)return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateInstanceExtensionProperties);
    if (strcmp(pName, "vkEnumerateDeviceLayerProperties") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateDeviceLayerProperties);
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0)  return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateDeviceExtensionProperties);
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)                   return reinterpret_cast<PFN_vkVoidFunction>(&sf_flat_GetDeviceProcAddr);

    if (strcmp(pName, "vkDestroyDevice") == 0 ||
        strcmp(pName, "vkCreateGraphicsPipelines") == 0 ||
        strcmp(pName, "vkCreateSwapchainKHR") == 0 ||
        strcmp(pName, "vkDestroySwapchainKHR") == 0 ||
        strcmp(pName, "vkQueuePresentKHR") == 0 ||
        strcmp(pName, "vkCreateImage") == 0 ||
        strcmp(pName, "vkDestroyImage") == 0 ||
        strcmp(pName, "vkCreateImageView") == 0 ||
        strcmp(pName, "vkDestroyImageView") == 0 ||
        strcmp(pName, "vkCreateCommandPool") == 0 ||
        strcmp(pName, "vkResetCommandPool") == 0 ||
        strcmp(pName, "vkDestroyCommandPool") == 0 ||
        strcmp(pName, "vkAllocateCommandBuffers") == 0 ||
        strcmp(pName, "vkFreeCommandBuffers") == 0 ||
        strcmp(pName, "vkResetCommandBuffer") == 0 ||
        strcmp(pName, "vkBeginCommandBuffer") == 0 ||
        strcmp(pName, "vkEndCommandBuffer") == 0 ||
        strcmp(pName, "vkCmdBeginRendering") == 0 ||
        strcmp(pName, "vkCmdBeginRenderingKHR") == 0 ||
        strcmp(pName, "vkCmdEndRendering") == 0 ||
        strcmp(pName, "vkCmdEndRenderingKHR") == 0 ||
        strcmp(pName, "vkCmdBeginRenderPass") == 0 ||
        strcmp(pName, "vkCmdBeginRenderPass2") == 0 ||
        strcmp(pName, "vkCmdBeginRenderPass2KHR") == 0 ||
        strcmp(pName, "vkCmdSetFragmentShadingRateKHR") == 0 ||
        strcmp(pName, "vkCmdCopyImage") == 0 ||
        strcmp(pName, "vkCmdCopyImage2") == 0 ||
        strcmp(pName, "vkCmdCopyImage2KHR") == 0 ||
        strcmp(pName, "vkCmdBlitImage") == 0 ||
        strcmp(pName, "vkCmdBlitImage2") == 0 ||
        strcmp(pName, "vkCmdBlitImage2KHR") == 0 ||
        strcmp(pName, "vkQueueSubmit") == 0 ||
        strcmp(pName, "vkQueueSubmit2") == 0 ||
        strcmp(pName, "vkQueueSubmit2KHR") == 0) {
        return sf_flat_GetDeviceProcAddr(VK_NULL_HANDLE, pName);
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
    pVersionStruct->pfnGetInstanceProcAddr = &sf_flat_GetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = &sf_flat_GetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

}  // extern "C"
