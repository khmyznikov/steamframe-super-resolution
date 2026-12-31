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

#include "../core/config_schema.h"
#include "../core/flat_config.h"
#include "../core/flat_vrs.h"
#include "../core/gaze_filter.h"
#include "../core/theater_session.h"
#include "../core/vr_scene_vrs.h"
#include "../include/sf_vr_shared_gaze.h"
#include "flat_debug_ring_frag_spv.h"
#include "upscale_fullscreen_vert_spv.h"

namespace {

struct SpinLock {
    volatile char flag = 0;
    void lock() {
        while (__atomic_test_and_set(&flag, __ATOMIC_ACQUIRE)) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        }
    }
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
    bool     checked       = false;
    bool     allowed       = false;
    bool     vrSceneMode   = false;
    bool     isUnityEngine = false;
    bool     isTestProcess = false;
    int8_t   forceVrsFlipY = -1; // -1 = auto, 0 = force off, 1 = force on (SF_VR_VRS_FLIP_Y)
    uint32_t appid         = 0u;
    int32_t  pid           = 0;
    uint64_t nonce         = 0ULL;
    char     flatDir[384]    = {};
    char     livePath[448]   = {};
    char     brokerPath[448] = {};
    char     sessPath[448]   = {};
    char     gazePath[448]   = {};
    char     statPath[448]   = {};
    char     comm[64]        = {};
    int      gazeFd          = -1;
    SfTheaterGazePacket*        gazeShm      = nullptr;
    const SfVrSharedGazeState*  vrSharedGaze = nullptr;
    char                        lastGazeAddrEnv[64] = {};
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

static uint32_t parseAppIdFromLivePath(const char* path) {
    if (!path) return 0u;
    const char* base = strrchr(path, '/');
    base = base ? (base + 1) : path;
    if (strncmp(base, "live_", 5) != 0) return 0u;
    const char* digits = base + 5;
    size_t n = 0u;
    while (digits[n] >= '0' && digits[n] <= '9') ++n;
    uint32_t id = 0u;
    return (n > 0u && sfFlatParseUint(digits, n, id)) ? id : 0u;
}

static bool strContainsCase(const char* hay, size_t hayLen, const char* needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0u || hayLen < nlen) return false;
    for (size_t i = 0u; i + nlen <= hayLen; ++i) {
        size_t k = 0u;
        for (; k < nlen; ++k) {
            char a = hay[i + k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
            if (a != b) break;
        }
        if (k == nlen) return true;
    }
    return false;
}

static bool detectUnityProcessAuto() {
    if (access("UnityPlayer.dll", F_OK) == 0 || access("libunity.so", F_OK) == 0) {
        return true;
    }
    if (const char* instDir = getenv("STEAM_COMPAT_INSTALL_PATH"); instDir && instDir[0] == '/') {
        char cand[512];
        snprintf(cand, sizeof(cand), "%s/UnityPlayer.dll", instDir);
        if (access(cand, F_OK) == 0) return true;
    }
    int cfd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (cfd >= 0) {
        char cmdBuf[2048]{};
        ssize_t cn = read(cfd, cmdBuf, sizeof(cmdBuf) - 1);
        close(cfd);
        if (cn > 0) {
            size_t start = 0u;
            for (ssize_t i = 0; i <= cn; ++i) {
                if (i == cn || cmdBuf[i] == '\0') {
                    const char* arg = cmdBuf + start;
                    size_t alen = static_cast<size_t>(i) - start;
                    if (alen > 5u && arg[0] == '/' && strContainsCase(arg, alen, ".exe")) {
                        const char* slash = strrchr(arg, '/');
                        if (slash && static_cast<size_t>(slash - arg) < 440u) {
                            char cand[512];
                            size_t dlen = static_cast<size_t>(slash - arg);
                            memcpy(cand, arg, dlen);
                            memcpy(cand + dlen, "/UnityPlayer.dll", 17);
                            if (access(cand, F_OK) == 0) return true;
                        }
                    }
                    start = static_cast<size_t>(i + 1);
                }
            }
        }
    }
    int mfd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (mfd >= 0) {
        char buf[4096 + 64];
        size_t carry = 0u;
        bool found = false;
        while (!found) {
            ssize_t n = read(mfd, buf + carry, 4096u);
            if (n <= 0) break;
            size_t total = carry + static_cast<size_t>(n);
            if (strContainsCase(buf, total, "unityplayer.dll") ||
                strContainsCase(buf, total, "unityopenxr.dll") ||
                strContainsCase(buf, total, "libunity.so")) {
                found = true;
                break;
            }
            carry = (total > 64u) ? 64u : total;
            memmove(buf, buf + (total - carry), carry);
        }
        close(mfd);
        if (found) return true;
    }
    return false;
}

static void refreshEngineFlagsFromEnvLocked(bool allowProcScan) {
    gGate.forceVrsFlipY = -1;
    if (const char* fy = getenv("SF_VR_VRS_FLIP_Y"); fy && fy[0]) {
        if (strcmp(fy, "1") == 0) gGate.forceVrsFlipY = 1;
        else if (strcmp(fy, "0") == 0) gGate.forceVrsFlipY = 0;
    }
    const char* ep = getenv(kSfEnvEngineProfile);
    if (ep && ep[0]) {
        if (strEqCase(ep, "unity")) {
            gGate.isUnityEngine = true;
            return;
        }
        if (strEqCase(ep, "unreal") || strEqCase(ep, "source_dxvk9")) {
            gGate.isUnityEngine = false;
            return;
        }
    }
    if (allowProcScan) {
        gGate.isUnityEngine = detectUnityProcessAuto();
    } else if (gGate.isTestProcess) {
        gGate.isUnityEngine = false;
    }
}

static void ensureProcessGateLocked() {
    if (gGate.checked) return;
    gGate.checked = true;
    gGate.allowed = false;
    gGate.vrSceneMode = false;
    gGate.isUnityEngine = false;
    gGate.isTestProcess = false;
    gGate.forceVrsFlipY = -1;

    const char* vrLep = getenv("LEPTON_ENV_SF_VR_ENABLE_OPENXR");
    const char* enScene = getenv("SF_VR_ENABLE_SCENE_VRS");
    const char* disScene = getenv("SF_VR_DISABLE_SCENE_VRS");
    const char* enFlat = getenv(kSfEnvEnableFlatVrs);

    // Mode B: Stereo VR Scene Attachment VRS (`VK_LAYER_SF_vr_scene_vrs`) for Host/Proton OpenVR & OpenXR!
    if (enScene && strcmp(enScene, "1") == 0 &&
        (!disScene || strcmp(disScene, "1") != 0) &&
        (!enFlat || strcmp(enFlat, "1") != 0) &&
        (!vrLep || strcmp(vrLep, "1") != 0)) {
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
        gGate.isTestProcess = isTest;
        if (!isTest && isRejectedProcess(gGate.comm, exeBase)) {
            return;
        }
        refreshEngineFlagsFromEnvLocked(!isTest);

        const char* lf = getenv("SF_VR_LIVE_FILE");
        if (lf && lf[0] == '/' && strlen(lf) < sizeof(gGate.livePath) - 1) {
            strncpy(gGate.livePath, lf, sizeof(gGate.livePath) - 1);
        } else if (!isTest) {
            return;
        }

        uint32_t appid = 0u;
        const char* steamAppEnv = getenv("SteamAppId");
        if (steamAppEnv && steamAppEnv[0]) {
            (void)sfFlatParseUint(steamAppEnv, strlen(steamAppEnv), appid);
        }
        if (appid == 0u && gGate.livePath[0]) {
            appid = parseAppIdFromLivePath(gGate.livePath);
        }
        gGate.appid = appid;
        gGate.pid = static_cast<int32_t>(getpid());

        char sharedDir[384] = {};
        if (gGate.livePath[0]) {
            const char* slash = strrchr(gGate.livePath, '/');
            if (slash && static_cast<size_t>(slash - gGate.livePath) < sizeof(sharedDir) - 1) {
                size_t dlen = static_cast<size_t>(slash - gGate.livePath);
                memcpy(sharedDir, gGate.livePath, dlen);
                sharedDir[dlen] = '\0';
            }
        }
        const char* bp = getenv(kSfEnvGazeBrokerFile);
        if (bp && bp[0] && strlen(bp) < sizeof(gGate.brokerPath) - 1) {
            strncpy(gGate.brokerPath, bp, sizeof(gGate.brokerPath) - 1);
        } else if (sharedDir[0]) {
            snprintf(gGate.brokerPath, sizeof(gGate.brokerPath), "%s/gaze_broker.bin", sharedDir);
        }
        const char* sp = getenv("SF_VR_VRS_STATUS_FILE");
        if (sp && sp[0] && strlen(sp) < sizeof(gGate.statPath) - 1) {
            strncpy(gGate.statPath, sp, sizeof(gGate.statPath) - 1);
        } else if (sharedDir[0]) {
            if (appid != 0u) {
                snprintf(gGate.statPath, sizeof(gGate.statPath), "%s/vrvrs_%u.json", sharedDir, appid);
            } else {
                snprintf(gGate.statPath, sizeof(gGate.statPath), "%s/vrvrs.json", sharedDir);
            }
        }
        gGate.vrSceneMode = true;
        gGate.allowed = true;
        return;
    }

    const char* dis = getenv(kSfEnvDisableFlatVrs);
    if (dis && strcmp(dis, "1") == 0) return;
    const char* en = enFlat;
    if (!en || strcmp(en, "1") != 0) return;

    // Never activate Flat Theater VRS if any SRL VR activation variable is present!
    const char* vrOxr = getenv("SF_VR_ENABLE_OPENXR");
    const char* vrOvr = getenv("SF_VR_ENABLE_OPENVR");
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
    gGate.isTestProcess = isTest;
    if (!isTest && isRejectedProcess(gGate.comm, exeBase)) {
        return;
    }
    refreshEngineFlagsFromEnvLocked(!isTest);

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
static constexpr uint32_t kMaxImages        = 2048u;  // Power of 2 for O(1) open-addressed hash table
static constexpr uint32_t kMaxImageViews    = 8192u;  // Power of 2 for O(1) open-addressed hash table
static constexpr uint32_t kMaxRenderPasses  = 512u;   // Power of 2 for O(1) open-addressed hash table
static constexpr uint32_t kMaxFramebuffers  = 1024u;  // Power of 2 for O(1) open-addressed hash table
static constexpr uint32_t kMaxPipelines     = 8192u;  // Power of 2 for O(1) open-addressed hash table
static constexpr uint32_t kMaxCmdPools      = 256u;
static constexpr uint32_t kMaxCmdBuffers    = 2048u;  // Power of 2 for O(1) open-addressed hash table
static constexpr uint32_t kMaxRateResources = 64u;
static constexpr uint32_t kMaxCbExtents     = 4u;
static constexpr uint32_t kMaxSwapImages    = 16u;
static constexpr uint32_t kMaxRetiredViews  = 64u;
static constexpr uint32_t kMaxRetiredPipes  = 16u;
static constexpr uint32_t kMaxTimerQueues   = 8u;
static constexpr uint32_t kNumFrameTimers   = 32u;
static constexpr uint32_t kMaxSharedExtents = 64u;
static constexpr uint32_t kNumUploadSlots   = 16u;
static constexpr uint32_t kCpuCacheMaxTiles = 65536u; // Covers up to 2560x1632 at 8x8 tiles (64 KB)
static constexpr VkDeviceSize kDebugUboStride = 256u;
static constexpr uint64_t kTombstoneU64     = ~uint64_t(0);

static inline uint32_t hashHandle64(uint64_t x, uint32_t mask) {
    x ^= x >> 33u;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33u;
    return static_cast<uint32_t>(x) & mask;
}

static inline uint64_t handleKey64(VkImage h)         { return reinterpret_cast<uint64_t>(h); }
static inline uint64_t handleKey64(VkImageView h)     { return reinterpret_cast<uint64_t>(h); }
static inline uint64_t handleKey64(VkRenderPass h)    { return reinterpret_cast<uint64_t>(h); }
static inline uint64_t handleKey64(VkFramebuffer h)   { return reinterpret_cast<uint64_t>(h); }
static inline uint64_t handleKey64(VkPipeline h)      { return reinterpret_cast<uint64_t>(h); }
static inline uint64_t handleKeyPtr(const void* p)    { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)); }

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
    uint64_t          hkey = 0ULL;  // 0 = empty, kTombstoneU64 = tombstone
    VkImage           image = VK_NULL_HANDLE;
    uint32_t          width = 0u;
    uint32_t          height = 0u;
    uint32_t          mipLevels = 0u;
    uint32_t          arrayLayers = 0u;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkFormat          format = VK_FORMAT_UNDEFINED;
    uint16_t          sceneVpX = 0u, sceneVpY = 0u, sceneVpW = 0u, sceneVpH = 0u;
};

struct ViewMeta {
    uint64_t          hkey = 0ULL;  // 0 = empty, kTombstoneU64 = tombstone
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

struct RenderPassMeta {
    uint64_t      hkey = 0ULL;  // 0 = empty, kTombstoneU64 = tombstone
    VkRenderPass  rp = VK_NULL_HANDLE;
    bool          patched = false;
    bool          isMultiview = false;
    bool          hasDepth = false;
    bool          isHdrColor0 = false;
    bool          depthCleared = false;
    uint8_t       sampleFragCap = 4u;
    uint32_t      origAttCount = 0u;
    uint32_t      colorAttCount = 0u;
    uint32_t      color0AttIdx = VK_ATTACHMENT_UNUSED;
    uint32_t      resolve0AttIdx = VK_ATTACHMENT_UNUSED;
    uint32_t      depthAttIdx = VK_ATTACHMENT_UNUSED;
    VkFormat      color0Format = VK_FORMAT_UNDEFINED;
    VkImageLayout color0FinalLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout resolve0FinalLayout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct FramebufferMeta {
    uint64_t       hkey = 0ULL;  // 0 = empty, kTombstoneU64 = tombstone
    VkFramebuffer  fb = VK_NULL_HANDLE;
    VkRenderPass   rp = VK_NULL_HANDLE;
    bool           patched = false;
    bool           isImageless = false;
    int32_t        sharedExtIdx = -1;
    uint32_t       origAttCount = 0u;
    uint32_t       width = 0u;
    uint32_t       height = 0u;
    VkImageView    color0View = VK_NULL_HANDLE;
    VkImageView    resolve0View = VK_NULL_HANDLE;
    VkImageView    depthView = VK_NULL_HANDLE;
    VkImage        fallbackImg = VK_NULL_HANDLE;
    VkDeviceMemory fallbackMem = VK_NULL_HANDLE;
    VkImageView    fallbackView = VK_NULL_HANDLE;
};

static constexpr uint8_t kPipeDynDepthTest  = 1u << 0;
static constexpr uint8_t kPipeDynDepthWrite = 1u << 1;
static constexpr uint8_t kPipeDynDepthCmp   = 1u << 2;

struct PipeMeta {
    uint64_t          hkey = 0ULL;  // 0 = empty, kTombstoneU64 = tombstone
    VkPipeline        pipe = VK_NULL_HANDLE;
    bool              patched = false;
    bool              hasDynamicFsr = false;
    uint8_t           depthTest = 0u;       // 0=unknown, 1=false, 2=true
    uint8_t           depthWrite = 0u;      // 0=unknown, 1=false, 2=true
    uint8_t           depthCmpAlways = 0u;  // 0=no/unknown, 1=VK_COMPARE_OP_ALWAYS, 2=non-ALWAYS
    uint8_t           dynMask = 0u;         // kPipeDynDepth*
};

struct CmdPoolMeta {
    VkCommandPool pool = VK_NULL_HANDLE;
    bool          graphicsCapable = true;
    uint16_t      headCbPlus1 = 0u;
};

static constexpr uint32_t kMaxCbFlatUses = 12u;

struct FlatPassSummary {
    uint32_t totalDraws = 0u;
    uint32_t geoDraws = 0u;
    uint32_t vpWeight = 0u;
    uint16_t vpX = 0u, vpY = 0u, vpW = 0u, vpH = 0u;
    float    rawVp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool     hasRawVp = false;
    bool     firstDrawBypassQuad = false;
};

struct FlatRecordedUse {
    int16_t         extIdx = -1;            // SharedExtentRate slot (-1 for depth-only Z-prepass)
    uint8_t         activeCfg = 0u;         // 1 if active VRS mode was enabled when recorded
    uint8_t         isHdrOrMrt = 0u;        // 1 if HDR float color or >=2 live color attachments
    uint8_t         isDisplaySdr = 0u;      // 1 if 1 live color attachment in 8/10-bit SDR family
    uint8_t         depthCleared = 0u;      // 1 if depth loadOp == CLEAR
    uint8_t         depthNoOp = 0u;         // 1 if depth loadOp == NONE && storeOp == NONE
    uint8_t         isOutputImg = 0u;       // 1 if swapchain or known presentSrc at record time
    uint64_t        rawColorKey = 0ULL;     // MSAA/1x color0 image handle
    uint64_t        colorKey = 0ULL;        // Resolved effective output color image handle
    uint64_t        depthKey = 0ULL;        // Depth image handle
    FlatPassSummary ev{};
};

struct CmdBufMeta {
    uint64_t        hkey = 0ULL;    // 0 = empty, kTombstoneU64 = tombstone
    void*           key = nullptr;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandPool   pool = VK_NULL_HANDLE;
    uint16_t        poolSlotPlus1 = 0u;
    uint16_t        prevInPoolPlus1 = 0u;
    uint16_t        nextInPoolPlus1 = 0u;
    bool            isPrimary = false;
    bool            recording = false;
    bool            oneTimeSubmit = false;
    bool            submittedOnce = false;
    bool            eligibleSubmit = false;
    bool            drewDebugRing = false;
    bool            inSuspendedChain = false;
    bool            hasBoundGraphicsPipe = false;
    bool            boundPipePatched = true;
    bool            boundHasDynamicFsr = false;
    uint8_t         curDepthTest = 0u;
    uint8_t         curDepthWrite = 0u;
    uint8_t         curDepthCmpAlways = 0u;
    uint64_t        sharedExtentMask = 0ULL;
    uint64_t        neutralExtentMask = 0ULL;
    uint64_t        recordingGen = 0ULL;
    int32_t         boundResIdx[kMaxCbExtents] = {-1, -1, -1, -1};
    VkImageView     activeSwapView = VK_NULL_HANDLE;
    VkImage         activeSwapImage = VK_NULL_HANDLE;
    VkFormat        activeSwapFormat = VK_FORMAT_UNDEFINED;
    VkImageLayout   activeSwapLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t        activeSwapW = 0u;
    uint32_t        activeSwapH = 0u;
    bool            hasVp = false;
    bool            inFlatPass = false;
    float           lastVp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t        openPassW = 0u;
    uint32_t        openPassH = 0u;
    FlatRecordedUse openFlatUse{};
    FlatPassSummary secSummary{};
    uint32_t        flatUseCount = 0u;
    FlatRecordedUse flatUses[kMaxCbFlatUses]{};
};

struct FlatRateResource {
    bool            allocated = false;
    bool            inUse = false;
    bool            hostCoherent = true;
    bool            needVrsMap = false;
    bool            needDebugUbo = false;
    uint64_t        lastSubmitSerial = 0ULL;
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

struct CpuMapCacheKey {
    bool     valid = false;
    uint64_t gazeSeq = 0ULL;
    uint8_t  mode = 0u;
    uint8_t  eyeSlot = 0u;
    uint8_t  vFlip = 0u;
    uint8_t  maxFrag = 0u;
    uint8_t  allow4x4 = 0u;
    uint8_t  enabled = 0u;
    uint16_t subX = 0u;
    uint16_t subY = 0u;
    uint16_t subW = 0u;
    uint16_t subH = 0u;
    uint32_t renderW = 0u;
    uint32_t renderH = 0u;
    uint32_t cosFovBits = 0u;
    uint32_t cosMidBits = 0u;
};

static inline bool cpuCacheKeyEquals(const CpuMapCacheKey& a, const CpuMapCacheKey& b) {
    return a.valid && b.valid &&
           a.gazeSeq == b.gazeSeq &&
           a.mode == b.mode &&
           a.eyeSlot == b.eyeSlot &&
           a.vFlip == b.vFlip &&
           a.maxFrag == b.maxFrag &&
           a.allow4x4 == b.allow4x4 &&
           a.enabled == b.enabled &&
           a.subX == b.subX &&
           a.subY == b.subY &&
           a.subW == b.subW &&
           a.subH == b.subH &&
           a.renderW == b.renderW &&
           a.renderH == b.renderH &&
           a.cosFovBits == b.cosFovBits &&
           a.cosMidBits == b.cosMidBits;
}

struct SharedExtentRate {
    bool           allocated = false;
    bool           layoutInitialized = false;
    uint8_t        sampleFragCap = 4u;
    uint8_t        eyeSlot = 0u;
    uint8_t        directSubmit = 0u;
    uint8_t        vFlip = 0u;
    uint16_t       subX = 0u;
    uint16_t       subY = 0u;
    uint16_t       subW = 0u;
    uint16_t       subH = 0u;
    uint32_t       fbRefCount = 0u;
    uint64_t       colorKey = 0ULL;
    uint64_t       depthKey = 0ULL;
    uint64_t       lastUsedSerial = 0ULL;
    VkImage        image = VK_NULL_HANDLE;
    VkImageView    view = VK_NULL_HANDLE;
    VkDeviceMemory imageMem = VK_NULL_HANDLE;
    VkImage        lastColorImg = VK_NULL_HANDLE;
    VkImage        lastResolveImg = VK_NULL_HANDLE;
    uint32_t       renderW = 0u;
    uint32_t       renderH = 0u;
    uint32_t       rateW = 0u;
    uint32_t       rateH = 0u;
    CpuMapCacheKey uploadedKey{};
};

struct UploadRingSlot {
    bool            inFlight = false;
    bool            reserved = false;
    bool            hostCoherent = true;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence         fence = VK_NULL_HANDLE;
    VkBuffer        buf = VK_NULL_HANDLE;
    VkDeviceMemory  mem = VK_NULL_HANDLE;
    uint8_t*        mapped = nullptr;
    uint8_t*        cpuScratch = nullptr;
    VkDeviceSize    capacity = 0u;
};

using PfnCmdDrawMultiEXT = void (VKAPI_PTR*)(
    VkCommandBuffer commandBuffer, uint32_t drawCount, const void* pVertexInfo,
    uint32_t instanceCount, uint32_t firstInstance, uint32_t stride);
using PfnCmdDrawMultiIndexedEXT = void (VKAPI_PTR*)(
    VkCommandBuffer commandBuffer, uint32_t drawCount, const void* pIndexInfo,
    uint32_t instanceCount, uint32_t firstInstance, uint32_t stride, const int32_t* pVertexOffset);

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
    uint32_t              maxFsrRasterSamples = 1u;
    uint32_t              maxFsrCoverageSamples = 4u;
    VkDeviceSize          nonCoherentAtomSize = 64u;
    VkPhysicalDeviceMemoryProperties memProps{};
    uint64_t              graphicsQueueMask = 0xFFFFFFFFFFFFFFFFULL;
    uint64_t              submitSerial = 0ULL;

    uint32_t              swapchainW = 0u;
    uint32_t              swapchainH = 0u;
    VkFormat              swapchainFormat = VK_FORMAT_UNDEFINED;
    uint64_t              swapchainGen = 0ULL;
    VkSwapchainKHR        lastSwapchain = VK_NULL_HANDLE;
    uint32_t              swapchainImgCount = 0u;
    VkImage               swapchainImages[kMaxSwapImages]{};
    VkImageView           swapchainDebugViews[kMaxSwapImages]{};
    bool                  drewDebugThisPresent = false;
    uint32_t              retiredViewCursor = 0u;
    VkImageView           retiredViews[kMaxRetiredViews]{};
    uint32_t              retiredPipeCursor = 0u;
    VkPipeline            retiredPipes[kMaxRetiredPipes]{};

    // Fence-guarded whole-frame GPU timestamp ring + shared-extent VRS upload ring
    float                 timestampPeriodNs = 0.0f;
    uint32_t              gfxQueueFamily = UINT32_MAX;
    uint32_t              timerQueueFamily = UINT32_MAX;
    uint32_t              timerQueueCount = 0u;
    VkQueue               timerQueues[kMaxTimerQueues]{};
    VkQueryPool           tsPool = VK_NULL_HANDLE;
    VkCommandPool         timerPool = VK_NULL_HANDLE;
    VkCommandBuffer       timerCbs[kNumFrameTimers * 2u]{};
    VkFence               timerFences[kNumFrameTimers]{};
    bool                  timerInFlight[kNumFrameTimers]{};
    bool                  timerReserved[kNumFrameTimers]{};
    uint32_t              inFlightTimerMask = 0u;
    uint32_t              nextTimerSlot = 0u;
    bool                  samplingFrame = false;
    bool                  pendingSampleFlush = false;
    uint32_t              sampledFrameBatches = 0u;
    double                sampledFrameGpuMs = 0.0;
    uint64_t              lastFrameSampleNs = 0ULL;
    uint64_t              lastHeadlessTickNs = 0ULL;
    float                 frameGpuMs = 0.0f;

    VkCommandPool         uploadPool = VK_NULL_HANDLE;
    uint32_t              nextUploadSlot = 0u;
    uint64_t              uploadingExtentMask = 0ULL;
    UploadRingSlot        uploadSlots[kNumUploadSlots]{};
    SharedExtentRate      sharedExtents[kMaxSharedExtents]{};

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
    uint64_t              nextFrameDeadlineNs = 0ULL;
    uint32_t              lastFpsLimit = 0u;

    // Stereo VR Scene VRS state (`gGate.vrSceneMode == true`)
    int32_t               vrSceneVrs = 0;       // 0 = Off, 1 = 2x2 Balanced, 2 = 4x4 Perf
    int32_t               vrEyeTrackMode = 0;   // 0 = Fixed Center, 1 = Live Gaze, 2 = Synth Gaze
    int32_t               vrRoiLowPx = 616;
    uint32_t              vrRenderPx = 0u;
    float                 vrSynthGazeX = 0.0f;
    float                 vrSynthGazeY = 0.0f;
    bool                  vrIsSgsr2 = false;
    bool                  vrSawClearOnEye0 = false;
    uint8_t               vrLastEyeSlot = 0u;
    uint32_t              vrLastFrameIndex = 0u;
    VkImage               vrFrameEyeImgs[2]{};
    VkImageView           vrFbColor0Views[2]{};
    uint32_t              vrFbPairW = 0u;
    uint32_t              vrFbPairH = 0u;
    uint32_t              lastRejExtW = 0u;
    uint32_t              lastRejExtH = 0u;
    uint64_t              yFlippedBlitSrcImgs[4]{};
    uint32_t              yFlippedBlitCursor = 0u;
    uint64_t              presentSrcImgs[8]{};
    uint32_t              presentSrcCursor = 0u;
    uint32_t              flatHdrSceneHold = 0u;
    uint32_t              flatSceneDepthCount = 0u;
    uint64_t              flatSceneDepthKeys[4]{};
    uint32_t              flatSceneColorCount = 0u;
    uint64_t              flatSceneColorKeys[8]{};
    bool                  sawHdrSceneThisFrame = false;
    bool                  sawCompositeThisFrame = false;
    bool                  hadCompositePrevFrame = false;
    bool                  hadOffscreenScenePrevFrame = false;
    bool                  sawHeadlessPresentXfer = false;
    bool                  lastVrVrsFlipY = false;
    uint32_t              lastActiveSubW = 0u;
    uint32_t              lastActiveSubH = 0u;
    uint64_t              flatFlippedSelections = 0ULL;
    uint64_t              flatUnflippedSelections = 0ULL;
    uint64_t              flatSkippedPresentSrc = 0ULL;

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
    uint32_t              highWaterResources = 0u;
    float                 lastCov1x1 = 1.0f;
    float                 lastCov2x2 = 0.0f;
    float                 lastCov4x4 = 0.0f;
    float                 lastCpuMapUs = 0.0f;
    float                 lastGazeAgeMs = 0.0f;
    char                  statusReason[48] = "init";

    // 2-way CPU VRS tile map cache (eliminates redundant map rebuilds & stereo Left/Right eye cache thrash)
    CpuMapCacheKey        cpuCacheKeys[2]{};
    SfFlatVrsMapStats     cpuCacheStats[2]{};
    uint8_t               cpuTileCaches[2][kCpuCacheMaxTiles]{};

    ImageMeta             images[kMaxImages]{};
    uint32_t              imageLiveCount = 0u;
    ViewMeta              views[kMaxImageViews]{};
    uint32_t              viewLiveCount = 0u;
    RenderPassMeta        renderPasses[kMaxRenderPasses]{};
    uint32_t              rpLiveCount = 0u;
    FramebufferMeta       framebuffers[kMaxFramebuffers]{};
    uint32_t              fbLiveCount = 0u;
    PipeMeta              pipes[kMaxPipelines]{};
    uint32_t              pipeLiveCount = 0u;
    CmdPoolMeta           pools[kMaxCmdPools]{};
    CmdBufMeta            cbs[kMaxCmdBuffers]{};
    uint32_t              cbLiveCount = 0u;
    bool                  hasUnpooledCbs = false;
    FlatRateResource      resources[kMaxRateResources]{};

    PFN_vkGetDeviceProcAddr         gdpa = nullptr;
    PFN_vkDestroyDevice             DestroyDevice = nullptr;
    PFN_vkGetDeviceQueue            GetDeviceQueue = nullptr;
    PFN_vkCreateFence               CreateFence = nullptr;
    PFN_vkDestroyFence              DestroyFence = nullptr;
    PFN_vkGetFenceStatus            GetFenceStatus = nullptr;
    PFN_vkWaitForFences             WaitForFences = nullptr;
    PFN_vkResetFences               ResetFences = nullptr;
    PFN_vkCreateRenderPass          CreateRenderPass = nullptr;
    PFN_vkCreateRenderPass2         CreateRenderPass2 = nullptr;
    PFN_vkDestroyRenderPass         DestroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer         CreateFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer        DestroyFramebuffer = nullptr;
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
    PFN_vkCmdSetViewportWithCount   CmdSetViewportWithCount = nullptr;
    PFN_vkCmdSetScissor             CmdSetScissor = nullptr;
    PFN_vkCmdSetDepthTestEnable     CmdSetDepthTestEnable = nullptr;
    PFN_vkCmdSetDepthWriteEnable    CmdSetDepthWriteEnable = nullptr;
    PFN_vkCmdSetDepthCompareOp      CmdSetDepthCompareOp = nullptr;
    PFN_vkCmdDraw                   CmdDraw = nullptr;
    PFN_vkCmdDrawIndexed            CmdDrawIndexed = nullptr;
    PFN_vkCmdDrawIndirect           CmdDrawIndirect = nullptr;
    PFN_vkCmdDrawIndexedIndirect    CmdDrawIndexedIndirect = nullptr;
    PFN_vkCmdDrawIndirectCount      CmdDrawIndirectCount = nullptr;
    PFN_vkCmdDrawIndexedIndirectCount CmdDrawIndexedIndirectCount = nullptr;
    PfnCmdDrawMultiEXT              CmdDrawMultiEXT = nullptr;
    PfnCmdDrawMultiIndexedEXT       CmdDrawMultiIndexedEXT = nullptr;
    PFN_vkCmdExecuteCommands        CmdExecuteCommands = nullptr;
    PFN_vkCmdBeginRenderPass        CmdBeginRenderPass = nullptr;
    PFN_vkCmdBeginRenderPass2       CmdBeginRenderPass2 = nullptr;
    PFN_vkCmdEndRenderPass          CmdEndRenderPass = nullptr;
    PFN_vkCmdEndRenderPass2         CmdEndRenderPass2 = nullptr;
    PFN_vkCmdPipelineBarrier        CmdPipelineBarrier = nullptr;
    PFN_vkCmdClearColorImage        CmdClearColorImage = nullptr;
    PFN_vkCmdCopyBufferToImage      CmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImage              CmdCopyImage = nullptr;
    PFN_vkCmdCopyImage2             CmdCopyImage2 = nullptr;
    PFN_vkCmdBlitImage              CmdBlitImage = nullptr;
    PFN_vkCmdBlitImage2             CmdBlitImage2 = nullptr;
    PFN_vkCmdResolveImage           CmdResolveImage = nullptr;
    PFN_vkCmdResolveImage2          CmdResolveImage2 = nullptr;
    PFN_vkCmdSetFragmentShadingRateKHR CmdSetFragmentShadingRateKHR = nullptr;
    PFN_vkQueueSubmit               QueueSubmit = nullptr;
    PFN_vkQueueSubmit2              QueueSubmit2 = nullptr;
};

static InstanceSlot gInstances[kMaxInstances];
alignas(DeviceSlot) static unsigned char gDevicesStorage[kMaxDevices * sizeof(DeviceSlot)];
static DeviceSlot* const gDevices = reinterpret_cast<DeviceSlot*>(gDevicesStorage);

// Resets a DeviceSlot in-place without materializing a ~1.1 MB temporary `DeviceSlot{}` rvalue on the stack
// (which triggers a GCC 13 `gimple_add_tmp_var` ICE at `gimplify.cc:774` and bloats Wine/Proton stack frames).
static void resetDeviceSlot(DeviceSlot& d) {
    memset(&d, 0, sizeof(d));
    d.maxFsrRasterSamples   = 1u;
    d.maxFsrCoverageSamples = 4u;
    d.nonCoherentAtomSize   = 64u;
    d.graphicsQueueMask   = 0xFFFFFFFFFFFFFFFFULL;
    d.gfxQueueFamily      = UINT32_MAX;
    d.timerQueueFamily    = UINT32_MAX;
    d.cfg                 = SfFlatConfig{};
    d.vrRoiLowPx          = 616;
    d.lastCov1x1          = 1.0f;
    memcpy(d.statusReason, "init", 5);
    for (uint32_t i = 0; i < kNumUploadSlots; ++i)   d.uploadSlots[i] = UploadRingSlot{};
    for (uint32_t i = 0; i < kMaxCmdPools; ++i)      d.pools[i]       = CmdPoolMeta{};
    for (uint32_t i = 0; i < kMaxCmdBuffers; ++i)    d.cbs[i]         = CmdBufMeta{};
    for (uint32_t i = 0; i < kMaxRateResources; ++i) d.resources[i]   = FlatRateResource{};
}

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

static void retireDebugViewLocked(DeviceSlot& d, VkImageView v) {
    if (v == VK_NULL_HANDLE) return;
    uint32_t slot = d.retiredViewCursor++ & (kMaxRetiredViews - 1u);
    if (d.retiredViews[slot] != VK_NULL_HANDLE && d.DestroyImageView) {
        d.DestroyImageView(d.device, d.retiredViews[slot], nullptr);
    }
    d.retiredViews[slot] = v;
}

static void retireDebugPipeLocked(DeviceSlot& d, VkPipeline p) {
    if (p == VK_NULL_HANDLE) return;
    uint32_t slot = d.retiredPipeCursor++ & (kMaxRetiredPipes - 1u);
    if (d.retiredPipes[slot] != VK_NULL_HANDLE && d.DestroyPipeline) {
        d.DestroyPipeline(d.device, d.retiredPipes[slot], nullptr);
    }
    d.retiredPipes[slot] = p;
}

// O(1) open-addressed power-of-2 hash table helpers (zero heap, zero libstdc++)
static const ImageMeta* findImageLocked(const DeviceSlot& d, VkImage img) {
    uint64_t hk = handleKey64(img);
    if (hk == 0ULL || hk == kTombstoneU64) return nullptr;
    const uint32_t mask = kMaxImages - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxImages; ++step) {
        const ImageMeta& e = d.images[idx];
        if (e.hkey == hk) return &e;
        if (e.hkey == 0ULL) return nullptr;
        idx = (idx + 1u) & mask;
    }
    return nullptr;
}

static ImageMeta* findImageMutLocked(DeviceSlot& d, VkImage img) {
    uint64_t hk = handleKey64(img);
    if (hk == 0ULL || hk == kTombstoneU64) return nullptr;
    const uint32_t mask = kMaxImages - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxImages; ++step) {
        ImageMeta& e = d.images[idx];
        if (e.hkey == hk) return &e;
        if (e.hkey == 0ULL) return nullptr;
        idx = (idx + 1u) & mask;
    }
    return nullptr;
}

static void upsertImageLocked(DeviceSlot& d, const ImageMeta& val) {
    if (val.hkey == 0ULL || val.hkey == kTombstoneU64) return;
    if (d.imageLiveCount * 4u >= kMaxImages * 3u) {
        memset(d.images, 0, sizeof(d.images));
        d.imageLiveCount = 0u;
    }
    const uint32_t mask = kMaxImages - 1u;
    uint32_t idx = hashHandle64(val.hkey, mask);
    int32_t firstTomb = -1;
    for (uint32_t step = 0u; step < kMaxImages; ++step) {
        ImageMeta& e = d.images[idx];
        if (e.hkey == val.hkey) { e = val; return; }
        if (e.hkey == kTombstoneU64 && firstTomb < 0) firstTomb = static_cast<int32_t>(idx);
        if (e.hkey == 0ULL) {
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : idx;
            if (firstTomb < 0) d.imageLiveCount++;
            d.images[dst] = val;
            return;
        }
        idx = (idx + 1u) & mask;
    }
    if (firstTomb >= 0) d.images[firstTomb] = val;
}

static void eraseImageLocked(DeviceSlot& d, VkImage img) {
    uint64_t hk = handleKey64(img);
    if (hk == 0ULL || hk == kTombstoneU64) return;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (d.yFlippedBlitSrcImgs[i] == hk) d.yFlippedBlitSrcImgs[i] = 0ULL;
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (d.presentSrcImgs[i] == hk) d.presentSrcImgs[i] = 0ULL;
    }
    for (uint32_t i = 0u; i < d.flatSceneDepthCount && i < 4u; ++i) {
        if (d.flatSceneDepthKeys[i] == hk) d.flatSceneDepthKeys[i] = 0ULL;
    }
    for (uint32_t i = 0u; i < d.flatSceneColorCount && i < 8u; ++i) {
        if (d.flatSceneColorKeys[i] == hk) d.flatSceneColorKeys[i] = 0ULL;
    }
    for (uint32_t e = 0u; e < kMaxSharedExtents; ++e) {
        SharedExtentRate& se = d.sharedExtents[e];
        if (!se.allocated) continue;
        if (se.lastColorImg == img)   se.lastColorImg = VK_NULL_HANDLE;
        if (se.lastResolveImg == img) se.lastResolveImg = VK_NULL_HANDLE;
        if (se.colorKey == hk || se.depthKey == hk) {
            se.colorKey = 0ULL;
            se.depthKey = 0ULL;
            se.lastUsedSerial = 0ULL;
        }
    }
    const uint32_t mask = kMaxImages - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxImages; ++step) {
        ImageMeta& e = d.images[idx];
        if (e.hkey == hk) {
            e = ImageMeta{};
            e.hkey = kTombstoneU64;
            return;
        }
        if (e.hkey == 0ULL) return;
        idx = (idx + 1u) & mask;
    }
}

static const ViewMeta* findViewLocked(const DeviceSlot& d, VkImageView v) {
    uint64_t hk = handleKey64(v);
    if (hk == 0ULL || hk == kTombstoneU64) return nullptr;
    const uint32_t mask = kMaxImageViews - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxImageViews; ++step) {
        const ViewMeta& e = d.views[idx];
        if (e.hkey == hk) return &e;
        if (e.hkey == 0ULL) return nullptr;
        idx = (idx + 1u) & mask;
    }
    return nullptr;
}

static void upsertViewLocked(DeviceSlot& d, const ViewMeta& val) {
    if (val.hkey == 0ULL || val.hkey == kTombstoneU64) return;
    if (d.viewLiveCount * 4u >= kMaxImageViews * 3u) {
        memset(d.views, 0, sizeof(d.views));
        d.viewLiveCount = 0u;
    }
    const uint32_t mask = kMaxImageViews - 1u;
    uint32_t idx = hashHandle64(val.hkey, mask);
    int32_t firstTomb = -1;
    for (uint32_t step = 0u; step < kMaxImageViews; ++step) {
        ViewMeta& e = d.views[idx];
        if (e.hkey == val.hkey) { e = val; return; }
        if (e.hkey == kTombstoneU64 && firstTomb < 0) firstTomb = static_cast<int32_t>(idx);
        if (e.hkey == 0ULL) {
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : idx;
            if (firstTomb < 0) d.viewLiveCount++;
            d.views[dst] = val;
            return;
        }
        idx = (idx + 1u) & mask;
    }
    if (firstTomb >= 0) d.views[firstTomb] = val;
}

static void eraseViewLocked(DeviceSlot& d, VkImageView v) {
    uint64_t hk = handleKey64(v);
    if (hk == 0ULL || hk == kTombstoneU64) return;
    const uint32_t mask = kMaxImageViews - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxImageViews; ++step) {
        ViewMeta& e = d.views[idx];
        if (e.hkey == hk) {
            e = ViewMeta{};
            e.hkey = kTombstoneU64;
            return;
        }
        if (e.hkey == 0ULL) return;
        idx = (idx + 1u) & mask;
    }
}

static const RenderPassMeta* findRenderPassLocked(const DeviceSlot& d, VkRenderPass rp) {
    uint64_t hk = handleKey64(rp);
    if (hk == 0ULL || hk == kTombstoneU64) return nullptr;
    const uint32_t mask = kMaxRenderPasses - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxRenderPasses; ++step) {
        const RenderPassMeta& e = d.renderPasses[idx];
        if (e.hkey == hk) return &e;
        if (e.hkey == 0ULL) return nullptr;
        idx = (idx + 1u) & mask;
    }
    return nullptr;
}

static void upsertRenderPassLocked(DeviceSlot& d, const RenderPassMeta& val) {
    if (val.hkey == 0ULL || val.hkey == kTombstoneU64) return;
    if (d.rpLiveCount * 4u >= kMaxRenderPasses * 3u) {
        memset(d.renderPasses, 0, sizeof(d.renderPasses));
        d.rpLiveCount = 0u;
    }
    const uint32_t mask = kMaxRenderPasses - 1u;
    uint32_t idx = hashHandle64(val.hkey, mask);
    int32_t firstTomb = -1;
    for (uint32_t step = 0u; step < kMaxRenderPasses; ++step) {
        RenderPassMeta& e = d.renderPasses[idx];
        if (e.hkey == val.hkey) { e = val; return; }
        if (e.hkey == kTombstoneU64 && firstTomb < 0) firstTomb = static_cast<int32_t>(idx);
        if (e.hkey == 0ULL) {
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : idx;
            if (firstTomb < 0) d.rpLiveCount++;
            d.renderPasses[dst] = val;
            return;
        }
        idx = (idx + 1u) & mask;
    }
    if (firstTomb >= 0) d.renderPasses[firstTomb] = val;
}

static void eraseRenderPassLocked(DeviceSlot& d, VkRenderPass rp) {
    uint64_t hk = handleKey64(rp);
    if (hk == 0ULL || hk == kTombstoneU64) return;
    const uint32_t mask = kMaxRenderPasses - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxRenderPasses; ++step) {
        RenderPassMeta& e = d.renderPasses[idx];
        if (e.hkey == hk) {
            e = RenderPassMeta{};
            e.hkey = kTombstoneU64;
            return;
        }
        if (e.hkey == 0ULL) return;
        idx = (idx + 1u) & mask;
    }
}

static bool isSwapchainImageKeyLocked(const DeviceSlot& d, uint64_t hk) {
    if (hk == 0ULL || hk == kTombstoneU64) return false;
    for (uint32_t i = 0u; i < d.swapchainImgCount; ++i) {
        if (handleKey64(d.swapchainImages[i]) == hk) return true;
    }
    return false;
}

static bool isPresentSrcImgKeyLocked(const DeviceSlot& d, uint64_t hk) {
    if (hk == 0ULL || hk == kTombstoneU64) return false;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (d.presentSrcImgs[i] == hk) return true;
    }
    return false;
}

static const FramebufferMeta* findFramebufferLocked(const DeviceSlot& d, VkFramebuffer fb) {
    uint64_t hk = handleKey64(fb);
    if (hk == 0ULL || hk == kTombstoneU64) return nullptr;
    const uint32_t mask = kMaxFramebuffers - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxFramebuffers; ++step) {
        const FramebufferMeta& e = d.framebuffers[idx];
        if (e.hkey == hk) return &e;
        if (e.hkey == 0ULL) return nullptr;
        idx = (idx + 1u) & mask;
    }
    return nullptr;
}

static void releaseFramebufferResourcesLocked(DeviceSlot& d, FramebufferMeta& e) {
    if (e.sharedExtIdx >= 0 && static_cast<uint32_t>(e.sharedExtIdx) < kMaxSharedExtents) {
        if (d.sharedExtents[e.sharedExtIdx].fbRefCount > 0u) {
            d.sharedExtents[e.sharedExtIdx].fbRefCount--;
        }
        e.sharedExtIdx = -1;
    }
    if (e.fallbackView != VK_NULL_HANDLE && d.DestroyImageView) {
        d.DestroyImageView(d.device, e.fallbackView, nullptr);
        e.fallbackView = VK_NULL_HANDLE;
    }
    if (e.fallbackImg != VK_NULL_HANDLE && d.DestroyImage) {
        d.DestroyImage(d.device, e.fallbackImg, nullptr);
        e.fallbackImg = VK_NULL_HANDLE;
    }
    if (e.fallbackMem != VK_NULL_HANDLE && d.FreeMemory) {
        d.FreeMemory(d.device, e.fallbackMem, nullptr);
        e.fallbackMem = VK_NULL_HANDLE;
    }
}

static void compactFramebuffersLocked(DeviceSlot& d) {
    static FramebufferMeta scratch[kMaxFramebuffers];
    uint32_t liveCnt = 0u;
    for (uint32_t i = 0u; i < kMaxFramebuffers; ++i) {
        if (d.framebuffers[i].hkey != 0ULL && d.framebuffers[i].hkey != kTombstoneU64) {
            scratch[liveCnt++] = d.framebuffers[i];
        }
    }
    memset(d.framebuffers, 0, sizeof(d.framebuffers));
    d.fbLiveCount = 0u;
    const uint32_t mask = kMaxFramebuffers - 1u;
    for (uint32_t k = 0u; k < liveCnt; ++k) {
        uint32_t idx = hashHandle64(scratch[k].hkey, mask);
        for (uint32_t step = 0u; step < kMaxFramebuffers; ++step) {
            if (d.framebuffers[idx].hkey == 0ULL) {
                d.framebuffers[idx] = scratch[k];
                d.fbLiveCount++;
                break;
            }
            idx = (idx + 1u) & mask;
        }
    }
}

static void upsertFramebufferLocked(DeviceSlot& d, const FramebufferMeta& val) {
    if (val.hkey == 0ULL || val.hkey == kTombstoneU64) return;
    if (d.fbLiveCount * 4u >= kMaxFramebuffers * 3u) {
        compactFramebuffersLocked(d);
    }
    const uint32_t mask = kMaxFramebuffers - 1u;
    uint32_t idx = hashHandle64(val.hkey, mask);
    int32_t firstTomb = -1;
    for (uint32_t step = 0u; step < kMaxFramebuffers; ++step) {
        FramebufferMeta& e = d.framebuffers[idx];
        if (e.hkey == val.hkey) {
            releaseFramebufferResourcesLocked(d, e);
            e = val;
            if (e.sharedExtIdx >= 0 && static_cast<uint32_t>(e.sharedExtIdx) < kMaxSharedExtents) {
                d.sharedExtents[e.sharedExtIdx].fbRefCount++;
            }
            return;
        }
        if (e.hkey == kTombstoneU64 && firstTomb < 0) firstTomb = static_cast<int32_t>(idx);
        if (e.hkey == 0ULL) {
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : idx;
            if (firstTomb < 0) d.fbLiveCount++;
            d.framebuffers[dst] = val;
            if (val.sharedExtIdx >= 0 && static_cast<uint32_t>(val.sharedExtIdx) < kMaxSharedExtents) {
                d.sharedExtents[val.sharedExtIdx].fbRefCount++;
            }
            return;
        }
        idx = (idx + 1u) & mask;
    }
    if (firstTomb >= 0) {
        d.framebuffers[firstTomb] = val;
        if (val.sharedExtIdx >= 0 && static_cast<uint32_t>(val.sharedExtIdx) < kMaxSharedExtents) {
            d.sharedExtents[val.sharedExtIdx].fbRefCount++;
        }
    }
}

static void eraseFramebufferLocked(DeviceSlot& d, VkFramebuffer fb) {
    uint64_t hk = handleKey64(fb);
    if (hk == 0ULL || hk == kTombstoneU64) return;
    const uint32_t mask = kMaxFramebuffers - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxFramebuffers; ++step) {
        FramebufferMeta& e = d.framebuffers[idx];
        if (e.hkey == hk) {
            releaseFramebufferResourcesLocked(d, e);
            e = FramebufferMeta{};
            e.hkey = kTombstoneU64;
            return;
        }
        if (e.hkey == 0ULL) return;
        idx = (idx + 1u) & mask;
    }
}

static const PipeMeta* findPipeLocked(const DeviceSlot& d, VkPipeline p) {
    uint64_t hk = handleKey64(p);
    if (hk == 0ULL || hk == kTombstoneU64) return nullptr;
    const uint32_t mask = kMaxPipelines - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxPipelines; ++step) {
        const PipeMeta& e = d.pipes[idx];
        if (e.hkey == hk) return &e;
        if (e.hkey == 0ULL) return nullptr;
        idx = (idx + 1u) & mask;
    }
    return nullptr;
}

static void upsertPipeLocked(DeviceSlot& d, const PipeMeta& val) {
    uint64_t hk = val.hkey;
    if (hk == 0ULL || hk == kTombstoneU64) return;
    if (d.pipeLiveCount * 4u >= kMaxPipelines * 3u) {
        memset(d.pipes, 0, sizeof(d.pipes));
        d.pipeLiveCount = 0u;
    }
    const uint32_t mask = kMaxPipelines - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    int32_t firstTomb = -1;
    for (uint32_t step = 0u; step < kMaxPipelines; ++step) {
        PipeMeta& e = d.pipes[idx];
        if (e.hkey == hk) { e = val; return; }
        if (e.hkey == kTombstoneU64 && firstTomb < 0) firstTomb = static_cast<int32_t>(idx);
        if (e.hkey == 0ULL) {
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : idx;
            if (firstTomb < 0) d.pipeLiveCount++;
            d.pipes[dst] = val;
            return;
        }
        idx = (idx + 1u) & mask;
    }
    if (firstTomb >= 0) d.pipes[firstTomb] = val;
}

static void erasePipeLocked(DeviceSlot& d, VkPipeline p) {
    uint64_t hk = handleKey64(p);
    if (hk == 0ULL || hk == kTombstoneU64) return;
    const uint32_t mask = kMaxPipelines - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxPipelines; ++step) {
        PipeMeta& e = d.pipes[idx];
        if (e.hkey == hk) {
            e = PipeMeta{};
            e.hkey = kTombstoneU64;
            return;
        }
        if (e.hkey == 0ULL) return;
        idx = (idx + 1u) & mask;
    }
}

static CmdBufMeta* findCmdBufLocked(DeviceSlot& d, VkCommandBuffer cb) {
    uint64_t hk = handleKeyPtr(cb);
    if (hk == 0ULL || hk == kTombstoneU64) return nullptr;
    const uint32_t mask = kMaxCmdBuffers - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxCmdBuffers; ++step) {
        CmdBufMeta& e = d.cbs[idx];
        if (e.hkey == hk) return &e;
        if (e.hkey == 0ULL) return nullptr;
        idx = (idx + 1u) & mask;
    }
    return nullptr;
}

static void linkCbToPoolLocked(DeviceSlot& d, uint32_t cbIdx, uint32_t poolIdx) {
    if (cbIdx >= kMaxCmdBuffers || poolIdx >= kMaxCmdPools) return;
    CmdBufMeta& cb = d.cbs[cbIdx];
    CmdPoolMeta& pm = d.pools[poolIdx];
    cb.poolSlotPlus1 = static_cast<uint16_t>(poolIdx + 1u);
    cb.prevInPoolPlus1 = 0u;
    cb.nextInPoolPlus1 = pm.headCbPlus1;
    if (pm.headCbPlus1 > 0u && static_cast<uint32_t>(pm.headCbPlus1 - 1u) < kMaxCmdBuffers) {
        d.cbs[pm.headCbPlus1 - 1u].prevInPoolPlus1 = static_cast<uint16_t>(cbIdx + 1u);
    }
    pm.headCbPlus1 = static_cast<uint16_t>(cbIdx + 1u);
}

static void unlinkCbFromPoolLocked(DeviceSlot& d, uint32_t cbIdx) {
    if (cbIdx >= kMaxCmdBuffers) return;
    CmdBufMeta& cb = d.cbs[cbIdx];
    if (cb.poolSlotPlus1 == 0u) return;
    const uint32_t poolIdx = static_cast<uint32_t>(cb.poolSlotPlus1 - 1u);
    if (cb.prevInPoolPlus1 > 0u && static_cast<uint32_t>(cb.prevInPoolPlus1 - 1u) < kMaxCmdBuffers) {
        d.cbs[cb.prevInPoolPlus1 - 1u].nextInPoolPlus1 = cb.nextInPoolPlus1;
    } else if (poolIdx < kMaxCmdPools && d.pools[poolIdx].headCbPlus1 == static_cast<uint16_t>(cbIdx + 1u)) {
        d.pools[poolIdx].headCbPlus1 = cb.nextInPoolPlus1;
    }
    if (cb.nextInPoolPlus1 > 0u && static_cast<uint32_t>(cb.nextInPoolPlus1 - 1u) < kMaxCmdBuffers) {
        d.cbs[cb.nextInPoolPlus1 - 1u].prevInPoolPlus1 = cb.prevInPoolPlus1;
    }
    cb.poolSlotPlus1 = 0u;
    cb.prevInPoolPlus1 = 0u;
    cb.nextInPoolPlus1 = 0u;
}

static void upsertCmdBufLocked(DeviceSlot& d, const CmdBufMeta& val, int32_t poolSlotIdx) {
    if (val.hkey == 0ULL || val.hkey == kTombstoneU64) return;
    const uint32_t mask = kMaxCmdBuffers - 1u;
    uint32_t idx = hashHandle64(val.hkey, mask);
    int32_t firstTomb = -1;
    uint32_t placedIdx = UINT32_MAX;
    for (uint32_t step = 0u; step < kMaxCmdBuffers; ++step) {
        CmdBufMeta& e = d.cbs[idx];
        if (e.hkey == val.hkey) {
            unlinkCbFromPoolLocked(d, idx);
            e = val;
            placedIdx = idx;
            break;
        }
        if (e.hkey == kTombstoneU64 && firstTomb < 0) firstTomb = static_cast<int32_t>(idx);
        if (e.hkey == 0ULL) {
            uint32_t dst = (firstTomb >= 0) ? static_cast<uint32_t>(firstTomb) : idx;
            if (firstTomb < 0) d.cbLiveCount++;
            d.cbs[dst] = val;
            placedIdx = dst;
            break;
        }
        idx = (idx + 1u) & mask;
    }
    if (placedIdx == UINT32_MAX && firstTomb >= 0) {
        d.cbs[firstTomb] = val;
        placedIdx = static_cast<uint32_t>(firstTomb);
    }
    if (placedIdx < kMaxCmdBuffers) {
        if (poolSlotIdx >= 0 && static_cast<uint32_t>(poolSlotIdx) < kMaxCmdPools) {
            linkCbToPoolLocked(d, placedIdx, static_cast<uint32_t>(poolSlotIdx));
        } else {
            d.hasUnpooledCbs = true;
        }
    }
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
                r.lastSubmitSerial = 0ULL;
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
    cbm.submittedOnce = false;
    cbm.inSuspendedChain = false;
    cbm.hasBoundGraphicsPipe = false;
    cbm.boundPipePatched = true;
    cbm.boundHasDynamicFsr = false;
    cbm.curDepthTest = 0u;
    cbm.curDepthWrite = 0u;
    cbm.curDepthCmpAlways = 0u;
    cbm.sharedExtentMask = 0ULL;
    cbm.neutralExtentMask = 0ULL;
    cbm.activeSwapView = VK_NULL_HANDLE;
    cbm.activeSwapImage = VK_NULL_HANDLE;
    cbm.inFlatPass = false;
    cbm.openFlatUse = FlatRecordedUse{};
    cbm.secSummary = FlatPassSummary{};
    cbm.flatUseCount = 0u;
}

static void destroySharedExtentLocked(DeviceSlot& d, SharedExtentRate& se) {
    if (!se.allocated) return;
    if (se.view && d.DestroyImageView) d.DestroyImageView(d.device, se.view, nullptr);
    if (se.image && d.DestroyImage) d.DestroyImage(d.device, se.image, nullptr);
    if (se.imageMem && d.FreeMemory) d.FreeMemory(d.device, se.imageMem, nullptr);
    se = SharedExtentRate{};
}

static void destroyUploadSlotBufferLocked(DeviceSlot& d, UploadRingSlot& us) {
    if (us.mapped && d.UnmapMemory) d.UnmapMemory(d.device, us.mem);
    if (us.buf && d.DestroyBuffer) d.DestroyBuffer(d.device, us.buf, nullptr);
    if (us.mem && d.FreeMemory) d.FreeMemory(d.device, us.mem, nullptr);
    if (us.cpuScratch) {
        free(us.cpuScratch);
        us.cpuScratch = nullptr;
    }
    us.buf = VK_NULL_HANDLE;
    us.mem = VK_NULL_HANDLE;
    us.mapped = nullptr;
    us.capacity = 0u;
}

static inline uint8_t maxFragForSampleCount(bool hwHas4x4, uint32_t maxRasterSamples,
                                            uint32_t maxCoverageSamples, VkSampleCountFlagBits samples) {
    const uint32_t s = static_cast<uint32_t>(samples);
    if (s == 0u || (s & (s - 1u)) != 0u || s > maxRasterSamples) return 0u;
    if (hwHas4x4 && 16u * s <= maxCoverageSamples) return 4u; // 1x MSAA -> up to 4x4 (16 <= 16)
    if (4u * s <= maxCoverageSamples) return 2u;              // 2x / 4x MSAA -> up to 2x2 (8, 16 <= 16)
    return 0u;
}

static int32_t acquireSharedExtentLocked(
    DeviceSlot& d, uint32_t renderW, uint32_t renderH, uint8_t sampleFragCap = 4u, uint8_t eyeSlot = 0u,
    uint8_t directSubmit = 0u, uint64_t colorKey = 0ULL, uint64_t depthKey = 0ULL
) {
    if (d.uploadPool == VK_NULL_HANDLE || sampleFragCap < 2u) return -1;
    uint32_t rateW = 0u, rateH = 0u;
    sfFlatVrsRateExtent(renderW, renderH, rateW, rateH);
    if (rateW == 0u || rateH == 0u) return -1;
    const uint16_t defSubW = static_cast<uint16_t>(renderW > 65535u ? 65535u : renderW);
    const uint16_t defSubH = static_cast<uint16_t>(renderH > 65535u ? 65535u : renderH);

    int32_t freeIdx = -1;
    for (uint32_t i = 0; i < kMaxSharedExtents; ++i) {
        SharedExtentRate& se = d.sharedExtents[i];
        if (se.allocated && se.renderW == renderW && se.renderH == renderH &&
            se.sampleFragCap == sampleFragCap && se.eyeSlot == eyeSlot && se.directSubmit == directSubmit &&
            se.colorKey == colorKey && se.depthKey == depthKey) {
            se.lastUsedSerial = d.submitSerial;
            return static_cast<int32_t>(i);
        }
        if (!se.allocated && freeIdx < 0) freeIdx = static_cast<int32_t>(i);
    }
    if (freeIdx < 0) {
        // Protect slots referenced by off-lock uploads, currently recording CBs, and pending/reusable recorded CBs
        uint64_t strictMask = d.uploadingExtentMask;
        uint64_t fullMask   = d.uploadingExtentMask;
        for (uint32_t ci = 0u; ci < kMaxCmdBuffers; ++ci) {
            const CmdBufMeta& cbm = d.cbs[ci];
            if (cbm.hkey == 0ULL || cbm.hkey == kTombstoneU64) continue;
            const uint64_t cbBits = (cbm.sharedExtentMask | cbm.neutralExtentMask);
            if (cbBits == 0ULL) continue;
            if (cbm.recording) {
                strictMask |= cbBits;
                fullMask   |= cbBits;
            } else if (!cbm.submittedOnce || !cbm.oneTimeSubmit) {
                fullMask |= cbBits;
            }
        }
        auto pickLru = [&](uint64_t pinMask) -> int32_t {
            int32_t best = -1;
            uint64_t bestSer = ~uint64_t(0);
            // Prefer re-keying a matching-(rateW, rateH) slot in place so zero VkImage/VkImageView destruction occurs!
            for (uint32_t pass = 0u; pass < 2u && best < 0; ++pass) {
                for (uint32_t i = 0; i < kMaxSharedExtents; ++i) {
                    const SharedExtentRate& se = d.sharedExtents[i];
                    if (!se.allocated || se.fbRefCount > 0u || (pinMask & (1ULL << i)) != 0ULL) continue;
                    if (pass == 0u && (se.rateW != rateW || se.rateH != rateH)) continue;
                    if (se.lastUsedSerial < bestSer) {
                        bestSer = se.lastUsedSerial;
                        best = static_cast<int32_t>(i);
                    }
                }
            }
            return best;
        };
        int32_t lruIdx = pickLru(fullMask);
        if (lruIdx < 0) lruIdx = pickLru(strictMask);
        if (lruIdx >= 0) {
            SharedExtentRate& ev = d.sharedExtents[lruIdx];
            if (ev.rateW == rateW && ev.rateH == rateH && ev.image != VK_NULL_HANDLE && ev.view != VK_NULL_HANDLE) {
                // Safe in-place re-key: preserves VkImage & VkImageView while forcing a fresh upload at next submit!
                ev.sampleFragCap = sampleFragCap;
                ev.eyeSlot = eyeSlot;
                ev.directSubmit = directSubmit;
                ev.vFlip = 0u;
                ev.subX = 0u;
                ev.subY = 0u;
                ev.subW = defSubW;
                ev.subH = defSubH;
                ev.colorKey = colorKey;
                ev.depthKey = depthKey;
                ev.renderW = renderW;
                ev.renderH = renderH;
                ev.lastColorImg = VK_NULL_HANDLE;
                ev.lastResolveImg = VK_NULL_HANDLE;
                ev.uploadedKey.valid = false;
                ev.lastUsedSerial = d.submitSerial;
                return lruIdx;
            }
            if (d.WaitForFences && d.ResetFences) {
                for (uint32_t ui = 0u; ui < kNumUploadSlots; ++ui) {
                    if (d.uploadSlots[ui].inFlight && d.uploadSlots[ui].fence != VK_NULL_HANDLE) {
                        if (d.WaitForFences(d.device, 1u, &d.uploadSlots[ui].fence, VK_TRUE, 50000000ULL) != VK_SUCCESS) {
                            d.poolExhaustions++;
                            return -1;
                        }
                        d.ResetFences(d.device, 1u, &d.uploadSlots[ui].fence);
                        d.uploadSlots[ui].inFlight = false;
                    }
                }
            } else if (d.WaitForFences) {
                d.poolExhaustions++;
                return -1;
            }
            destroySharedExtentLocked(d, ev);
            freeIdx = lruIdx;
        } else {
            d.poolExhaustions++;
            return -1;
        }
    }

    SharedExtentRate ne{};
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
    if (d.CreateImage(d.device, &ici, nullptr, &ne.image) != VK_SUCCESS) return -1;

    VkMemoryRequirements imr{};
    d.GetImageMemoryRequirements(d.device, ne.image, &imr);
    uint32_t imt = findMemoryType(d.memProps, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imt == UINT32_MAX) imt = findMemoryType(d.memProps, imr.memoryTypeBits, 0);
    if (imt == UINT32_MAX) {
        d.DestroyImage(d.device, ne.image, nullptr);
        return -1;
    }
    VkMemoryAllocateInfo iai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, imr.size, imt};
    if (d.AllocateMemory(d.device, &iai, nullptr, &ne.imageMem) != VK_SUCCESS) {
        d.DestroyImage(d.device, ne.image, nullptr);
        return -1;
    }
    d.BindImageMemory(d.device, ne.image, ne.imageMem, 0);

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = ne.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8_UINT;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (d.CreateImageView(d.device, &vci, nullptr, &ne.view) != VK_SUCCESS) {
        d.DestroyImage(d.device, ne.image, nullptr);
        d.FreeMemory(d.device, ne.imageMem, nullptr);
        return -1;
    }

    ne.allocated = true;
    ne.layoutInitialized = false;
    ne.sampleFragCap = sampleFragCap;
    ne.eyeSlot = eyeSlot;
    ne.directSubmit = directSubmit;
    ne.vFlip = 0u;
    ne.subX = 0u;
    ne.subY = 0u;
    ne.subW = defSubW;
    ne.subH = defSubH;
    ne.fbRefCount = 0u;
    ne.colorKey = colorKey;
    ne.depthKey = depthKey;
    ne.lastUsedSerial = d.submitSerial;
    ne.renderW = renderW;
    ne.renderH = renderH;
    ne.rateW = rateW;
    ne.rateH = rateH;
    d.sharedExtents[freeIdx] = ne;

    uint32_t usedCnt = 0u;
    for (uint32_t i = 0; i < kMaxSharedExtents; ++i) {
        if (d.sharedExtents[i].allocated) ++usedCnt;
    }
    if (usedCnt > d.highWaterResources) d.highWaterResources = usedCnt;
    return freeIdx;
}

static bool ensureUploadSlotCapacityLocked(DeviceSlot& d, UploadRingSlot& us, VkDeviceSize minBytes) {
    if (!us.cpuScratch) {
        us.cpuScratch = static_cast<uint8_t*>(malloc(kCpuCacheMaxTiles));
        if (!us.cpuScratch) return false;
    }
    if (us.buf != VK_NULL_HANDLE && us.mapped != nullptr && us.capacity >= minBytes) return true;
    uint8_t* keepScratch = us.cpuScratch;
    us.cpuScratch = nullptr;
    destroyUploadSlotBufferLocked(d, us);
    us.cpuScratch = keepScratch;
    VkDeviceSize atom = d.nonCoherentAtomSize > 0u ? d.nonCoherentAtomSize : 64u;
    VkDeviceSize target = minBytes < kCpuCacheMaxTiles ? kCpuCacheMaxTiles : minBytes;
    VkDeviceSize allocSz = ((target + atom - 1u) / atom) * atom;

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = allocSz;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (d.CreateBuffer(d.device, &bci, nullptr, &us.buf) != VK_SUCCESS) return false;

    VkMemoryRequirements bmr{};
    d.GetBufferMemoryRequirements(d.device, us.buf, &bmr);
    bool coherent = true;
    // Prefer HOST_CACHED coherent LPDDR5X memory on ARM64 so CPU tile writes run at full L1 speed!
    uint32_t bmt = findMemoryType(d.memProps, bmr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (bmt == UINT32_MAX) {
        bmt = findMemoryType(d.memProps, bmr.memoryTypeBits,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (bmt == UINT32_MAX) {
        coherent = false;
        bmt = findMemoryType(d.memProps, bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    }
    if (bmt == UINT32_MAX) {
        d.DestroyBuffer(d.device, us.buf, nullptr);
        us.buf = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo bai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bmr.size, bmt};
    if (d.AllocateMemory(d.device, &bai, nullptr, &us.mem) != VK_SUCCESS) {
        d.DestroyBuffer(d.device, us.buf, nullptr);
        us.buf = VK_NULL_HANDLE;
        return false;
    }
    d.BindBufferMemory(d.device, us.buf, us.mem, 0);
    void* ptr = nullptr;
    if (d.MapMemory(d.device, us.mem, 0, allocSz, 0, &ptr) != VK_SUCCESS || !ptr) {
        destroyUploadSlotBufferLocked(d, us);
        return false;
    }
    us.hostCoherent = coherent;
    us.mapped = static_cast<uint8_t*>(ptr);
    us.capacity = allocSz;
    return true;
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
            r.lastSubmitSerial = 0ULL;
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
    nr.lastSubmitSerial = 0ULL;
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

static const SfVrSharedGazeState* resolveVrSharedGazeLocked() {
    const char* s = getenv("SF_VR_GAZE_ADDR");
    if (!s || !s[0]) {
        gGate.vrSharedGaze = nullptr;
        gGate.lastGazeAddrEnv[0] = '\0';
        return nullptr;
    }
    if (gGate.vrSharedGaze != nullptr &&
        strncmp(s, gGate.lastGazeAddrEnv, sizeof(gGate.lastGazeAddrEnv) - 1) == 0) {
        return gGate.vrSharedGaze;
    }
    strncpy(gGate.lastGazeAddrEnv, s, sizeof(gGate.lastGazeAddrEnv) - 1);
    gGate.lastGazeAddrEnv[sizeof(gGate.lastGazeAddrEnv) - 1] = '\0';
    gGate.vrSharedGaze = sfParseVrSharedGazeEnv(s, static_cast<int>(getpid()));
    return gGate.vrSharedGaze;
}

static void syncVrConfigToFlatFieldsLocked(DeviceSlot& d) {
    d.cfg.enabled     = (d.vrSceneVrs > 0);
    d.cfg.mode        = (d.vrSceneVrs > 0) ? SF_FLAT_MODE_THEATER_VRS : SF_FLAT_MODE_OBSERVE;
    d.cfg.eyetrack    = (d.vrEyeTrackMode != 0);
    d.cfg.maxFragment = (d.vrSceneVrs >= 2) ? 4u : 2u;
    d.cfg.fpsLimit    = 0u;
    d.cfg.debug       = false;
}

static void applyVrLiveIniToDeviceLocked(DeviceSlot& d, const char* buf) {
    SfLiveConfig parsed{};
    sfParseLiveIniBuffer(buf, parsed, false, true);
    if (parsed.seenMask & SF_SEEN_SCENEVRS)  d.vrSceneVrs     = parsed.sceneVrs;
    if (parsed.seenMask & SF_SEEN_EYETRACK)  d.vrEyeTrackMode = parsed.eyeTrackMode;
    if (parsed.seenMask & SF_SEEN_GAZE_X)    d.vrSynthGazeX   = parsed.synthGazeX;
    if (parsed.seenMask & SF_SEEN_GAZE_Y)    d.vrSynthGazeY   = parsed.synthGazeY;
    if (parsed.seenMask & SF_SEEN_ROI)       d.vrRoiLowPx     = parsed.roiLowPx;
    if (parsed.seenMask & SF_SEEN_RENDER_PX) d.vrRenderPx     = parsed.renderPx;
    if (parsed.seenMask & SF_SEEN_MODE) {
        d.vrIsSgsr2 = (parsed.dispMode == SF_DISP_SGSR2 || parsed.dispMode == SF_DISP_SGSR2_SPLIT);
    }
    syncVrConfigToFlatFieldsLocked(d);
}

struct VrSceneGazeSnapshot {
    bool     forceNeutral = false;
    bool     eyeTrackLive = false;
    float    u[2]         = {0.5f, 0.5f};
    float    v[2]         = {0.5f, 0.5f};
    float    foveaFrac    = 0.28f;
    float    midFrac      = 0.45f;
    float    gazeAgeMs    = 0.0f;
    uint64_t cacheHash    = 1ULL;
};

static void readVrSceneGazeSnapshotUnlocked(
    const SfVrSharedGazeState* sh, const char* brokerPath,
    int32_t eyeTrackMode, float synthX, float synthY, int32_t roiLowPx, bool isSgsr2,
    uint64_t nowNs, VrSceneGazeSnapshot& out
) {
    out = VrSceneGazeSnapshot{};
    float roiFrac = (0.5f * static_cast<float>(((roiLowPx > 0 ? roiLowPx : 616) / 4) * 4) * 1.25f) / 1536.0f;
    bool gotInProc = false;
    bool hasHeldInProcUv = false;

    if (sh != nullptr) {
        for (int spin = 0; spin < 4; ++spin) {
            uint32_t s0 = __atomic_load_n(&sh->seq, __ATOMIC_ACQUIRE);
            if ((s0 & 1u) != 0u) continue;
            float ux0 = 0.5f, uy0 = 0.5f, ux1 = 0.5f, uy1 = 0.5f, rf = roiFrac;
            uint8_t etAct = 0u, ver = 0u, flg = 0u;
            uint64_t sampleNs = 0ULL;
            __atomic_load(&sh->srcUvX[0], &ux0, __ATOMIC_RELAXED);
            __atomic_load(&sh->srcUvY[0], &uy0, __ATOMIC_RELAXED);
            __atomic_load(&sh->srcUvX[1], &ux1, __ATOMIC_RELAXED);
            __atomic_load(&sh->srcUvY[1], &uy1, __ATOMIC_RELAXED);
            __atomic_load(&sh->roiRadiusFrac, &rf, __ATOMIC_RELAXED);
            etAct = __atomic_load_n(&sh->eyeTrackActive, __ATOMIC_RELAXED);
            ver   = __atomic_load_n(&sh->version, __ATOMIC_RELAXED);
            flg   = __atomic_load_n(&sh->flags, __ATOMIC_RELAXED);
            if (ver >= 2u) __atomic_load(&sh->sampleMonoNs, &sampleNs, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            uint32_t s1 = __atomic_load_n(&sh->seq, __ATOMIC_RELAXED);
            if (s0 == s1 && s0 != 0u) {
                bool fresh = (sampleNs != 0ULL && nowNs + 50000000ULL >= sampleNs &&
                              (nowNs <= sampleNs || (nowNs - sampleNs) <= kSfVrSharedGazeMaxStaleNs));
                if (rf >= 0.12f && rf <= 0.75f) roiFrac = rf;
                const bool uvsOk = (ux0 >= 0.0f && ux0 <= 1.0f && uy0 >= 0.0f && uy0 <= 1.0f &&
                                    ux1 >= 0.0f && ux1 <= 1.0f && uy1 >= 0.0f && uy1 <= 1.0f);
                if (ver >= 3u && (flg & SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL) != 0u && fresh) {
                    out.forceNeutral = true;
                    gotInProc = true;
                } else if (fresh && uvsOk) {
                    out.u[0] = ux0; out.v[0] = uy0;
                    out.u[1] = ux1; out.v[1] = uy1;
                    out.eyeTrackLive = (etAct != 0u);
                    hasHeldInProcUv = (etAct == 0u);
                    if (etAct != 0u) {
                        out.gazeAgeMs = (nowNs > sampleNs) ? static_cast<float>(static_cast<double>(nowNs - sampleNs) * 1e-6) : 0.0f;
                    }
                    gotInProc = true;
                }
                break;
            }
        }
    }

    if (!gotInProc) {
        if (eyeTrackMode == 2) {
            float sx = synthX < -1.0f ? -1.0f : (synthX > 1.0f ? 1.0f : synthX);
            float sy = synthY < -1.0f ? -1.0f : (synthY > 1.0f ? 1.0f : synthY);
            out.u[0] = out.u[1] = 0.5f + 0.5f * sx;
            out.v[0] = out.v[1] = 0.5f - 0.5f * sy;
            out.eyeTrackLive = true;
        } else if (eyeTrackMode == 1 && brokerPath && brokerPath[0]) {
            static const SfGazeBrokerPacket* sVrsBrokerShm = nullptr;
            static char sVrsBrokerPath[448] = {};
            static uint64_t sVrsLastOpenNs = 0ULL;

            SfGazeBrokerPacket bp{};
            bool haveBp = false;
            {
                LockGuard lk(gLock);
                if (sVrsBrokerShm != nullptr && strcmp(sVrsBrokerPath, brokerPath) == 0) {
                    haveBp = (sfReadGazeBrokerPacket(sVrsBrokerShm, bp) &&
                              sfIsGazeBrokerPacketFresh(bp, nowNs, 180000000ULL));
                }
            }
            if (!haveBp) {
                bool canTry = false;
                {
                    LockGuard lk(gLock);
                    if (sVrsLastOpenNs == 0ULL || nowNs < sVrsLastOpenNs ||
                        (nowNs - sVrsLastOpenNs) >= 200000000ULL || strcmp(sVrsBrokerPath, brokerPath) != 0) {
                        sVrsLastOpenNs = nowNs;
                        canTry = true;
                    }
                }
                if (canTry) {
                    int bfd = open(brokerPath, O_RDONLY | O_CLOEXEC);
                    if (bfd >= 0) {
                        off_t fsz = lseek(bfd, 0, SEEK_END);
                        if (fsz >= static_cast<off_t>(sizeof(SfGazeBrokerPacket))) {
                            void* mp = mmap(nullptr, sizeof(SfGazeBrokerPacket), PROT_READ, MAP_SHARED, bfd, 0);
                            if (mp != MAP_FAILED && mp != nullptr) {
                                close(bfd);
                                bfd = -1;
                                auto* newShm = static_cast<const SfGazeBrokerPacket*>(mp);
                                const SfGazeBrokerPacket* oldShm = nullptr;
                                {
                                    LockGuard lk(gLock);
                                    oldShm = sVrsBrokerShm;
                                    sVrsBrokerShm = newShm;
                                    strncpy(sVrsBrokerPath, brokerPath, sizeof(sVrsBrokerPath) - 1);
                                    sVrsBrokerPath[sizeof(sVrsBrokerPath) - 1] = '\0';
                                    haveBp = (sfReadGazeBrokerPacket(newShm, bp) &&
                                              sfIsGazeBrokerPacketFresh(bp, nowNs, 180000000ULL));
                                }
                                if (oldShm != nullptr) {
                                    munmap(const_cast<SfGazeBrokerPacket*>(oldShm), sizeof(SfGazeBrokerPacket));
                                }
                            }
                        }
                        if (bfd >= 0) {
                            (void)lseek(bfd, 0, SEEK_SET);
                            ssize_t bn = read(bfd, &bp, sizeof(bp));
                            close(bfd);
                            haveBp = (bn == static_cast<ssize_t>(sizeof(bp)) &&
                                      sfIsGazeBrokerPacketFresh(bp, nowNs, 180000000ULL));
                        }
                    }
                }
            }
            if (haveBp) {
                if (bp.hwValid != 0u && (bp.brokerFlags & SF_GAZE_BROKER_FLAG_FORCE_NEUTRAL) == 0u &&
                    SfStereoGazeFilter::isValidNdcPair(bp.leftNdc[0], bp.leftNdc[1], bp.rightNdc[0], bp.rightNdc[1])) {
                    float lx = bp.leftNdc[0] < -1.0f ? -1.0f : (bp.leftNdc[0] > 1.0f ? 1.0f : bp.leftNdc[0]);
                    float ly = bp.leftNdc[1] < -1.0f ? -1.0f : (bp.leftNdc[1] > 1.0f ? 1.0f : bp.leftNdc[1]);
                    float rx = bp.rightNdc[0] < -1.0f ? -1.0f : (bp.rightNdc[0] > 1.0f ? 1.0f : bp.rightNdc[0]);
                    float ry = bp.rightNdc[1] < -1.0f ? -1.0f : (bp.rightNdc[1] > 1.0f ? 1.0f : bp.rightNdc[1]);
                    out.u[0] = 0.5f + 0.5f * lx; out.v[0] = 0.5f - 0.5f * ly;
                    out.u[1] = 0.5f + 0.5f * rx; out.v[1] = 0.5f - 0.5f * ry;
                    out.eyeTrackLive = true;
                    out.gazeAgeMs = (nowNs > bp.sampleMonoNs)
                                        ? static_cast<float>(static_cast<double>(nowNs - bp.sampleMonoNs) * 1e-6)
                                        : 0.0f;
                    float extraDeg = (bp.protectionMarginDeg > 1.0f) ? (bp.protectionMarginDeg - 1.0f) : 0.0f;
                    if (extraDeg > 10.0f) extraDeg = 10.0f;
                    roiFrac += 0.5f * extraDeg * 0.01745329f;
                }
            }
        }
    }

    float rFov = roiFrac < 0.22f ? 0.22f : (roiFrac > 0.48f ? 0.48f : roiFrac);
    if (isSgsr2) {
        // Keep 1x1 VRS region >= 1.15x wider than SGSR 2's foveal history ROI so coarse peripheral pixels
        // never enter the foveal temporal accumulation kernel during saccades (Astra Section 3.3).
        float minSgsr2 = roiFrac * 1.15f;
        if (minSgsr2 < 0.26f) minSgsr2 = 0.26f;
        if (rFov < minSgsr2) rFov = minSgsr2;
    }
    if (!out.eyeTrackLive && !out.forceNeutral) {
        // When in-process upscaler holds UVs across eye closure / edge dropout, keep VRS locked to that
        // exact held UV; otherwise center on `(0.5, 0.5)` optical sweet spot with >=30% 1x1 radius.
        if (!hasHeldInProcUv) {
            out.u[0] = out.u[1] = 0.5f;
            out.v[0] = out.v[1] = 0.5f;
        }
        if (rFov < 0.30f) rFov = 0.30f;
    }
    float rMid = (rFov * 1.65f > rFov + 0.14f) ? (rFov * 1.65f) : (rFov + 0.14f);
    if (rMid > 0.68f) rMid = 0.68f;
    out.foveaFrac = rFov;
    out.midFrac = rMid;

    // Quantize per-eye UV to ~1/512th (~3.5 px < half an 8x8 tile) so sub-pixel eye jitter doesn't spam uploads
    const uint64_t qL0 = static_cast<uint64_t>(out.u[0] * 512.0f + 0.5f) & 0x3FFULL;
    const uint64_t qL1 = static_cast<uint64_t>(out.v[0] * 512.0f + 0.5f) & 0x3FFULL;
    const uint64_t qR0 = static_cast<uint64_t>(out.u[1] * 512.0f + 0.5f) & 0x3FFULL;
    const uint64_t qR1 = static_cast<uint64_t>(out.v[1] * 512.0f + 0.5f) & 0x3FFULL;
    out.cacheHash = (1ULL << 46u) |
                    (uint64_t(out.forceNeutral ? 2u : (out.eyeTrackLive ? 1u : 0u)) << 44u) |
                    (qL0 << 30u) | (qL1 << 20u) | (qR0 << 10u) | qR1;
}

static bool classifyVrSceneExtentAndSlotLocked(
    DeviceSlot& d, uint32_t extW, uint32_t extH, uint32_t viewMask,
    VkImage color0Img, VkImage resolve0Img, VkAttachmentLoadOp color0LoadOp,
    uint8_t& outEyeSlot, uint8_t& outDirectSubmit
) {
    outEyeSlot = SF_VR_VRS_EYE_LEFT;
    outDirectSubmit = 0u;
    if (extW < 800u || extH < 800u) return false;

    const SfVrSharedGazeState* sh = resolveVrSharedGazeLocked();
    uint32_t shEyeW = 0u, shEyeH = 0u, shFrame = 0u;
    uint64_t subImg0 = 0ULL, subImg1 = 0ULL;
    SfVrSharedGazeMetaSnapshot shMeta{};
    if (sfReadVrSharedGazeMeta(sh, shMeta)) {
        shEyeW  = shMeta.eyeRenderW;
        shEyeH  = shMeta.eyeRenderH;
        shFrame = shMeta.frameIndex;
        subImg0 = shMeta.submitImg[0];
        subImg1 = shMeta.submitImg[1];
    }

    const uint64_t colH = handleKey64(color0Img);
    const uint64_t resH = handleKey64(resolve0Img);
    if (sfIsImgInVrSubmitRing(shMeta, colH) || sfIsImgInVrSubmitRing(shMeta, resH)) {
        outDirectSubmit = 1u;
    }

    if (shFrame != 0u && shFrame != d.vrLastFrameIndex) {
        d.vrLastFrameIndex = shFrame;
        d.vrFrameEyeImgs[0] = VK_NULL_HANDLE;
        d.vrFrameEyeImgs[1] = VK_NULL_HANDLE;
        d.vrSawClearOnEye0 = false;
        d.vrLastEyeSlot = SF_VR_VRS_EYE_LEFT;
    }

    uint32_t refW = (shEyeW >= 512u && shEyeH >= 512u) ? shEyeW : ((d.vrRenderPx >= 512u) ? d.vrRenderPx : 0u);
    uint32_t refH = (shEyeW >= 512u && shEyeH >= 512u) ? shEyeH : ((d.vrRenderPx >= 512u) ? d.vrRenderPx : 0u);

    // Preserve 512x512 / 1024x1024 reflection probes & Source water RTs (`watervrs` in VK_LAYER_SF_vr_msrtss)
    if (extW < 640u || extH < 640u) return false;
    if (extW == 1024u && extH == 1024u && (refW == 0u || refW >= 1200u)) return false;

    auto matchAspect = [](uint32_t w, uint32_t h, uint32_t tw, uint32_t th) -> bool {
        uint64_t lhs = static_cast<uint64_t>(w) * static_cast<uint64_t>(th);
        uint64_t rhs = static_cast<uint64_t>(h) * static_cast<uint64_t>(tw);
        uint64_t diff = (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
        return (diff * 16ULL <= lhs);  // <= 6.25% aspect-ratio match (rejects 16:9 mirrors & 1:1 shadows vs 2:1 SBS)
    };

    if (viewMask == 0x3u) {
        bool matchMv = (refW > 0u)
                           ? (extW * 20u >= refW * 9u && extW * 2u <= refW * 3u && matchAspect(extW, extH, refW, refH))
                           : (extW <= 3600u && extH <= 3600u && extW * 10u >= extH * 7u && extH * 10u >= extW * 7u);
        if (!matchMv) { d.lastRejExtW = extW; d.lastRejExtH = extH; return false; }
        outEyeSlot = SF_VR_VRS_EYE_UNION;
        return true;
    }
    if (viewMask != 0u) return false;

    // Check Side-by-Side (`2*W_int x H_int`, supporting UE4/UE5 `r.ScreenPercentage` 45%..150%) stereo atlas
    bool matchSbs = (refW > 0u)
                        ? (extW * 20u >= (refW * 2u) * 9u && extW * 2u <= (refW * 2u) * 3u &&
                           matchAspect(extW, extH, refW * 2u, refH))
                        : (extH <= 3600u && extW * 4u >= extH * 7u && extW * 4u <= extH * 9u);
    if (matchSbs) {
        outEyeSlot = SF_VR_VRS_EYE_SBS;
        return true;
    }

    // Check Separate Per-Eye (`W_int x H_int`, supporting 55%..150% internal renderScale) pass
    bool matchEye = (refW > 0u)
                        ? (extW * 20u >= refW * 11u && extW * 2u <= refW * 3u && matchAspect(extW, extH, refW, refH))
                        : (extW >= 1100u && extW <= 3600u && extH >= 1100u && extH <= 3600u &&
                           extW * 10u >= extH * 7u && extH * 10u >= extW * 7u);
    if (!matchEye) { d.lastRejExtW = extW; d.lastRejExtH = extH; return false; }

    if (subImg0 != 0ULL && subImg1 != 0ULL && subImg0 != subImg1) {
        if ((colH != 0ULL && colH == subImg0) || (resH != 0ULL && resH == subImg0)) {
            outEyeSlot = SF_VR_VRS_EYE_LEFT;  d.vrLastEyeSlot = 0u; return true;
        }
        if ((colH != 0ULL && colH == subImg1) || (resH != 0ULL && resH == subImg1)) {
            outEyeSlot = SF_VR_VRS_EYE_RIGHT; d.vrLastEyeSlot = 1u; return true;
        }
    }

    // Unverified offscreen eye-sized target (e.g. deferred G-buffer normals/albedo + scene-color per eye):
    // Always use `SF_VR_VRS_EYE_UNION` (binocular union keep-1x1 mask) rather than guessing Left/Right from
    // distinct-image order, guaranteeing neither eye's fovea is ever shaded coarsely!
    (void)color0LoadOp;
    outEyeSlot = SF_VR_VRS_EYE_UNION;
    return true;
}

static void pollLiveConfigIfNeeded(DeviceSlot& d, uint64_t nowNs) {
    if (!d.allowedProcess) return;
    uint64_t prevPoll = __atomic_load_n(&d.lastCfgPollNs, __ATOMIC_RELAXED);
    if (prevPoll != 0ULL && (nowNs - prevPoll) < 200000000ULL) return;
    if (!__atomic_compare_exchange_n(&d.lastCfgPollNs, &prevPoll, nowNs, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        return;
    }

    char path[448] = {};
    bool isVrMode = false;
    {
        LockGuard lk(gLock);
        memcpy(path, gGate.livePath, sizeof(path));
        isVrMode = gGate.vrSceneMode;
    }
    if (!path[0]) return;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[1024] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n > 0) {
        buf[n] = '\0';
        if (isVrMode) {
            LockGuard lk(gLock);
            applyVrLiveIniToDeviceLocked(d, buf);
        } else {
            SfFlatConfig parsed{};
            sfParseFlatConfigIni(buf, static_cast<size_t>(n), parsed);
            LockGuard lk(gLock);
            d.cfg = parsed;
        }
    }
}

static void maybePublishStatusUnlocked(DeviceSlot& d, uint64_t nowNs) {
    if (!d.allowedProcess) return;
    char path[448] = {};
    char reason[48] = {};
    const char* backendName = "flat_vrs";
    SfFlatConfig cfg{};
    int32_t vrSceneVrs = 0;
    uint32_t swW = 0, swH = 0, scW = 0, scH = 0, hwRes = 0, rjW = 0, rjH = 0, subW = 0, subH = 0;
    bool vrsCap = false, appVrs = false, sawGpl = false, vrsFlipY = false;
    uint64_t totPipe = 0, patPipe = 0, gplSub = 0, legRp = 0, rInst = 0, cInst = 0, sInst = 0, secInst = 0, mUp = 0, dbgDrw = 0, nFb = 0, pEx = 0;
    uint64_t rjDep = 0, rjExt = 0, rjFlg = 0, rjVw = 0, rjPn = 0;
    uint64_t flatFlipSel = 0, flatUnflipSel = 0, flatSkipOut = 0;
    float pFps = 0, gpuMs = 0, cov1 = 1, cov2 = 0, cov4 = 0, cpuUs = 0, gazeMs = 0;
    {
        LockGuard lk(gLock);
        if (d.lastStatusWriteNs != 0ULL && (nowNs - d.lastStatusWriteNs) < 250000000ULL) return;
        d.lastStatusWriteNs = nowNs;
        memcpy(path, gGate.statPath, sizeof(path));
        memcpy(reason, d.statusReason, sizeof(reason));
        if (gGate.vrSceneMode) backendName = "vr_scene_vrs";
        cfg = d.cfg;
        vrSceneVrs = d.vrSceneVrs;
        swW = d.swapchainW; swH = d.swapchainH;
        scW = d.lastSceneW; scH = d.lastSceneH;
        subW = d.lastActiveSubW; subH = d.lastActiveSubH;
        rjW = d.lastRejExtW; rjH = d.lastRejExtH;
        vrsCap = d.vrsCapable; appVrs = d.applicationVrs; sawGpl = d.sawGpl; vrsFlipY = d.lastVrVrsFlipY;
        totPipe = d.totalPipelines; patPipe = d.patchedPipelines; gplSub = d.gplSubsets;
        legRp = d.legacyRenderPasses; rInst = d.renderingInstances; cInst = d.candidateInstances;
        sInst = d.selectedInstances; secInst = d.secondaryInstances; mUp = d.mapUploads;
        dbgDrw = d.debugRingDraws;
        nFb = d.neutralFallbacks; pEx = d.poolExhaustions; hwRes = d.highWaterResources;
        rjDep = d.rejNoDepth; rjExt = d.rejExtent; rjFlg = d.rejFlags; rjVw = d.rejView; rjPn = d.rejPNext;
        flatFlipSel = d.flatFlippedSelections;
        flatUnflipSel = d.flatUnflippedSelections;
        flatSkipOut = d.flatSkippedPresentSrc;
        pFps = d.presentFps; gpuMs = d.frameGpuMs;
        cov1 = d.lastCov1x1; cov2 = d.lastCov2x2; cov4 = d.lastCov4x4;
        cpuUs = d.lastCpuMapUs; gazeMs = d.lastGazeAgeMs;
    }
    if (!path[0]) return;
    uint32_t rw = 0, rh = 0;
    sfFlatVrsRateExtent(scW > 0u ? scW : swW, scH > 0u ? scH : swH, rw, rh);
    char buf[2304];
    int n = snprintf(
        buf, sizeof(buf),
        "{\n"
        "  \"schema\": 1,\n"
        "  \"backend\": \"%s\",\n"
        "  \"appid\": %u,\n"
        "  \"pid\": %d,\n"
        "  \"mode\": \"%s\",\n"
        "  \"scene_vrs\": %d,\n"
        "  \"enabled\": %s,\n"
        "  \"debug\": %s,\n"
        "  \"vrs_capable\": %s,\n"
        "  \"application_vrs\": %s,\n"
        "  \"gpl\": %s,\n"
        "  \"vrs_y_flip\": %s,\n"
        "  \"swapchain\": [%u, %u],\n"
        "  \"scene_extent\": [%u, %u],\n"
        "  \"active_viewport\": [%u, %u],\n"
        "  \"last_rej_extent\": [%u, %u],\n"
        "  \"tile_extent\": [8, 8],\n"
        "  \"rate_image\": [%u, %u],\n"
        "  \"fps_limit\": %u,\n"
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
        "  \"flat_passes\": {\"flipped\": %llu, \"unflipped\": %llu, \"skipped_output\": %llu},\n"
        "  \"rejects\": {\"no_depth\": %llu, \"extent\": %llu, \"flags\": %llu, \"view\": %llu, \"pnext\": %llu},\n"
        "  \"coverage_1x1\": %.4f,\n"
        "  \"coverage_2x2\": %.4f,\n"
        "  \"coverage_4x4\": %.4f,\n"
        "  \"reason\": \"%s\"\n"
        "}\n",
        backendName,
        gGate.appid, gGate.pid, sfFlatModeName(cfg.mode),
        vrSceneVrs,
        cfg.enabled ? "true" : "false",
        cfg.debug ? "true" : "false",
        vrsCap ? "true" : "false",
        appVrs ? "true" : "false",
        sawGpl ? "true" : "false",
        vrsFlipY ? "true" : "false",
        swW, swH, scW, scH, subW > 0u ? subW : scW, subH > 0u ? subH : scH, rjW, rjH, rw, rh, cfg.enabled ? cfg.fpsLimit : 0u, pFps, gpuMs, gazeMs, cpuUs,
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
        static_cast<unsigned long long>(flatFlipSel),
        static_cast<unsigned long long>(flatUnflipSel),
        static_cast<unsigned long long>(flatSkipOut),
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

    bool procAllowedForInst = false;
    {
        LockGuard lk(gLock);
        ensureProcessGateLocked();
        procAllowedForInst = gGate.allowed;
    }

    // Ensure VK_KHR_get_physical_device_properties2 is enabled on Vulkan 1.0 instances so FSR feature queries work
    const char* instExts[128] = {};
    VkInstanceCreateInfo modIci{};
    const VkInstanceCreateInfo* useIci = pCreateInfo;
    uint32_t reqApi = (pCreateInfo && pCreateInfo->pApplicationInfo && pCreateInfo->pApplicationInfo->apiVersion != 0u)
                          ? pCreateInfo->pApplicationInfo->apiVersion
                          : VK_API_VERSION_1_0;
    if (procAllowedForInst && pCreateInfo && reqApi < VK_API_VERSION_1_1 && pCreateInfo->enabledExtensionCount < 126u) {
        bool hasGpd2 = false;
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
            if (pCreateInfo->ppEnabledExtensionNames[i] &&
                strcmp(pCreateInfo->ppEnabledExtensionNames[i], VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) == 0) {
                hasGpd2 = true;
                break;
            }
        }
        if (!hasGpd2) {
            uint32_t n = pCreateInfo->enabledExtensionCount;
            for (uint32_t i = 0; i < n; ++i) instExts[i] = pCreateInfo->ppEnabledExtensionNames[i];
            instExts[n++] = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
            modIci = *pCreateInfo;
            modIci.enabledExtensionCount = n;
            modIci.ppEnabledExtensionNames = instExts;
            useIci = &modIci;
        }
    }

    VkResult res = pfnCreate(useIci, pAllocator, pInstance);
    if (res != VK_SUCCESS && useIci != pCreateInfo) {
        res = pfnCreate(pCreateInfo, pAllocator, pInstance);
    }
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
    bool appHasMaint2Ext = false, appHasDepthResolveExt = false, appHasDynRenderExt = false;
    bool appUsesFdm = false;
    bool appAlreadyEnabledVrs = false;
    bool appRequestsDynRender = false;
    bool hasExistingV13Node = false;
    bool hasExistingDynNode = false;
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
            else if (strcmp(ext, VK_KHR_MAINTENANCE_2_EXTENSION_NAME) == 0)    appHasMaint2Ext = true;
            else if (strcmp(ext, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME) == 0) appHasDepthResolveExt = true;
            else if (strcmp(ext, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) == 0) appHasDynRenderExt = true;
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
                hasExistingV13Node = true;
                const auto* v13 = reinterpret_cast<const VkPhysicalDeviceVulkan13Features*>(cur);
                if (v13->dynamicRendering) appRequestsDynRender = true;
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR) {
                hasExistingDynNode = true;
                const auto* dr = reinterpret_cast<const VkPhysicalDeviceDynamicRenderingFeaturesKHR*>(cur);
                if (dr->dynamicRendering) appRequestsDynRender = true;
            }
            cur = cur->pNext;
        }
    }

    bool driverSupportsVrs = false;
    bool hasDynRenderExtOnDev = false;
    bool hasCrp2ExtOnDev = false;
    bool hasDepthResolveExtOnDev = false;
    bool hasMultiviewExtOnDev = false;
    bool hasMaint2ExtOnDev = false;
    bool hwHas4x4 = false;
    uint32_t maxFsrRasterSamples = 1u;
    uint32_t maxFsrCoverageSamples = 4u;
    if (procAllowed && !appUsesFdm && inst &&
        inst->EnumDevExts && inst->GetPhysProps2 && inst->GetPhysFeat2 && inst->GetFmtProps) {
        uint32_t cnt = 0u;
        bool hasFsrExtOnDev = false;
        if (inst->EnumDevExts(physicalDevice, nullptr, &cnt, nullptr) == VK_SUCCESS && cnt > 0u) {
            VkExtensionProperties props[512];
            uint32_t q = cnt > 512u ? 512u : cnt;
            inst->EnumDevExts(physicalDevice, nullptr, &q, props);
            for (uint32_t i = 0; i < q; ++i) {
                const char* en = props[i].extensionName;
                if (strcmp(en, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME) == 0) hasFsrExtOnDev = true;
                else if (strcmp(en, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) == 0) hasDynRenderExtOnDev = true;
                else if (strcmp(en, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME) == 0) hasCrp2ExtOnDev = true;
                else if (strcmp(en, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME) == 0) hasDepthResolveExtOnDev = true;
                else if (strcmp(en, VK_KHR_MULTIVIEW_EXTENSION_NAME) == 0) hasMultiviewExtOnDev = true;
                else if (strcmp(en, VK_KHR_MAINTENANCE_2_EXTENSION_NAME) == 0) hasMaint2ExtOnDev = true;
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
                maxFsrRasterSamples = static_cast<uint32_t>(qProps.maxFragmentShadingRateRasterizationSamples);
                if (maxFsrRasterSamples < 1u) maxFsrRasterSamples = 1u;
                maxFsrCoverageSamples = qProps.maxFragmentShadingRateCoverageSamples;
                if (maxFsrCoverageSamples < 4u) maxFsrCoverageSamples = 4u;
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
    VkPhysicalDeviceDynamicRenderingFeaturesKHR injectedDynRender{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR,
        nullptr,
        VK_TRUE    // dynamicRendering (used for post-pass Gaze Debug Ring on Vulkan 1.0-1.2 legacy RenderPass titles!)
    };
    bool vrsDeviceReady = false;
    bool wantAugment = procAllowed && driverSupportsVrs && !appUsesFdm &&
                       pCreateInfo->enabledExtensionCount < 245u;

    if (procAllowed && driverSupportsVrs && !appUsesFdm && appAlreadyEnabledVrs && appRequestsDynRender) {
        // vkd3d-proton already enabled VK_KHR_fragment_shading_rate + dynamicRendering!
        wantAugment = false;
        vrsDeviceReady = true;
    } else if (wantAugment) {
        uint32_t nExt = pCreateInfo->enabledExtensionCount;
        for (uint32_t i = 0; i < nExt; ++i) extList[i] = pCreateInfo->ppEnabledExtensionNames[i];
        if (inst && inst->apiVersion < VK_API_VERSION_1_1) {
            if (!appHasMaint2Ext && hasMaint2ExtOnDev)       extList[nExt++] = VK_KHR_MAINTENANCE_2_EXTENSION_NAME;
            if (!appHasMultiviewExt && hasMultiviewExtOnDev) extList[nExt++] = VK_KHR_MULTIVIEW_EXTENSION_NAME;
        }
        if (inst && inst->apiVersion < VK_API_VERSION_1_2) {
            if (!appHasMultiviewExt && hasMultiviewExtOnDev) extList[nExt++] = VK_KHR_MULTIVIEW_EXTENSION_NAME;
            if (!appHasCrp2Ext && hasCrp2ExtOnDev)           extList[nExt++] = VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME;
            if (!appHasDepthResolveExt && hasDepthResolveExtOnDev && hasDynRenderExtOnDev) {
                extList[nExt++] = VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME;
            }
        }
        if (!appRequestsDynRender && !appHasDynRenderExt && hasDynRenderExtOnDev &&
            (!inst || inst->apiVersion < VK_API_VERSION_1_3)) {
            extList[nExt++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
        }
        if (!appHasFsrExt) extList[nExt++] = VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
        modDci.enabledExtensionCount = nExt;
        modDci.ppEnabledExtensionNames = extList;

        void* nextHead = const_cast<void*>(modDci.pNext);
        if (!appRequestsDynRender && !hasExistingV13Node && !hasExistingDynNode && hasDynRenderExtOnDev) {
            injectedDynRender.pNext = nextHead;
            nextHead = &injectedDynRender;
        }
        if (appAlreadyEnabledVrs) {
            modDci.pNext = nextHead;
            vrsDeviceReady = true;
        } else if (!existingFsrNode) {
            injectedFsr.pNext = nextHead;
            modDci.pNext = &injectedFsr;
            vrsDeviceReady = true;
        } else {
            wantAugment = false;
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
            resetDeviceSlot(d);
            d.key = k;
            d.device = *pDevice;
            d.physDev = physicalDevice;
            d.inst = inst;
            d.allowedProcess = procAllowed;
            d.vrsCapable = vrsDeviceReady;
            d.applicationVrs = appUsesFdm;
            d.hwHas4x4 = hwHas4x4;
            d.maxFsrRasterSamples = maxFsrRasterSamples;
            d.maxFsrCoverageSamples = maxFsrCoverageSamples;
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
                            if (d.gfxQueueFamily == UINT32_MAX) d.gfxQueueFamily = qf;
                            if (qfp[qf].timestampValidBits >= 32u) {
                                anyTsBits = true;
                                if (d.timerQueueFamily == UINT32_MAX) d.timerQueueFamily = qf;
                            }
                        }
                    }
                }
            }
            if (!anyTsBits) d.timestampPeriodNs = 0.0f;

            d.gdpa = nextGdpa;
            d.DestroyDevice              = reinterpret_cast<PFN_vkDestroyDevice>(nextGdpa(*pDevice, "vkDestroyDevice"));
            d.GetDeviceQueue             = reinterpret_cast<PFN_vkGetDeviceQueue>(nextGdpa(*pDevice, "vkGetDeviceQueue"));
            d.CreateFence                = reinterpret_cast<PFN_vkCreateFence>(nextGdpa(*pDevice, "vkCreateFence"));
            d.DestroyFence               = reinterpret_cast<PFN_vkDestroyFence>(nextGdpa(*pDevice, "vkDestroyFence"));
            d.GetFenceStatus             = reinterpret_cast<PFN_vkGetFenceStatus>(nextGdpa(*pDevice, "vkGetFenceStatus"));
            d.WaitForFences              = reinterpret_cast<PFN_vkWaitForFences>(nextGdpa(*pDevice, "vkWaitForFences"));
            d.ResetFences                = reinterpret_cast<PFN_vkResetFences>(nextGdpa(*pDevice, "vkResetFences"));
            d.CreateRenderPass           = reinterpret_cast<PFN_vkCreateRenderPass>(nextGdpa(*pDevice, "vkCreateRenderPass"));
            d.CreateRenderPass2          = reinterpret_cast<PFN_vkCreateRenderPass2>(nextGdpa(*pDevice, "vkCreateRenderPass2"));
            if (!d.CreateRenderPass2) {
                d.CreateRenderPass2      = reinterpret_cast<PFN_vkCreateRenderPass2>(nextGdpa(*pDevice, "vkCreateRenderPass2KHR"));
            }
            d.DestroyRenderPass          = reinterpret_cast<PFN_vkDestroyRenderPass>(nextGdpa(*pDevice, "vkDestroyRenderPass"));
            d.CreateFramebuffer          = reinterpret_cast<PFN_vkCreateFramebuffer>(nextGdpa(*pDevice, "vkCreateFramebuffer"));
            d.DestroyFramebuffer         = reinterpret_cast<PFN_vkDestroyFramebuffer>(nextGdpa(*pDevice, "vkDestroyFramebuffer"));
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
            d.CmdSetViewportWithCount    = reinterpret_cast<PFN_vkCmdSetViewportWithCount>(nextGdpa(*pDevice, "vkCmdSetViewportWithCount"));
            if (!d.CmdSetViewportWithCount) {
                d.CmdSetViewportWithCount = reinterpret_cast<PFN_vkCmdSetViewportWithCount>(nextGdpa(*pDevice, "vkCmdSetViewportWithCountEXT"));
            }
            d.CmdSetScissor              = reinterpret_cast<PFN_vkCmdSetScissor>(nextGdpa(*pDevice, "vkCmdSetScissor"));
            d.CmdSetDepthTestEnable      = reinterpret_cast<PFN_vkCmdSetDepthTestEnable>(nextGdpa(*pDevice, "vkCmdSetDepthTestEnable"));
            if (!d.CmdSetDepthTestEnable) {
                d.CmdSetDepthTestEnable  = reinterpret_cast<PFN_vkCmdSetDepthTestEnable>(nextGdpa(*pDevice, "vkCmdSetDepthTestEnableEXT"));
            }
            d.CmdSetDepthWriteEnable     = reinterpret_cast<PFN_vkCmdSetDepthWriteEnable>(nextGdpa(*pDevice, "vkCmdSetDepthWriteEnable"));
            if (!d.CmdSetDepthWriteEnable) {
                d.CmdSetDepthWriteEnable = reinterpret_cast<PFN_vkCmdSetDepthWriteEnable>(nextGdpa(*pDevice, "vkCmdSetDepthWriteEnableEXT"));
            }
            d.CmdSetDepthCompareOp       = reinterpret_cast<PFN_vkCmdSetDepthCompareOp>(nextGdpa(*pDevice, "vkCmdSetDepthCompareOp"));
            if (!d.CmdSetDepthCompareOp) {
                d.CmdSetDepthCompareOp   = reinterpret_cast<PFN_vkCmdSetDepthCompareOp>(nextGdpa(*pDevice, "vkCmdSetDepthCompareOpEXT"));
            }
            d.CmdDraw                    = reinterpret_cast<PFN_vkCmdDraw>(nextGdpa(*pDevice, "vkCmdDraw"));
            d.CmdDrawIndexed             = reinterpret_cast<PFN_vkCmdDrawIndexed>(nextGdpa(*pDevice, "vkCmdDrawIndexed"));
            d.CmdDrawIndirect            = reinterpret_cast<PFN_vkCmdDrawIndirect>(nextGdpa(*pDevice, "vkCmdDrawIndirect"));
            d.CmdDrawIndexedIndirect     = reinterpret_cast<PFN_vkCmdDrawIndexedIndirect>(nextGdpa(*pDevice, "vkCmdDrawIndexedIndirect"));
            d.CmdDrawIndirectCount       = reinterpret_cast<PFN_vkCmdDrawIndirectCount>(nextGdpa(*pDevice, "vkCmdDrawIndirectCount"));
            if (!d.CmdDrawIndirectCount) {
                d.CmdDrawIndirectCount   = reinterpret_cast<PFN_vkCmdDrawIndirectCount>(nextGdpa(*pDevice, "vkCmdDrawIndirectCountKHR"));
            }
            d.CmdDrawIndexedIndirectCount = reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCount>(nextGdpa(*pDevice, "vkCmdDrawIndexedIndirectCount"));
            if (!d.CmdDrawIndexedIndirectCount) {
                d.CmdDrawIndexedIndirectCount = reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCount>(nextGdpa(*pDevice, "vkCmdDrawIndexedIndirectCountKHR"));
            }
            d.CmdDrawMultiEXT            = reinterpret_cast<PfnCmdDrawMultiEXT>(nextGdpa(*pDevice, "vkCmdDrawMultiEXT"));
            d.CmdDrawMultiIndexedEXT     = reinterpret_cast<PfnCmdDrawMultiIndexedEXT>(nextGdpa(*pDevice, "vkCmdDrawMultiIndexedEXT"));
            d.CmdExecuteCommands         = reinterpret_cast<PFN_vkCmdExecuteCommands>(nextGdpa(*pDevice, "vkCmdExecuteCommands"));
            d.CmdBeginRenderPass         = reinterpret_cast<PFN_vkCmdBeginRenderPass>(nextGdpa(*pDevice, "vkCmdBeginRenderPass"));
            d.CmdBeginRenderPass2        = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(nextGdpa(*pDevice, "vkCmdBeginRenderPass2"));
            if (!d.CmdBeginRenderPass2) {
                d.CmdBeginRenderPass2    = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(nextGdpa(*pDevice, "vkCmdBeginRenderPass2KHR"));
            }
            d.CmdEndRenderPass           = reinterpret_cast<PFN_vkCmdEndRenderPass>(nextGdpa(*pDevice, "vkCmdEndRenderPass"));
            d.CmdEndRenderPass2          = reinterpret_cast<PFN_vkCmdEndRenderPass2>(nextGdpa(*pDevice, "vkCmdEndRenderPass2"));
            if (!d.CmdEndRenderPass2) {
                d.CmdEndRenderPass2      = reinterpret_cast<PFN_vkCmdEndRenderPass2>(nextGdpa(*pDevice, "vkCmdEndRenderPass2KHR"));
            }
            d.CmdPipelineBarrier         = reinterpret_cast<PFN_vkCmdPipelineBarrier>(nextGdpa(*pDevice, "vkCmdPipelineBarrier"));
            d.CmdClearColorImage         = reinterpret_cast<PFN_vkCmdClearColorImage>(nextGdpa(*pDevice, "vkCmdClearColorImage"));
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
            d.CmdResolveImage            = reinterpret_cast<PFN_vkCmdResolveImage>(nextGdpa(*pDevice, "vkCmdResolveImage"));
            d.CmdResolveImage2           = reinterpret_cast<PFN_vkCmdResolveImage2>(nextGdpa(*pDevice, "vkCmdResolveImage2"));
            if (!d.CmdResolveImage2) {
                d.CmdResolveImage2       = reinterpret_cast<PFN_vkCmdResolveImage2>(nextGdpa(*pDevice, "vkCmdResolveImage2KHR"));
            }
            d.CmdSetFragmentShadingRateKHR = reinterpret_cast<PFN_vkCmdSetFragmentShadingRateKHR>(nextGdpa(*pDevice, "vkCmdSetFragmentShadingRateKHR"));
            d.QueueSubmit                = reinterpret_cast<PFN_vkQueueSubmit>(nextGdpa(*pDevice, "vkQueueSubmit"));
            d.QueueSubmit2               = reinterpret_cast<PFN_vkQueueSubmit2>(nextGdpa(*pDevice, "vkQueueSubmit2"));
            if (!d.QueueSubmit2) {
                d.QueueSubmit2           = reinterpret_cast<PFN_vkQueueSubmit2>(nextGdpa(*pDevice, "vkQueueSubmit2KHR"));
            }

            if (d.allowedProcess && d.timestampPeriodNs > 0.0f && d.timerQueueFamily != UINT32_MAX &&
                pCreateInfo && d.GetDeviceQueue && d.CreateFence && d.DestroyFence && d.GetFenceStatus && d.ResetFences &&
                d.CreateCommandPool && d.AllocateCommandBuffers && d.BeginCommandBuffer && d.EndCommandBuffer &&
                d.CreateQueryPool && d.GetQueryPoolResults && d.CmdResetQueryPool && d.CmdWriteTimestamp) {
                for (uint32_t qi = 0; qi < pCreateInfo->queueCreateInfoCount; ++qi) {
                    const VkDeviceQueueCreateInfo& qci = pCreateInfo->pQueueCreateInfos[qi];
                    if (qci.queueFamilyIndex == d.timerQueueFamily && qci.flags == 0u) {
                        uint32_t cnt = qci.queueCount < kMaxTimerQueues ? qci.queueCount : kMaxTimerQueues;
                        for (uint32_t idx = 0; idx < cnt && d.timerQueueCount < kMaxTimerQueues; ++idx) {
                            VkQueue qh = VK_NULL_HANDLE;
                            d.GetDeviceQueue(*pDevice, d.timerQueueFamily, idx, &qh);
                            if (qh != VK_NULL_HANDLE) d.timerQueues[d.timerQueueCount++] = qh;
                        }
                    }
                }
                if (d.timerQueueCount > 0u) {
                    VkQueryPoolCreateInfo qpci{};
                    qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
                    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
                    qpci.queryCount = kNumFrameTimers * 2u;
                    VkCommandPoolCreateInfo cpci{};
                    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
                    cpci.queueFamilyIndex = d.timerQueueFamily;
                    bool timerOk = (d.CreateQueryPool(*pDevice, &qpci, nullptr, &d.tsPool) == VK_SUCCESS) &&
                                   (d.CreateCommandPool(*pDevice, &cpci, nullptr, &d.timerPool) == VK_SUCCESS);
                    if (timerOk) {
                        VkCommandBufferAllocateInfo cbai{};
                        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                        cbai.commandPool = d.timerPool;
                        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                        cbai.commandBufferCount = kNumFrameTimers * 2u;
                        timerOk = (d.AllocateCommandBuffers(*pDevice, &cbai, d.timerCbs) == VK_SUCCESS);
                    }
                    for (uint32_t fi = 0; timerOk && fi < kNumFrameTimers; ++fi) {
                        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0u};
                        if (d.CreateFence(*pDevice, &fci, nullptr, &d.timerFences[fi]) != VK_SUCCESS) {
                            timerOk = false;
                        }
                    }
                    if (!timerOk) {
                        for (uint32_t fi = 0; fi < kNumFrameTimers; ++fi) {
                            if (d.timerFences[fi]) { d.DestroyFence(*pDevice, d.timerFences[fi], nullptr); d.timerFences[fi] = VK_NULL_HANDLE; }
                        }
                        if (d.timerPool) { d.DestroyCommandPool(*pDevice, d.timerPool, nullptr); d.timerPool = VK_NULL_HANDLE; }
                        if (d.tsPool) { d.DestroyQueryPool(*pDevice, d.tsPool, nullptr); d.tsPool = VK_NULL_HANDLE; }
                        d.timerQueueCount = 0u;
                    }
                }
            }

            if (d.allowedProcess && d.vrsCapable && d.gfxQueueFamily != UINT32_MAX &&
                d.CreateFence && d.DestroyFence && d.GetFenceStatus && d.WaitForFences && d.ResetFences &&
                d.CreateCommandPool && d.AllocateCommandBuffers && d.BeginCommandBuffer && d.EndCommandBuffer) {
                VkCommandPoolCreateInfo upCi{};
                upCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                upCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
                upCi.queueFamilyIndex = d.gfxQueueFamily;
                bool upOk = (d.CreateCommandPool(*pDevice, &upCi, nullptr, &d.uploadPool) == VK_SUCCESS);
                VkCommandBuffer upCbs[kNumUploadSlots]{};
                if (upOk) {
                    VkCommandBufferAllocateInfo cbai{};
                    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                    cbai.commandPool = d.uploadPool;
                    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                    cbai.commandBufferCount = kNumUploadSlots;
                    upOk = (d.AllocateCommandBuffers(*pDevice, &cbai, upCbs) == VK_SUCCESS);
                }
                for (uint32_t ui = 0; upOk && ui < kNumUploadSlots; ++ui) {
                    d.uploadSlots[ui].cb = upCbs[ui];
                    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0u};
                    if (d.CreateFence(*pDevice, &fci, nullptr, &d.uploadSlots[ui].fence) != VK_SUCCESS) {
                        upOk = false;
                    }
                }
                if (!upOk) {
                    for (uint32_t ui = 0; ui < kNumUploadSlots; ++ui) {
                        if (d.uploadSlots[ui].fence) {
                            d.DestroyFence(*pDevice, d.uploadSlots[ui].fence, nullptr);
                            d.uploadSlots[ui].fence = VK_NULL_HANDLE;
                        }
                        d.uploadSlots[ui].cb = VK_NULL_HANDLE;
                    }
                    if (d.uploadPool) { d.DestroyCommandPool(*pDevice, d.uploadPool, nullptr); d.uploadPool = VK_NULL_HANDLE; }
                }
            }

            if (d.allowedProcess) {
                if (gGate.vrSceneMode) {
                    if (const char* envSv = getenv("SF_VR_SCENEVRS"); envSv && envSv[0]) {
                        int sv = atoi(envSv);
                        d.vrSceneVrs = (sv >= 2) ? 2 : ((sv >= 1) ? 1 : 0);
                    }
                    syncVrConfigToFlatFieldsLocked(d);
                }
                // Load initial live.ini immediately so CreateSwapchainKHR / Frame 1 observes accurate initial state
                char lpath[448] = {};
                memcpy(lpath, gGate.livePath, sizeof(lpath));
                if (lpath[0]) {
                    int lfd = open(lpath, O_RDONLY | O_CLOEXEC);
                    if (lfd >= 0) {
                        char lbuf[1024] = {};
                        ssize_t ln = read(lfd, lbuf, sizeof(lbuf) - 1);
                        close(lfd);
                        if (ln > 0) {
                            lbuf[ln] = '\0';
                            if (gGate.vrSceneMode) applyVrLiveIniToDeviceLocked(d, lbuf);
                            else sfParseFlatConfigIni(lbuf, static_cast<size_t>(ln), d.cfg);
                        }
                    }
                }
            }

            if ((!d.CmdBeginRendering && !d.CreateRenderPass2) || !d.CmdPipelineBarrier || !d.CmdCopyBufferToImage ||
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
            for (uint32_t i = 0; i < kMaxFramebuffers; ++i) {
                if (d->framebuffers[i].hkey != 0ULL && d->framebuffers[i].hkey != kTombstoneU64) {
                    releaseFramebufferResourcesLocked(*d, d->framebuffers[i]);
                }
            }
            for (uint32_t i = 0; i < kMaxRateResources; ++i) {
                destroyRateResourceLocked(*d, d->resources[i]);
            }
            for (uint32_t i = 0; i < kMaxSharedExtents; ++i) {
                destroySharedExtentLocked(*d, d->sharedExtents[i]);
            }
            for (uint32_t ui = 0; ui < kNumUploadSlots; ++ui) {
                destroyUploadSlotBufferLocked(*d, d->uploadSlots[ui]);
                if (d->uploadSlots[ui].fence && d->DestroyFence) {
                    d->DestroyFence(device, d->uploadSlots[ui].fence, nullptr);
                }
            }
            if (d->uploadPool && d->DestroyCommandPool) d->DestroyCommandPool(device, d->uploadPool, nullptr);
            for (uint32_t i = 0; i < kMaxSwapImages; ++i) {
                if (d->swapchainDebugViews[i] && d->DestroyImageView) {
                    d->DestroyImageView(device, d->swapchainDebugViews[i], nullptr);
                    d->swapchainDebugViews[i] = VK_NULL_HANDLE;
                }
            }
            for (uint32_t i = 0; i < kMaxRetiredViews; ++i) {
                if (d->retiredViews[i] && d->DestroyImageView) {
                    d->DestroyImageView(device, d->retiredViews[i], nullptr);
                    d->retiredViews[i] = VK_NULL_HANDLE;
                }
            }
            for (uint32_t i = 0; i < kMaxRetiredPipes; ++i) {
                if (d->retiredPipes[i] && d->DestroyPipeline) {
                    d->DestroyPipeline(device, d->retiredPipes[i], nullptr);
                    d->retiredPipes[i] = VK_NULL_HANDLE;
                }
            }
            if (d->debugPipe && d->DestroyPipeline) d->DestroyPipeline(device, d->debugPipe, nullptr);
            if (d->debugPipeLayout && d->DestroyPipelineLayout) d->DestroyPipelineLayout(device, d->debugPipeLayout, nullptr);
            if (d->debugVertMod && d->DestroyShaderModule) d->DestroyShaderModule(device, d->debugVertMod, nullptr);
            if (d->debugFragMod && d->DestroyShaderModule) d->DestroyShaderModule(device, d->debugFragMod, nullptr);
            if (d->debugDp && d->DestroyDescriptorPool) d->DestroyDescriptorPool(device, d->debugDp, nullptr);
            if (d->debugDsl && d->DestroyDescriptorSetLayout) d->DestroyDescriptorSetLayout(device, d->debugDsl, nullptr);
            for (uint32_t fi = 0; fi < kNumFrameTimers; ++fi) {
                if (d->timerFences[fi] && d->DestroyFence) d->DestroyFence(device, d->timerFences[fi], nullptr);
            }
            if (d->timerPool && d->DestroyCommandPool) d->DestroyCommandPool(device, d->timerPool, nullptr);
            if (d->tsPool && d->DestroyQueryPool) d->DestroyQueryPool(device, d->tsPool, nullptr);
            if (d->allowedProcess && gGate.sessPath[0]) {
                memcpy(unlinkSess, gGate.sessPath, sizeof(unlinkSess));
            }
            resetDeviceSlot(*d);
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
            case VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO:
                sz = sizeof(VkFramebufferAttachmentsCreateInfo); break;
            case VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO:
                sz = sizeof(VkRenderPassAttachmentBeginInfo); break;
            default:
                return nullptr;  // Unknown prefix struct before target -> abort safe clone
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

static inline bool isHdrSceneRgbFloatFormat(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_R16G16B16_SFLOAT:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_R32G32B32A32_SFLOAT:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
            return true;
        default:
            return false;
    }
}

static inline bool isDisplaySdrColorFormat(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            return true;
        default:
            return false;
    }
}

static inline VkImageAspectFlags formatAspectMask(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        case VK_FORMAT_S8_UINT:
            return VK_IMAGE_ASPECT_STENCIL_BIT;
        default:
            return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateRenderPass2(
    VkDevice device, const VkRenderPassCreateInfo2* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass
) {
    PFN_vkCreateRenderPass2 pfn2 = nullptr;
    bool canTransform = false;
    bool vrMode = false;
    bool hwHas4x4 = false;
    uint32_t maxRasterSamples = 1u, maxCovSamples = 4u;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn2 = d->CreateRenderPass2;
            canTransform = d->allowedProcess && d->vrsCapable && !d->applicationVrs && (pfn2 != nullptr);
            vrMode = gGate.vrSceneMode;
            hwHas4x4 = d->hwHas4x4;
            maxRasterSamples = d->maxFsrRasterSamples;
            maxCovSamples = d->maxFsrCoverageSamples;
        }
    }
    if (!pfn2 || !pCreateInfo || !pRenderPass) return VK_ERROR_INITIALIZATION_FAILED;

    bool appOwnsRpVrs = false;
    const auto* rpn = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo->pNext);
    while (rpn) {
        if (rpn->sType == VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT) appOwnsRpVrs = true;
        rpn = rpn->pNext;
    }

    RenderPassMeta meta{};
    meta.origAttCount = pCreateInfo->attachmentCount;
    bool canPatch = canTransform && !appOwnsRpVrs &&
                    pCreateInfo->flags == 0u &&
                    (vrMode ? (pCreateInfo->correlatedViewMaskCount <= 1u) : (pCreateInfo->correlatedViewMaskCount == 0u)) &&
                    pCreateInfo->subpassCount == 1u &&
                    pCreateInfo->pSubpasses != nullptr &&
                    pCreateInfo->attachmentCount >= 1u &&
                    pCreateInfo->attachmentCount < 15u &&
                    pCreateInfo->pAttachments != nullptr &&
                    pCreateInfo->dependencyCount <= 31u;

    if (pCreateInfo->subpassCount >= 1u && pCreateInfo->pSubpasses != nullptr && pCreateInfo->pAttachments != nullptr) {
        const VkSubpassDescription2& sp0 = pCreateInfo->pSubpasses[0];
        const auto* spn = reinterpret_cast<const VkBaseInStructure*>(sp0.pNext);
        while (spn) {
            if (spn->sType == VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR) {
                const auto* fsri = reinterpret_cast<const VkFragmentShadingRateAttachmentInfoKHR*>(spn);
                if (fsri->pFragmentShadingRateAttachment &&
                    fsri->pFragmentShadingRateAttachment->attachment != VK_ATTACHMENT_UNUSED) {
                    appOwnsRpVrs = true;
                }
                canPatch = false;
            }
            spn = spn->pNext;
        }

        VkSampleCountFlagBits passSamples = VK_SAMPLE_COUNT_1_BIT;
        bool hasSampleRef = false;
        for (uint32_t c = 0u; c < sp0.colorAttachmentCount && sp0.pColorAttachments != nullptr; ++c) {
            uint32_t ai = sp0.pColorAttachments[c].attachment;
            if (ai == VK_ATTACHMENT_UNUSED) continue;
            if (ai >= pCreateInfo->attachmentCount) { canPatch = false; break; }
            VkSampleCountFlagBits cs = pCreateInfo->pAttachments[ai].samples;
            meta.colorAttCount++;
            if (!hasSampleRef) {
                passSamples = cs;
                hasSampleRef = true;
            } else if (cs != passSamples) {
                canPatch = false;
            }
            if (meta.color0AttIdx == VK_ATTACHMENT_UNUSED) {
                meta.color0AttIdx = ai;
                meta.color0Format = pCreateInfo->pAttachments[ai].format;
                meta.color0FinalLayout = pCreateInfo->pAttachments[ai].finalLayout;
                meta.isHdrColor0 = isHdrSceneRgbFloatFormat(meta.color0Format);
            }
        }
        if (sp0.pResolveAttachments != nullptr) {
            for (uint32_t c = 0u; c < sp0.colorAttachmentCount; ++c) {
                uint32_t rai = sp0.pResolveAttachments[c].attachment;
                if (rai == VK_ATTACHMENT_UNUSED) continue;
                if (rai >= pCreateInfo->attachmentCount) { canPatch = false; break; }
                if (pCreateInfo->pAttachments[rai].samples != VK_SAMPLE_COUNT_1_BIT) canPatch = false;
                if (meta.resolve0AttIdx == VK_ATTACHMENT_UNUSED) {
                    meta.resolve0AttIdx = rai;
                    meta.resolve0FinalLayout = pCreateInfo->pAttachments[rai].finalLayout;
                }
            }
        }
        if (sp0.pDepthStencilAttachment != nullptr &&
            sp0.pDepthStencilAttachment->attachment != VK_ATTACHMENT_UNUSED) {
            uint32_t dai = sp0.pDepthStencilAttachment->attachment;
            if (dai < pCreateInfo->attachmentCount) {
                VkSampleCountFlagBits ds = pCreateInfo->pAttachments[dai].samples;
                if (!hasSampleRef) {
                    passSamples = ds;
                    hasSampleRef = true;
                } else if (ds != passSamples) {
                    canPatch = false;
                }
                meta.hasDepth = true;
                meta.depthAttIdx = dai;
                meta.depthCleared = (pCreateInfo->pAttachments[dai].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
            } else {
                canPatch = false;
            }
        }
        meta.sampleFragCap = maxFragForSampleCount(hwHas4x4, maxRasterSamples, maxCovSamples, passSamples);
        meta.isMultiview = (sp0.viewMask == 0x3u);
        const bool viewMaskOk = (sp0.viewMask == 0u) || (vrMode && sp0.viewMask == 0x3u);
        const bool depthOrHdrOk = meta.hasDepth;
        if (meta.sampleFragCap < 2u ||
            sp0.pipelineBindPoint != VK_PIPELINE_BIND_POINT_GRAPHICS ||
            sp0.flags != 0u ||
            !viewMaskOk ||
            sp0.inputAttachmentCount != 0u ||
            sp0.preserveAttachmentCount != 0u ||
            meta.color0AttIdx == VK_ATTACHMENT_UNUSED ||
            !depthOrHdrOk) {
            canPatch = false;
        }
    } else {
        canPatch = false;
    }

    if (appOwnsRpVrs) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            d->applicationVrs = true;
            strncpy(d->statusReason, "app_owned_vrs", sizeof(d->statusReason) - 1);
        }
    }

    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    if (canPatch) {
        const uint32_t origN = pCreateInfo->attachmentCount;
        VkAttachmentDescription2 modAtts[16]{};
        for (uint32_t i = 0u; i < origN; ++i) modAtts[i] = pCreateInfo->pAttachments[i];
        VkAttachmentDescription2& vrsAtt = modAtts[origN];
        vrsAtt.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
        vrsAtt.format = VK_FORMAT_R8_UINT;
        vrsAtt.samples = VK_SAMPLE_COUNT_1_BIT;
        vrsAtt.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        vrsAtt.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        vrsAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        vrsAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        vrsAtt.initialLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        vrsAtt.finalLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;

        VkAttachmentReference2 fsrRef{};
        fsrRef.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
        fsrRef.attachment = origN;
        fsrRef.layout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        fsrRef.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

        VkSubpassDescription2 modSp = pCreateInfo->pSubpasses[0];
        VkFragmentShadingRateAttachmentInfoKHR fsrInfo{};
        fsrInfo.sType = VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR;
        fsrInfo.pNext = const_cast<void*>(modSp.pNext);
        fsrInfo.pFragmentShadingRateAttachment = &fsrRef;
        fsrInfo.shadingRateAttachmentTexelSize = {kSfFlatVrsTileSize, kSfFlatVrsTileSize};
        modSp.pNext = &fsrInfo;

        VkSubpassDependency2 modDeps[32]{};
        uint32_t depCnt = pCreateInfo->dependencyCount;
        for (uint32_t i = 0u; i < depCnt && pCreateInfo->pDependencies != nullptr; ++i) {
            modDeps[i] = pCreateInfo->pDependencies[i];
        }
        VkSubpassDependency2& extDep = modDeps[depCnt++];
        extDep.sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
        extDep.srcSubpass = VK_SUBPASS_EXTERNAL;
        extDep.dstSubpass = 0u;
        extDep.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        extDep.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
        extDep.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        extDep.dstAccessMask = VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR;

        VkRenderPassCreateInfo2 modRpci = *pCreateInfo;
        modRpci.attachmentCount = origN + 1u;
        modRpci.pAttachments = modAtts;
        modRpci.subpassCount = 1u;
        modRpci.pSubpasses = &modSp;
        modRpci.dependencyCount = depCnt;
        modRpci.pDependencies = modDeps;

        r = pfn2(device, &modRpci, pAllocator, pRenderPass);
        if (r == VK_SUCCESS) {
            meta.patched = true;
        }
    }

    if (r != VK_SUCCESS) {
        meta.patched = false;
        r = pfn2(device, pCreateInfo, pAllocator, pRenderPass);
    }

    if (r == VK_SUCCESS && *pRenderPass != VK_NULL_HANDLE) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d && d->allowedProcess) {
            meta.hkey = handleKey64(*pRenderPass);
            meta.rp = *pRenderPass;
            upsertRenderPassLocked(*d, meta);
        }
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateRenderPass(
    VkDevice device, const VkRenderPassCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkRenderPass* pRenderPass
) {
    PFN_vkCreateRenderPass pfn1 = nullptr;
    PFN_vkCreateRenderPass2 pfn2 = nullptr;
    bool allowed = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn1 = d->CreateRenderPass;
            pfn2 = d->CreateRenderPass2;
            allowed = d->allowedProcess;
        }
    }
    if (!pfn1 || !pCreateInfo || !pRenderPass) return VK_ERROR_INITIALIZATION_FAILED;

    bool appOwnsFdm = false;
    const auto* rpn = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo->pNext);
    while (rpn) {
        if (rpn->sType == VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT) appOwnsFdm = true;
        rpn = rpn->pNext;
    }
    if (appOwnsFdm) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            d->applicationVrs = true;
            strncpy(d->statusReason, "app_owned_vrs", sizeof(d->statusReason) - 1);
        }
    }

    // Upgrade single-subpass Vulkan 1.0/1.1 VkRenderPassCreateInfo through layer_CreateRenderPass2 when eligible
    if (allowed && !appOwnsFdm && pfn2 != nullptr &&
        pCreateInfo->pNext == nullptr &&
        pCreateInfo->flags == 0u &&
        pCreateInfo->subpassCount == 1u &&
        pCreateInfo->pSubpasses != nullptr &&
        pCreateInfo->attachmentCount >= 1u &&
        pCreateInfo->attachmentCount < 15u &&
        pCreateInfo->pAttachments != nullptr &&
        pCreateInfo->dependencyCount <= 31u) {
        const VkSubpassDescription& sp1 = pCreateInfo->pSubpasses[0];
        if (sp1.pipelineBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS &&
            sp1.flags == 0u &&
            sp1.inputAttachmentCount == 0u &&
            sp1.preserveAttachmentCount == 0u &&
            sp1.colorAttachmentCount >= 1u &&
            sp1.colorAttachmentCount <= 8u &&
            sp1.pColorAttachments != nullptr) {
            VkAttachmentDescription2 atts2[15]{};
            for (uint32_t i = 0u; i < pCreateInfo->attachmentCount; ++i) {
                const VkAttachmentDescription& a1 = pCreateInfo->pAttachments[i];
                atts2[i].sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
                atts2[i].flags = a1.flags;
                atts2[i].format = a1.format;
                atts2[i].samples = a1.samples;
                atts2[i].loadOp = a1.loadOp;
                atts2[i].storeOp = a1.storeOp;
                atts2[i].stencilLoadOp = a1.stencilLoadOp;
                atts2[i].stencilStoreOp = a1.stencilStoreOp;
                atts2[i].initialLayout = a1.initialLayout;
                atts2[i].finalLayout = a1.finalLayout;
            }
            VkAttachmentReference2 colRefs2[8]{};
            VkAttachmentReference2 resRefs2[8]{};
            bool refsValid = true;
            for (uint32_t c = 0u; c < sp1.colorAttachmentCount; ++c) {
                uint32_t ai = sp1.pColorAttachments[c].attachment;
                colRefs2[c].sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
                colRefs2[c].attachment = ai;
                colRefs2[c].layout = sp1.pColorAttachments[c].layout;
                if (ai != VK_ATTACHMENT_UNUSED) {
                    if (ai >= pCreateInfo->attachmentCount) { refsValid = false; break; }
                    colRefs2[c].aspectMask = formatAspectMask(pCreateInfo->pAttachments[ai].format);
                }
                if (sp1.pResolveAttachments != nullptr) {
                    uint32_t rai = sp1.pResolveAttachments[c].attachment;
                    resRefs2[c].sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
                    resRefs2[c].attachment = rai;
                    resRefs2[c].layout = sp1.pResolveAttachments[c].layout;
                    if (rai != VK_ATTACHMENT_UNUSED) {
                        if (rai >= pCreateInfo->attachmentCount) { refsValid = false; break; }
                        resRefs2[c].aspectMask = formatAspectMask(pCreateInfo->pAttachments[rai].format);
                    }
                }
            }
            VkAttachmentReference2 dsRef2{};
            const VkAttachmentReference2* pDsRef2 = nullptr;
            if (refsValid && sp1.pDepthStencilAttachment != nullptr) {
                uint32_t dai = sp1.pDepthStencilAttachment->attachment;
                dsRef2.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
                dsRef2.attachment = dai;
                dsRef2.layout = sp1.pDepthStencilAttachment->layout;
                if (dai != VK_ATTACHMENT_UNUSED) {
                    if (dai >= pCreateInfo->attachmentCount) refsValid = false;
                    else dsRef2.aspectMask = formatAspectMask(pCreateInfo->pAttachments[dai].format);
                }
                pDsRef2 = &dsRef2;
            }
            if (refsValid) {
                VkSubpassDescription2 sp2{};
                sp2.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
                sp2.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                sp2.colorAttachmentCount = sp1.colorAttachmentCount;
                sp2.pColorAttachments = colRefs2;
                sp2.pResolveAttachments = sp1.pResolveAttachments ? resRefs2 : nullptr;
                sp2.pDepthStencilAttachment = pDsRef2;

                VkSubpassDependency2 deps2[31]{};
                for (uint32_t d = 0u; d < pCreateInfo->dependencyCount && pCreateInfo->pDependencies != nullptr; ++d) {
                    const VkSubpassDependency& d1 = pCreateInfo->pDependencies[d];
                    deps2[d].sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
                    deps2[d].srcSubpass = d1.srcSubpass;
                    deps2[d].dstSubpass = d1.dstSubpass;
                    deps2[d].srcStageMask = d1.srcStageMask;
                    deps2[d].dstStageMask = d1.dstStageMask;
                    deps2[d].srcAccessMask = d1.srcAccessMask;
                    deps2[d].dstAccessMask = d1.dstAccessMask;
                    deps2[d].dependencyFlags = d1.dependencyFlags;
                }

                VkRenderPassCreateInfo2 rpci2{};
                rpci2.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2;
                rpci2.attachmentCount = pCreateInfo->attachmentCount;
                rpci2.pAttachments = atts2;
                rpci2.subpassCount = 1u;
                rpci2.pSubpasses = &sp2;
                rpci2.dependencyCount = pCreateInfo->dependencyCount;
                rpci2.pDependencies = (pCreateInfo->dependencyCount > 0u) ? deps2 : nullptr;

                VkResult r2 = layer_CreateRenderPass2(device, &rpci2, pAllocator, pRenderPass);
                if (r2 == VK_SUCCESS) return VK_SUCCESS;
            }
        }
    }

    VkResult r = pfn1(device, pCreateInfo, pAllocator, pRenderPass);
    if (r == VK_SUCCESS && allowed && *pRenderPass != VK_NULL_HANDLE) {
        RenderPassMeta meta{};
        meta.hkey = handleKey64(*pRenderPass);
        meta.rp = *pRenderPass;
        meta.patched = false;
        meta.origAttCount = pCreateInfo->attachmentCount;
        if (pCreateInfo->subpassCount >= 1u && pCreateInfo->pSubpasses && pCreateInfo->pAttachments) {
            const VkSubpassDescription& sp0 = pCreateInfo->pSubpasses[0];
            for (uint32_t c = 0u; c < sp0.colorAttachmentCount && sp0.pColorAttachments; ++c) {
                uint32_t ai = sp0.pColorAttachments[c].attachment;
                if (ai < pCreateInfo->attachmentCount) {
                    meta.color0AttIdx = ai;
                    meta.color0Format = pCreateInfo->pAttachments[ai].format;
                    meta.color0FinalLayout = pCreateInfo->pAttachments[ai].finalLayout;
                    break;
                }
            }
        }
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) upsertRenderPassLocked(*d, meta);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyRenderPass(
    VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroyRenderPass pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroyRenderPass;
            if (renderPass != VK_NULL_HANDLE) eraseRenderPassLocked(*d, renderPass);
        }
    }
    if (pfn) pfn(device, renderPass, pAllocator);
}

static bool allocateFallbackNeutralFsrAttachmentLocked(
    DeviceSlot& d, uint32_t fbW, uint32_t fbH,
    VkImage& outImg, VkDeviceMemory& outMem, VkImageView& outView, uint32_t& outRateW, uint32_t& outRateH
) {
    outImg = VK_NULL_HANDLE;
    outMem = VK_NULL_HANDLE;
    outView = VK_NULL_HANDLE;
    outRateW = 0u;
    outRateH = 0u;
    if (!d.CreateImage || !d.GetImageMemoryRequirements || !d.AllocateMemory ||
        !d.BindImageMemory || !d.CreateImageView) {
        return false;
    }
    sfFlatVrsRateExtent(fbW, fbH, outRateW, outRateH);
    if (outRateW == 0u || outRateH == 0u) return false;

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8_UINT;
    ici.extent = {outRateW, outRateH, 1u};
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (d.CreateImage(d.device, &ici, nullptr, &outImg) != VK_SUCCESS) return false;

    VkMemoryRequirements imr{};
    d.GetImageMemoryRequirements(d.device, outImg, &imr);
    uint32_t imt = findMemoryType(d.memProps, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (imt == UINT32_MAX) imt = findMemoryType(d.memProps, imr.memoryTypeBits, 0);
    if (imt == UINT32_MAX) {
        d.DestroyImage(d.device, outImg, nullptr);
        outImg = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo iai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, imr.size, imt};
    if (d.AllocateMemory(d.device, &iai, nullptr, &outMem) != VK_SUCCESS) {
        d.DestroyImage(d.device, outImg, nullptr);
        outImg = VK_NULL_HANDLE;
        return false;
    }
    d.BindImageMemory(d.device, outImg, outMem, 0);

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = outImg;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8_UINT;
    // Per VUID-VkFramebufferCreateInfo-flags-04548, `layerCount == 1` on a fragment shading rate attachment
    // is valid for ANY `VkFramebufferCreateInfo::layers >= 1` (including 6-layer cubemaps; layer 0 broadcasts).
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (d.CreateImageView(d.device, &vci, nullptr, &outView) != VK_SUCCESS) {
        d.DestroyImage(d.device, outImg, nullptr);
        d.FreeMemory(d.device, outMem, nullptr);
        outImg = VK_NULL_HANDLE;
        outMem = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateFramebuffer(
    VkDevice device, const VkFramebufferCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkFramebuffer* pFramebuffer
) {
    PFN_vkCreateFramebuffer pfn = nullptr;
    RenderPassMeta rpMeta{};
    bool foundRp = false;
    bool allowed = false;
    int32_t extIdx = -1;
    VkImageView extView = VK_NULL_HANDLE;
    VkImage fbFallbackImg = VK_NULL_HANDLE;
    VkDeviceMemory fbFallbackMem = VK_NULL_HANDLE;
    VkImageView fbFallbackView = VK_NULL_HANDLE;
    uint32_t rateW = 0u, rateH = 0u;

    if (!pCreateInfo || !pFramebuffer) return VK_ERROR_INITIALIZATION_FAILED;
    const bool isImageless = (pCreateInfo->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) != 0u;

    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->CreateFramebuffer;
            allowed = d->allowedProcess;
            const RenderPassMeta* rpm = findRenderPassLocked(*d, pCreateInfo->renderPass);
            if (rpm) {
                rpMeta = *rpm;
                foundRp = true;
                if (rpm->patched &&
                    pCreateInfo->attachmentCount == rpm->origAttCount &&
                    rpm->origAttCount < 15u && pCreateInfo->width > 0u && pCreateInfo->height > 0u) {
                    if (pCreateInfo->layers == 1u || (gGate.vrSceneMode && pCreateInfo->layers == 2u)) {
                        uint8_t fbEyeSlot = 0u;
                        if (gGate.vrSceneMode) {
                            if (rpm->isMultiview || pCreateInfo->layers == 2u || isImageless) {
                                fbEyeSlot = SF_VR_VRS_EYE_UNION;
                            } else if (pCreateInfo->width * 4u >= pCreateInfo->height * 7u &&
                                       pCreateInfo->width * 4u <= pCreateInfo->height * 9u) {
                                fbEyeSlot = SF_VR_VRS_EYE_SBS;
                            } else {
                                fbEyeSlot = SF_VR_VRS_EYE_UNION;
                                if (pCreateInfo->pAttachments && rpm->color0AttIdx < pCreateInfo->attachmentCount) {
                                    const ViewMeta* c0m = findViewLocked(*d, pCreateInfo->pAttachments[rpm->color0AttIdx]);
                                    const SfVrSharedGazeState* sh = resolveVrSharedGazeLocked();
                                    SfVrSharedGazeMetaSnapshot shMeta{};
                                    if (c0m && sfReadVrSharedGazeMeta(sh, shMeta) &&
                                        shMeta.submitImg[0] != 0ULL && shMeta.submitImg[1] != 0ULL &&
                                        shMeta.submitImg[0] != shMeta.submitImg[1]) {
                                        const uint64_t ch = handleKey64(c0m->image);
                                        if (ch == shMeta.submitImg[0]) fbEyeSlot = SF_VR_VRS_EYE_LEFT;
                                        else if (ch == shMeta.submitImg[1]) fbEyeSlot = SF_VR_VRS_EYE_RIGHT;
                                    }
                                }
                            }
                        }
                        uint64_t fbColorKey = 0ULL, fbDepthKey = 0ULL;
                        if (!gGate.vrSceneMode && !isImageless && pCreateInfo->pAttachments) {
                            const ViewMeta* c0m = (rpm->color0AttIdx < pCreateInfo->attachmentCount)
                                                      ? findViewLocked(*d, pCreateInfo->pAttachments[rpm->color0AttIdx])
                                                      : nullptr;
                            const ViewMeta* r0m = (rpm->resolve0AttIdx < pCreateInfo->attachmentCount)
                                                      ? findViewLocked(*d, pCreateInfo->pAttachments[rpm->resolve0AttIdx])
                                                      : nullptr;
                            const ViewMeta* dm  = (rpm->depthAttIdx < pCreateInfo->attachmentCount)
                                                      ? findViewLocked(*d, pCreateInfo->pAttachments[rpm->depthAttIdx])
                                                      : nullptr;
                            VkImage effImg = (r0m && r0m->image != VK_NULL_HANDLE)
                                                 ? r0m->image
                                                 : (c0m ? c0m->image : VK_NULL_HANDLE);
                            fbColorKey = handleKey64(effImg);
                            fbDepthKey = dm ? handleKey64(dm->image) : 0ULL;
                        }
                        extIdx = acquireSharedExtentLocked(
                            *d, pCreateInfo->width, pCreateInfo->height, rpm->sampleFragCap, fbEyeSlot, 0u,
                            fbColorKey, fbDepthKey);
                        if (extIdx >= 0 && static_cast<uint32_t>(extIdx) < kMaxSharedExtents) {
                            extView = d->sharedExtents[extIdx].view;
                            rateW = d->sharedExtents[extIdx].rateW;
                            rateH = d->sharedExtents[extIdx].rateH;
                        }
                    }
                    // NEVER pair an N-attachment framebuffer with an N+1 patched VkRenderPass!
                    // For multi-layer probes (e.g. 6-layer cubemaps) or if all 64 shared slots are pinned,
                    // attach a dedicated per-framebuffer neutral 1x1 `R8_UINT` view (`layerCount = 1`).
                    if (extView == VK_NULL_HANDLE) {
                        if (allocateFallbackNeutralFsrAttachmentLocked(
                                *d, pCreateInfo->width, pCreateInfo->height,
                                fbFallbackImg, fbFallbackMem, fbFallbackView, rateW, rateH)) {
                            extView = fbFallbackView;
                        }
                    }
                }
            }
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;

    VkFramebufferCreateInfo modFbci = *pCreateInfo;
    VkImageView modAtts[16]{};
    VkFramebufferAttachmentImageInfo modImgInfos[16]{};
    VkFramebufferAttachmentsCreateInfo modFaci{};
    VkFormat vrsFmt = VK_FORMAT_R8_UINT;
    alignas(8) uint8_t prefixArena[1024];
    size_t arenaUsed = 0u;
    bool fbPatched = false;

    if (extView != VK_NULL_HANDLE && foundRp && rpMeta.patched) {
        const uint32_t origN = rpMeta.origAttCount;
        if (!isImageless && pCreateInfo->pAttachments != nullptr) {
            for (uint32_t i = 0u; i < origN; ++i) modAtts[i] = pCreateInfo->pAttachments[i];
            modAtts[origN] = extView;
            modFbci.attachmentCount = origN + 1u;
            modFbci.pAttachments = modAtts;
            fbPatched = true;
        } else if (isImageless) {
            const VkFramebufferAttachmentsCreateInfo* origFaci = nullptr;
            const auto* cur = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo->pNext);
            while (cur) {
                if (cur->sType == VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO) {
                    origFaci = reinterpret_cast<const VkFramebufferAttachmentsCreateInfo*>(cur);
                    break;
                }
                cur = cur->pNext;
            }
            if (origFaci && origFaci->attachmentImageInfoCount == origN && origFaci->pAttachmentImageInfos != nullptr) {
                for (uint32_t i = 0u; i < origN; ++i) modImgInfos[i] = origFaci->pAttachmentImageInfos[i];
                VkFramebufferAttachmentImageInfo& vi = modImgInfos[origN];
                vi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO;
                vi.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
                vi.width = rateW;
                vi.height = rateH;
                vi.layerCount = 1u;
                vi.viewFormatCount = 1u;
                vi.pViewFormats = &vrsFmt;

                modFaci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO;
                modFaci.pNext = origFaci->pNext;
                modFaci.attachmentImageInfoCount = origN + 1u;
                modFaci.pAttachmentImageInfos = modImgInfos;

                const void* newHead = clonePNextPrefixToTarget(
                    pCreateInfo->pNext, origFaci, prefixArena, sizeof(prefixArena), arenaUsed, &modFaci);
                if (newHead != nullptr) {
                    modFbci.pNext = newHead;
                    modFbci.attachmentCount = origN + 1u;
                    fbPatched = true;
                }
            }
        }
    }

    if (foundRp && rpMeta.patched && !fbPatched) {
        if (fbFallbackImg != VK_NULL_HANDLE || fbFallbackView != VK_NULL_HANDLE || fbFallbackMem != VK_NULL_HANDLE) {
            LockGuard lk(gLock);
            DeviceSlot* d = findDeviceLocked(device);
            if (d) {
                if (fbFallbackView && d->DestroyImageView) d->DestroyImageView(device, fbFallbackView, nullptr);
                if (fbFallbackImg && d->DestroyImage) d->DestroyImage(device, fbFallbackImg, nullptr);
                if (fbFallbackMem && d->FreeMemory) d->FreeMemory(device, fbFallbackMem, nullptr);
            }
        }
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    VkResult r = pfn(device, fbPatched ? &modFbci : pCreateInfo, pAllocator, pFramebuffer);
    if (r == VK_SUCCESS && allowed && *pFramebuffer != VK_NULL_HANDLE) {
        FramebufferMeta fm{};
        fm.hkey = handleKey64(*pFramebuffer);
        fm.fb = *pFramebuffer;
        fm.rp = pCreateInfo->renderPass;
        fm.patched = fbPatched;
        fm.isImageless = isImageless;
        fm.sharedExtIdx = (fbPatched && fbFallbackView == VK_NULL_HANDLE) ? extIdx : -1;
        fm.origAttCount = foundRp ? rpMeta.origAttCount : pCreateInfo->attachmentCount;
        fm.width = pCreateInfo->width;
        fm.height = pCreateInfo->height;
        fm.fallbackImg = fbFallbackImg;
        fm.fallbackMem = fbFallbackMem;
        fm.fallbackView = fbFallbackView;
        if (!isImageless && foundRp && pCreateInfo->pAttachments) {
            if (rpMeta.color0AttIdx < pCreateInfo->attachmentCount) {
                fm.color0View = pCreateInfo->pAttachments[rpMeta.color0AttIdx];
            }
            if (rpMeta.resolve0AttIdx < pCreateInfo->attachmentCount) {
                fm.resolve0View = pCreateInfo->pAttachments[rpMeta.resolve0AttIdx];
            }
            if (rpMeta.depthAttIdx < pCreateInfo->attachmentCount) {
                fm.depthView = pCreateInfo->pAttachments[rpMeta.depthAttIdx];
            }
        }
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) upsertFramebufferLocked(*d, fm);
    } else if (fbFallbackImg != VK_NULL_HANDLE || fbFallbackView != VK_NULL_HANDLE || fbFallbackMem != VK_NULL_HANDLE) {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            if (fbFallbackView && d->DestroyImageView) d->DestroyImageView(device, fbFallbackView, nullptr);
            if (fbFallbackImg && d->DestroyImage) d->DestroyImage(device, fbFallbackImg, nullptr);
            if (fbFallbackMem && d->FreeMemory) d->FreeMemory(device, fbFallbackMem, nullptr);
        }
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyFramebuffer(
    VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroyFramebuffer pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroyFramebuffer;
            if (framebuffer != VK_NULL_HANDLE) eraseFramebufferLocked(*d, framebuffer);
        }
    }
    if (pfn) pfn(device, framebuffer, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateGraphicsPipelines(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo* pCreateInfos, const VkAllocationCallbacks* pAllocator, VkPipeline* pPipelines
) {
    PFN_vkCreateGraphicsPipelines pfn = nullptr;
    PFN_vkDestroyPipeline pfnDestroyPipe = nullptr;
    bool transform = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->CreateGraphicsPipelines;
            pfnDestroyPipe = d->DestroyPipeline;
            d->totalPipelines += createInfoCount;
            transform = d->vrsCapable && !d->applicationVrs;
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    if (!transform || createInfoCount == 0u || !pCreateInfos || !pPipelines) {
        return pfn(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    }

    // Process arbitrary createInfoCount in chunks of <= 64 so large shader-cache replay batches are NEVER skipped!
    uint64_t totalPatchedCnt = 0ULL, totalGplCnt = 0ULL;
    bool sawGplAny = false;
    VkResult finalRes = VK_SUCCESS;

    for (uint32_t base = 0u; base < createInfoCount; base += 64u) {
        const uint32_t batchCnt = (createInfoCount - base > 64u) ? 64u : (createInfoCount - base);
        const VkGraphicsPipelineCreateInfo* batchSrc = pCreateInfos + base;
        VkPipeline* batchOut = pPipelines + base;

        VkGraphicsPipelineCreateInfo modCis[64];
        VkPipelineFragmentShadingRateStateCreateInfoKHR fsrStates[64];
        VkPipelineCreateFlags2CreateInfoKHR flags2Nodes[64];
        PipeMeta itemMeta[64]{};
        alignas(8) uint8_t prefixArena[16384];
        size_t arenaUsed = 0u;
        uint64_t patchedCnt = 0ULL, gplCnt = 0ULL;
        bool sawConflict = false;

        for (uint32_t i = 0; i < batchCnt; ++i) {
            const VkGraphicsPipelineCreateInfo& src = batchSrc[i];
            modCis[i] = src;

            PipeMeta& pm = itemMeta[i];
            bool hasDynRastDiscard = false;
            if (src.pDynamicState && src.pDynamicState->pDynamicStates) {
                for (uint32_t ds = 0; ds < src.pDynamicState->dynamicStateCount; ++ds) {
                    const VkDynamicState st = src.pDynamicState->pDynamicStates[ds];
                    if (st == VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR)       pm.hasDynamicFsr = true;
                    else if (st == VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE)          pm.dynMask |= kPipeDynDepthTest;
                    else if (st == VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE)         pm.dynMask |= kPipeDynDepthWrite;
                    else if (st == VK_DYNAMIC_STATE_DEPTH_COMPARE_OP)           pm.dynMask |= kPipeDynDepthCmp;
                    else if (st == VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE)  hasDynRastDiscard = true;
                }
            }
            auto extractStaticDepthFromCi = [&](bool allowDepthStencilRead) {
                if (!allowDepthStencilRead || !src.pDepthStencilState) return;
                if ((pm.dynMask & kPipeDynDepthTest) == 0u) {
                    pm.depthTest = src.pDepthStencilState->depthTestEnable ? 2u : 1u;
                }
                if ((pm.dynMask & kPipeDynDepthWrite) == 0u) {
                    pm.depthWrite = src.pDepthStencilState->depthWriteEnable ? 2u : 1u;
                }
                if ((pm.dynMask & kPipeDynDepthCmp) == 0u) {
                    pm.depthCmpAlways = (src.pDepthStencilState->depthCompareOp == VK_COMPARE_OP_ALWAYS) ? 1u : 2u;
                }
            };

            if (src.renderPass != VK_NULL_HANDLE) {
                bool rpPatched = false;
                bool rpHasDepth = false;
                {
                    LockGuard lk(gLock);
                    DeviceSlot* d = findDeviceLocked(device);
                    if (d) {
                        const RenderPassMeta* rpm = findRenderPassLocked(*d, src.renderPass);
                        rpPatched = (rpm != nullptr && rpm->patched && src.subpass == 0u);
                        rpHasDepth = (rpm != nullptr && rpm->hasDepth);
                    }
                }
                const bool staticRastDiscard = (!hasDynRastDiscard && src.pRasterizationState &&
                                                src.pRasterizationState->rasterizerDiscardEnable == VK_TRUE);
                extractStaticDepthFromCi(rpHasDepth && !staticRastDiscard);
                if (!rpPatched) continue;

                const VkPipelineFragmentShadingRateStateCreateInfoKHR* origRpFsr = nullptr;
                const auto* curRp = reinterpret_cast<const VkBaseInStructure*>(src.pNext);
                while (curRp) {
                    if (curRp->sType == VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR) {
                        origRpFsr = reinterpret_cast<const VkPipelineFragmentShadingRateStateCreateInfoKHR*>(curRp);
                        break;
                    }
                    curRp = curRp->pNext;
                }
                if (!origRpFsr) {
                    fsrStates[i] = {
                        VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR,
                        const_cast<void*>(src.pNext),
                        {1u, 1u},
                        {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR}};
                    modCis[i].pNext = &fsrStates[i];
                }
                pm.patched = true;
                ++patchedCnt;
                continue;
            }

            bool isGplPart = false;
            bool isGplLink = false;
            VkGraphicsPipelineLibraryFlagsEXT gplFlags = 0u;
            const VkPipelineCreateFlags2CreateInfoKHR* origFlags2 = nullptr;
            const VkPipelineFragmentShadingRateStateCreateInfoKHR* origStaticFsr = nullptr;

            const VkPipelineLibraryCreateInfoKHR* gplLinkInfo = nullptr;
            const VkPipelineRenderingCreateInfo* dynRenderCi = nullptr;

            const auto* cur = reinterpret_cast<const VkBaseInStructure*>(src.pNext);
            while (cur) {
                if (cur->sType == VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR) {
                    origStaticFsr = reinterpret_cast<const VkPipelineFragmentShadingRateStateCreateInfoKHR*>(cur);
                } else if (cur->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) {
                    isGplPart = true;
                    gplFlags = reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(cur)->flags;
                } else if (cur->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
                    const auto* pl = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(cur);
                    if (pl->libraryCount > 0u) {
                        isGplLink = true;
                        gplLinkInfo = pl;
                    }
                } else if (cur->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR) {
                    origFlags2 = reinterpret_cast<const VkPipelineCreateFlags2CreateInfoKHR*>(cur);
                } else if (cur->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                    dynRenderCi = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(cur);
                }
                cur = cur->pNext;
            }
            const bool hasPreRaster = !isGplPart ||
                                      (gplFlags & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) != 0u;
            const bool staticRastDiscard = (hasPreRaster && !hasDynRastDiscard && src.pRasterizationState &&
                                            src.pRasterizationState->rasterizerDiscardEnable == VK_TRUE);
            const bool hasFragStage = !isGplPart ||
                                      (gplFlags & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) != 0u;
            const bool hasFragOut = !isGplPart ||
                                    (gplFlags & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT) != 0u;
            const bool knownDepthlessDynRender =
                hasFragOut && dynRenderCi != nullptr &&
                dynRenderCi->depthAttachmentFormat == VK_FORMAT_UNDEFINED &&
                dynRenderCi->stencilAttachmentFormat == VK_FORMAT_UNDEFINED;
            extractStaticDepthFromCi(hasFragStage && !isGplLink && !staticRastDiscard && !knownDepthlessDynRender);
            if (gplLinkInfo && gplLinkInfo->pLibraries) {
                LockGuard lk(gLock);
                DeviceSlot* d = findDeviceLocked(device);
                if (d) {
                    for (uint32_t li = 0; li < gplLinkInfo->libraryCount; ++li) {
                        const PipeMeta* lm = findPipeLocked(*d, gplLinkInfo->pLibraries[li]);
                        if (!lm) continue;
                        if (lm->hasDynamicFsr) pm.hasDynamicFsr = true;
                        pm.dynMask |= lm->dynMask;
                        if (pm.depthTest == 0u && lm->depthTest != 0u) pm.depthTest = lm->depthTest;
                        if (pm.depthWrite == 0u && lm->depthWrite != 0u) pm.depthWrite = lm->depthWrite;
                        if (pm.depthCmpAlways == 0u && lm->depthCmpAlways != 0u) pm.depthCmpAlways = lm->depthCmpAlways;
                    }
                }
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
                needStaticFsr = true;
                needAttachBit = true;
            }

            if (origStaticFsr != nullptr) needStaticFsr = false;
            if (needAttachBit && origFlags2 &&
                (origFlags2->flags & VK_PIPELINE_CREATE_2_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR) != 0ULL) {
                needAttachBit = false;
            }

            if (!needStaticFsr && !needAttachBit) {
                pm.patched = true;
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
                        sawConflict = true;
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
            pm.patched = true;
            ++patchedCnt;
        }

        if (sawConflict) {
            {
                LockGuard lk(gLock);
                DeviceSlot* d = findDeviceLocked(device);
                if (d) {
                    d->applicationVrs = true;
                    d->vrsCapable = false;
                    strncpy(d->statusReason, "pipeline_vrs_conflict", sizeof(d->statusReason) - 1);
                }
            }
            return pfn(device, pipelineCache, createInfoCount - base, batchSrc, pAllocator, batchOut);
        }

        for (uint32_t i = 0; i < batchCnt; ++i) batchOut[i] = VK_NULL_HANDLE;
        VkResult r = pfn(device, pipelineCache, batchCnt, modCis, pAllocator, batchOut);
        if (r != VK_SUCCESS && r != VK_PIPELINE_COMPILE_REQUIRED) {
            // Destroy any partially created patched pipelines before retrying unpatched caller infos
            if (pfnDestroyPipe) {
                for (uint32_t i = 0; i < batchCnt; ++i) {
                    if (batchOut[i] != VK_NULL_HANDLE) {
                        pfnDestroyPipe(device, batchOut[i], pAllocator);
                        batchOut[i] = VK_NULL_HANDLE;
                    }
                }
            }
            {
                LockGuard lk(gLock);
                DeviceSlot* d = findDeviceLocked(device);
                if (d) {
                    d->vrsCapable = false;
                    strncpy(d->statusReason, "pipeline_patch_fallback", sizeof(d->statusReason) - 1);
                }
            }
            return pfn(device, pipelineCache, createInfoCount - base, batchSrc, pAllocator, batchOut);
        }

        if (r == VK_PIPELINE_COMPILE_REQUIRED && finalRes == VK_SUCCESS) {
            finalRes = VK_PIPELINE_COMPILE_REQUIRED;
        }
        totalPatchedCnt += patchedCnt;
        totalGplCnt += gplCnt;

        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            for (uint32_t i = 0; i < batchCnt; ++i) {
                if (batchOut[i] != VK_NULL_HANDLE) {
                    itemMeta[i].hkey = handleKey64(batchOut[i]);
                    itemMeta[i].pipe = batchOut[i];
                    upsertPipeLocked(*d, itemMeta[i]);
                }
            }
        }
    }

    LockGuard lk(gLock);
    DeviceSlot* d = findDeviceLocked(device);
    if (d) {
        d->patchedPipelines += totalPatchedCnt;
        d->gplSubsets += totalGplCnt;
        if (sawGplAny) d->sawGpl = true;
    }
    return finalRes;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyPipeline(
    VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroyPipeline pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->DestroyPipeline;
            if (pipeline != VK_NULL_HANDLE) erasePipeLocked(*d, pipeline);
        }
    }
    if (pfn) pfn(device, pipeline, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkSwapchainKHR* pSwapchain
) {
    PFN_vkCreateSwapchainKHR pfn = nullptr;
    VkPhysicalDevice physDev = VK_NULL_HANDLE;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR pfnSurfCaps = nullptr;
    bool allowed = false;
    bool trimFifo = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        if (d) {
            pfn = d->CreateSwapchainKHR;
            physDev = d->physDev;
            allowed = d->allowedProcess;
            trimFifo = d->cfg.enabled &&
                       ((d->cfg.mode != SF_FLAT_MODE_OFF && d->cfg.mode != SF_FLAT_MODE_OBSERVE) ||
                        d->cfg.fpsLimit >= 15u);
            if (d->inst) pfnSurfCaps = d->inst->GetSurfCaps;
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;

    // Only trim extra FIFO backbuffers when active VRS is enabled (keeping enabled=0 / observe 100% stock pacing!),
    // and never retry with a retired `oldSwapchain` (VUID-VkSwapchainCreateInfoKHR-oldSwapchain-01933).
    VkSwapchainCreateInfoKHR trimmedSci{};
    const VkSwapchainCreateInfoKHR* useSci = pCreateInfo;
    if (allowed && pCreateInfo && pCreateInfo->surface != VK_NULL_HANDLE &&
        physDev != VK_NULL_HANDLE && pfnSurfCaps) {
        VkSurfaceCapabilitiesKHR caps{};
        if (pfnSurfCaps(physDev, pCreateInfo->surface, &caps) == VK_SUCCESS) {
            trimmedSci = *pCreateInfo;
            bool modified = false;
            if (trimFifo && pCreateInfo->presentMode == VK_PRESENT_MODE_FIFO_KHR && pCreateInfo->minImageCount > 2u) {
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
    if (r != VK_SUCCESS && useSci != pCreateInfo && pCreateInfo->oldSwapchain == VK_NULL_HANDLE) {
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
            // Retire previous swapchain debug views into deferred ring so in-flight GPU work never hits a destroyed view!
            for (uint32_t i = 0; i < kMaxSwapImages; ++i) {
                if (d->swapchainDebugViews[i]) {
                    retireDebugViewLocked(*d, d->swapchainDebugViews[i]);
                    d->swapchainDebugViews[i] = VK_NULL_HANDLE;
                }
            }
            d->swapchainW = w;
            d->swapchainH = h;
            d->swapchainFormat = pCreateInfo->imageFormat;
            d->swapchainGen++;
            d->cpuCacheKeys[0].valid = false;
            d->cpuCacheKeys[1].valid = false;
            memset(d->presentSrcImgs, 0, sizeof(d->presentSrcImgs));
            d->presentSrcCursor = 0u;
            d->flatHdrSceneHold = 0u;
            d->flatSceneDepthCount = 0u;
            d->flatSceneColorCount = 0u;
            d->sawHdrSceneThisFrame = false;
            d->sawCompositeThisFrame = false;
            d->hadCompositePrevFrame = false;
            d->hadOffscreenScenePrevFrame = false;
            d->sawHeadlessPresentXfer = false;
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
            if (d->lastSwapchain == swapchain) {
                d->lastSwapchain = VK_NULL_HANDLE;
                d->samplingFrame = false;
                d->pendingSampleFlush = false;
                d->sampledFrameBatches = 0u;
                d->sampledFrameGpuMs = 0.0;
            }
        }
    }
    if (pfn) pfn(device, swapchain, pAllocator);
}

static bool isTimerQueueLocked(const DeviceSlot& d, VkQueue queue) {
    if (d.tsPool == VK_NULL_HANDLE || d.timerPool == VK_NULL_HANDLE || queue == VK_NULL_HANDLE) return false;
    for (uint32_t i = 0; i < d.timerQueueCount; ++i) {
        if (d.timerQueues[i] == queue) return true;
    }
    return false;
}

static void harvestCompletedFrameTimersLocked(DeviceSlot& d) {
    uint32_t mask = d.inFlightTimerMask;
    if (mask == 0u || d.tsPool == VK_NULL_HANDLE || !d.GetFenceStatus || !d.ResetFences ||
        !d.GetQueryPoolResults || d.timestampPeriodNs <= 0.0f) {
        return;
    }
    while (mask != 0u) {
        uint32_t s = static_cast<uint32_t>(__builtin_ctz(mask));
        mask &= (mask - 1u);
        if (!d.timerInFlight[s] || d.timerFences[s] == VK_NULL_HANDLE) {
            d.inFlightTimerMask &= ~(1u << s);
            continue;
        }
        if (d.GetFenceStatus(d.device, d.timerFences[s]) != VK_SUCCESS) continue;
        uint64_t ts[2] = {0ULL, 0ULL};
        VkResult qr = d.GetQueryPoolResults(
            d.device, d.tsPool, s * 2u, 2u, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        d.ResetFences(d.device, 1u, &d.timerFences[s]);
        d.timerInFlight[s] = false;
        d.timerReserved[s] = false;
        d.inFlightTimerMask &= ~(1u << s);
        if (qr == VK_SUCCESS && ts[1] > ts[0]) {
            double ms = static_cast<double>(ts[1] - ts[0]) * static_cast<double>(d.timestampPeriodNs) * 1e-6;
            if (ms > 0.0 && ms < 250.0) {
                d.sampledFrameGpuMs += ms;
                d.sampledFrameBatches++;
            }
        }
    }
    if (d.pendingSampleFlush && d.inFlightTimerMask == 0u) {
        if (d.sampledFrameBatches > 0u && d.sampledFrameGpuMs > 0.0 && d.sampledFrameGpuMs < 250.0) {
            float sampleMs = static_cast<float>(d.sampledFrameGpuMs);
            d.frameGpuMs = (d.frameGpuMs <= 0.01f) ? sampleMs : (0.25f * sampleMs + 0.75f * d.frameGpuMs);
        }
        d.sampledFrameGpuMs = 0.0;
        d.sampledFrameBatches = 0u;
        d.pendingSampleFlush = false;
    }
}

// Per-batch GPU timestamp pair used ONLY on the 5 Hz sampled Flat Theater frame (0 extra submits on
// 96% of Theater frames and 100% of VR Scene frames; both submits execute on the caller-synchronized
// vkQueueSubmit queue so inter-batch CPU idle gaps are excluded and vkQueuePresentKHR never submits).
static int32_t beginSampledBatchTimer(DeviceSlot& d, VkQueue queue) {
    VkCommandBuffer startCb = VK_NULL_HANDLE;
    VkQueryPool qpool = VK_NULL_HANDLE;
    uint32_t slot = 0u;
    PFN_vkBeginCommandBuffer pfnBegin = nullptr;
    PFN_vkEndCommandBuffer pfnEnd = nullptr;
    PFN_vkCmdResetQueryPool pfnResetQ = nullptr;
    PFN_vkCmdWriteTimestamp pfnWriteTs = nullptr;
    PFN_vkQueueSubmit pfnSubmit = nullptr;
    {
        LockGuard lk(gLock);
        if (gGate.vrSceneMode || !d.allowedProcess || !d.cfg.enabled ||
            !d.samplingFrame || !isTimerQueueLocked(d, queue)) {
            return -1;
        }
        harvestCompletedFrameTimersLocked(d);
        int32_t freeSlot = -1;
        for (uint32_t i = 0; i < kNumFrameTimers; ++i) {
            uint32_t cand = (d.nextTimerSlot + i) & (kNumFrameTimers - 1u);
            if (!d.timerInFlight[cand] && !d.timerReserved[cand]) {
                freeSlot = static_cast<int32_t>(cand);
                d.nextTimerSlot = cand + 1u;
                break;
            }
        }
        if (freeSlot < 0) return -1;
        slot = static_cast<uint32_t>(freeSlot);
        startCb = d.timerCbs[slot * 2u];
        qpool = d.tsPool;
        pfnBegin = d.BeginCommandBuffer;
        pfnEnd = d.EndCommandBuffer;
        pfnResetQ = d.CmdResetQueryPool;
        pfnWriteTs = d.CmdWriteTimestamp;
        pfnSubmit = d.QueueSubmit;
        if (!startCb || !qpool || !pfnBegin || !pfnEnd || !pfnResetQ || !pfnWriteTs || !pfnSubmit) return -1;
        d.timerReserved[slot] = true;
    }

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    if (pfnBegin(startCb, &bi) == VK_SUCCESS) {
        pfnResetQ(startCb, qpool, slot * 2u, 2u);
        pfnWriteTs(startCb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, slot * 2u);
        if (pfnEnd(startCb) == VK_SUCCESS) {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0u, nullptr, nullptr, 1u, &startCb, 0u, nullptr};
            if (pfnSubmit(queue, 1u, &si, VK_NULL_HANDLE) == VK_SUCCESS) {
                return static_cast<int32_t>(slot);
            }
        }
    }
    LockGuard lk(gLock);
    d.timerReserved[slot] = false;
    return -1;
}

static void endSampledBatchTimer(DeviceSlot& d, VkQueue queue, int32_t slotIdx, bool submitSucceeded) {
    if (slotIdx < 0 || static_cast<uint32_t>(slotIdx) >= kNumFrameTimers) return;
    const uint32_t uslot = static_cast<uint32_t>(slotIdx);
    if (!submitSucceeded || queue == VK_NULL_HANDLE) {
        LockGuard lk(gLock);
        d.timerReserved[uslot] = false;
        return;
    }
    VkCommandBuffer endCb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueryPool qpool = VK_NULL_HANDLE;
    PFN_vkBeginCommandBuffer pfnBegin = nullptr;
    PFN_vkEndCommandBuffer pfnEnd = nullptr;
    PFN_vkCmdWriteTimestamp pfnWriteTs = nullptr;
    PFN_vkQueueSubmit pfnSubmit = nullptr;
    {
        LockGuard lk(gLock);
        endCb = d.timerCbs[uslot * 2u + 1u];
        fence = d.timerFences[uslot];
        qpool = d.tsPool;
        pfnBegin = d.BeginCommandBuffer;
        pfnEnd = d.EndCommandBuffer;
        pfnWriteTs = d.CmdWriteTimestamp;
        pfnSubmit = d.QueueSubmit;
    }
    if (endCb && fence && qpool && pfnBegin && pfnEnd && pfnWriteTs && pfnSubmit) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        if (pfnBegin(endCb, &bi) == VK_SUCCESS) {
            pfnWriteTs(endCb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, uslot * 2u + 1u);
            if (pfnEnd(endCb) == VK_SUCCESS) {
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0u, nullptr, nullptr, 1u, &endCb, 0u, nullptr};
                if (pfnSubmit(queue, 1u, &si, fence) == VK_SUCCESS) {
                    LockGuard lk(gLock);
                    d.timerInFlight[uslot] = true;
                    d.inFlightTimerMask |= (1u << uslot);
                    return;
                }
            }
        }
    }
    LockGuard lk(gLock);
    d.timerReserved[uslot] = false;
}

static bool hasFlatKeyLocked(const uint64_t* arr, uint32_t cnt, uint64_t hk) {
    if (hk == 0ULL || hk == kTombstoneU64) return false;
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (arr[i] == hk) return true;
    }
    return false;
}

static bool hasOtherFlatKeyLocked(const uint64_t* arr, uint32_t cnt, uint64_t excludeHk) {
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (arr[i] != 0ULL && arr[i] != excludeHk) return true;
    }
    return false;
}

static void addFlatKeyLocked(uint64_t* arr, uint32_t& ioCnt, uint32_t cap, uint64_t hk) {
    if (hk == 0ULL || hk == kTombstoneU64) return;
    for (uint32_t i = 0u; i < ioCnt && i < cap; ++i) {
        if (arr[i] == hk) return;
    }
    if (ioCnt < cap) arr[ioCnt++] = hk;
}

static bool hasAnyPresentSrcLocked(const DeviceSlot& d) {
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (d.presentSrcImgs[i] != 0ULL) return true;
    }
    return false;
}

static void latchPresentBoundaryLocked(DeviceSlot& d) {
    bool sawTrueOffscreen = false;
    for (uint32_t i = 0u; i < d.flatSceneColorCount && i < 8u; ++i) {
        const uint64_t hk = d.flatSceneColorKeys[i];
        if (hk != 0ULL && !isSwapchainImageKeyLocked(d, hk) && !isPresentSrcImgKeyLocked(d, hk)) {
            sawTrueOffscreen = true;
            break;
        }
    }
    d.hadOffscreenScenePrevFrame = sawTrueOffscreen;
    d.hadCompositePrevFrame = d.sawCompositeThisFrame;
    if (!d.sawHdrSceneThisFrame && d.flatHdrSceneHold > 0u) {
        d.flatHdrSceneHold--;
    }
    d.sawHdrSceneThisFrame = false;
    d.sawCompositeThisFrame = false;
    d.flatSceneDepthCount = 0u;
    d.flatSceneColorCount = 0u;
    d.sawHeadlessPresentXfer = false;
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
                devPtr->drewDebugThisPresent = false;
                latchPresentBoundaryLocked(*devPtr);
                if (devPtr->samplingFrame) {
                    devPtr->samplingFrame = false;
                    devPtr->pendingSampleFlush = true;
                }
                harvestCompletedFrameTimersLocked(*devPtr);
                if (!devPtr->cfg.enabled) {
                    devPtr->samplingFrame = false;
                    devPtr->pendingSampleFlush = false;
                    devPtr->sampledFrameBatches = 0u;
                    devPtr->sampledFrameGpuMs = 0.0;
                    devPtr->frameGpuMs = 0.0f;
                } else if (!gGate.vrSceneMode && !devPtr->pendingSampleFlush &&
                           devPtr->inFlightTimerMask == 0u &&
                           (devPtr->lastFrameSampleNs == 0ULL ||
                            nowNs - devPtr->lastFrameSampleNs >= 200000000ULL)) {
                    devPtr->samplingFrame = true;
                    devPtr->sampledFrameBatches = 0u;
                    devPtr->sampledFrameGpuMs = 0.0;
                    devPtr->lastFrameSampleNs = nowNs;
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
    VkResult presRes = pfn(queue, pPresentInfo);

    // Post-present drift-free monotonic frame limiter: presents the finished frame to Gamescope immediately
    // (zero added display latency), then sleeps via CLOCK_MONOTONIC TIMER_ABSTIME before returning to the
    // game's input/simulation loop while vrcompositor keeps tracking head & hands at full 120 Hz!
    if (devPtr) {
        uint64_t targetNs = 0ULL;
        uint64_t afterNs  = nowMonoNs();
        {
            LockGuard lk(gLock);
            uint32_t fpsCap = (devPtr->allowedProcess && devPtr->cfg.enabled) ? devPtr->cfg.fpsLimit : 0u;
            if (fpsCap >= 15u && fpsCap <= 240u) {
                const uint64_t periodNs = (1000000000ULL + fpsCap / 2u) / fpsCap;
                if (devPtr->lastFpsLimit != fpsCap || devPtr->nextFrameDeadlineNs == 0ULL) {
                    devPtr->lastFpsLimit = fpsCap;
                    devPtr->nextFrameDeadlineNs = afterNs + periodNs;
                } else {
                    devPtr->nextFrameDeadlineNs += periodNs;
                    if (afterNs > devPtr->nextFrameDeadlineNs + periodNs) {
                        devPtr->nextFrameDeadlineNs = afterNs + periodNs;
                    }
                }
                targetNs = devPtr->nextFrameDeadlineNs;
            } else {
                devPtr->lastFpsLimit = 0u;
                devPtr->nextFrameDeadlineNs = 0ULL;
            }
        }
        if (targetNs > afterNs) {
            timespec ts{};
            ts.tv_sec  = static_cast<time_t>(targetNs / 1000000000ULL);
            ts.tv_nsec = static_cast<long>(targetNs % 1000000000ULL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
        }
    }
    return presRes;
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
                        }
                        if (d->swapchainGen == 0ULL) d->swapchainGen = 1ULL;
                        pubW = d->swapchainW;
                        pubH = d->swapchainH;
                        pubGen = d->swapchainGen;
                    }
                }
                // Only track render-target / depth images so thousands of D3D12 texture SRVs never evict RTV/DSV metadata!
                if (pCreateInfo->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
                    ImageMeta im{};
                    im.hkey = handleKey64(*pImage);
                    im.image = *pImage;
                    im.width = pCreateInfo->extent.width;
                    im.height = pCreateInfo->extent.height;
                    im.mipLevels = pCreateInfo->mipLevels;
                    im.arrayLayers = pCreateInfo->arrayLayers;
                    im.samples = pCreateInfo->samples;
                    im.format = pCreateInfo->format;
                    upsertImageLocked(*d, im);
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
            eraseImageLocked(*d, image);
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
                    if (d->swapchainDebugViews[s] == VK_NULL_HANDLE && d->CreateImageView) {
                        VkImageViewCreateInfo ivci{};
                        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                        ivci.image = pCreateInfo->image;
                        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
                        ivci.format = d->swapchainFormat;
                        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                        d->CreateImageView(device, &ivci, nullptr, &d->swapchainDebugViews[s]);
                    }
                    break;
                }
            }
            const ImageMeta* im = findImageLocked(*d, pCreateInfo->image);
            if (im) {
                isTrackedRt = true;
                w = im->width;
                h = im->height;
                samples = im->samples;
            }
            if (isTrackedRt) {
                ViewMeta vm{};
                vm.hkey = handleKey64(*pView);
                vm.view = *pView;
                vm.image = pCreateInfo->image;
                vm.type = pCreateInfo->viewType;
                vm.format = pCreateInfo->format;
                vm.isSwapchain = isSwap;
                vm.baseMip = pCreateInfo->subresourceRange.baseMipLevel;
                vm.levelCount = pCreateInfo->subresourceRange.levelCount;
                vm.baseLayer = pCreateInfo->subresourceRange.baseArrayLayer;
                vm.layerCount = pCreateInfo->subresourceRange.layerCount;
                vm.width = w;
                vm.height = h;
                vm.samples = samples;
                upsertViewLocked(*d, vm);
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
            eraseViewLocked(*d, imageView);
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
                    uint16_t keepHead = (d->pools[i].pool == *pCommandPool) ? d->pools[i].headCbPlus1 : 0u;
                    d->pools[i] = {*pCommandPool, gfx, keepHead};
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
            int32_t poolIdx = -1;
            for (uint32_t p = 0; p < kMaxCmdPools; ++p) {
                if (d->pools[p].pool == commandPool) { poolIdx = static_cast<int32_t>(p); break; }
            }
            if (poolIdx >= 0) {
                uint16_t curPlus1 = d->pools[poolIdx].headCbPlus1;
                uint32_t guard = 0u;
                while (curPlus1 > 0u && guard++ < kMaxCmdBuffers) {
                    uint32_t ci = static_cast<uint32_t>(curPlus1 - 1u);
                    if (ci >= kMaxCmdBuffers) break;
                    curPlus1 = d->cbs[ci].nextInPoolPlus1;
                    releaseCmdBufResourceLocked(*d, d->cbs[ci]);
                    d->cbs[ci].recording = false;
                }
            } else if (d->hasUnpooledCbs) {
                for (uint32_t i = 0; i < kMaxCmdBuffers; ++i) {
                    if (d->cbs[i].hkey != 0ULL && d->cbs[i].hkey != kTombstoneU64 && d->cbs[i].pool == commandPool) {
                        releaseCmdBufResourceLocked(*d, d->cbs[i]);
                        d->cbs[i].recording = false;
                    }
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
            int32_t poolIdx = -1;
            for (uint32_t p = 0; p < kMaxCmdPools; ++p) {
                if (d->pools[p].pool == commandPool) { poolIdx = static_cast<int32_t>(p); break; }
            }
            if (poolIdx >= 0) {
                uint16_t curPlus1 = d->pools[poolIdx].headCbPlus1;
                uint32_t guard = 0u;
                while (curPlus1 > 0u && guard++ < kMaxCmdBuffers) {
                    uint32_t ci = static_cast<uint32_t>(curPlus1 - 1u);
                    if (ci >= kMaxCmdBuffers) break;
                    curPlus1 = d->cbs[ci].nextInPoolPlus1;
                    releaseCmdBufResourceLocked(*d, d->cbs[ci]);
                    d->cbs[ci] = CmdBufMeta{};
                    d->cbs[ci].hkey = kTombstoneU64;
                }
                d->pools[poolIdx] = CmdPoolMeta{};
            } else if (d->hasUnpooledCbs) {
                for (uint32_t i = 0; i < kMaxCmdBuffers; ++i) {
                    if (d->cbs[i].hkey != 0ULL && d->cbs[i].hkey != kTombstoneU64 && d->cbs[i].pool == commandPool) {
                        releaseCmdBufResourceLocked(*d, d->cbs[i]);
                        d->cbs[i] = CmdBufMeta{};
                        d->cbs[i].hkey = kTombstoneU64;
                    }
                }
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
            int32_t poolSlotIdx = -1;
            for (uint32_t p = 0; p < kMaxCmdPools; ++p) {
                if (d->pools[p].pool == pAllocateInfo->commandPool) {
                    gfx = d->pools[p].graphicsCapable;
                    poolSlotIdx = static_cast<int32_t>(p);
                    break;
                }
            }
            bool isPrim = (pAllocateInfo->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY) && gfx;
            for (uint32_t c = 0; c < pAllocateInfo->commandBufferCount; ++c) {
                VkCommandBuffer cb = pCommandBuffers[c];
                CmdBufMeta m{};
                m.hkey = handleKeyPtr(cb);
                m.key = dispatchKey(cb);
                m.cb = cb;
                m.pool = pAllocateInfo->commandPool;
                m.isPrimary = isPrim;
                upsertCmdBufLocked(*d, m, poolSlotIdx);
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
                        uint32_t cbIdx = static_cast<uint32_t>(cbm - d->cbs);
                        unlinkCbFromPoolLocked(*d, cbIdx);
                        releaseCmdBufResourceLocked(*d, *cbm);
                        *cbm = CmdBufMeta{};
                        cbm->hkey = kTombstoneU64;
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
    DeviceSlot* dPtr = nullptr;
    {
        LockGuard lk(gLock);
        dPtr = findDeviceLocked(commandBuffer);
        if (dPtr) {
            pfn = dPtr->BeginCommandBuffer;
            CmdBufMeta* cbm = findCmdBufLocked(*dPtr, commandBuffer);
            if (cbm) {
                // Implicit reset of prior recording on this command buffer (zero application-CB timestamps ->
                // 100% immune to VUID-vkCmdWriteTimestamp-suspended across vkd3d-proton suspended CBs!)
                releaseCmdBufResourceLocked(*dPtr, *cbm);
                cbm->recording = true;
                cbm->recordingGen++;
                cbm->hasVp = false;
                cbm->inFlatPass = false;
                cbm->openPassW = 0u;
                cbm->openPassH = 0u;
                VkCommandBufferUsageFlags u = pBeginInfo ? pBeginInfo->flags : 0u;
                cbm->oneTimeSubmit = ((u & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0u);
                cbm->eligibleSubmit = ((u & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) == 0u);
            }
        }
    }
    if (dPtr) pollLiveConfigIfNeeded(*dPtr, nowMonoNs());
    return pfn ? pfn(commandBuffer, pBeginInfo) : VK_ERROR_INITIALIZATION_FAILED;
}

static void finalizeOpenFlatPassLocked(CmdBufMeta& cbm) {
    if (!cbm.inFlatPass) return;
    cbm.inFlatPass = false;
    const FlatRecordedUse& u = cbm.openFlatUse;
    if (u.extIdx < 0 && u.depthKey == 0ULL) return;
    // Merge suspended/repeated segments targeting the exact same `(extIdx, colorKey, depthKey)` within one CB!
    for (uint32_t i = 0u; i < cbm.flatUseCount && i < kMaxCbFlatUses; ++i) {
        FlatRecordedUse& dst = cbm.flatUses[i];
        if (dst.extIdx == u.extIdx && dst.colorKey == u.colorKey && dst.depthKey == u.depthKey) {
            if (dst.ev.totalDraws == 0u && u.ev.firstDrawBypassQuad) {
                dst.ev.firstDrawBypassQuad = true;
            }
            dst.ev.totalDraws += u.ev.totalDraws;
            dst.ev.geoDraws   += u.ev.geoDraws;
            if (u.ev.vpW > 0u && u.ev.vpH > 0u && u.ev.vpWeight >= dst.ev.vpWeight) {
                dst.ev.vpX = u.ev.vpX;
                dst.ev.vpY = u.ev.vpY;
                dst.ev.vpW = u.ev.vpW;
                dst.ev.vpH = u.ev.vpH;
                dst.ev.vpWeight = u.ev.vpWeight;
            }
            dst.activeCfg    |= u.activeCfg;
            dst.isHdrOrMrt   |= u.isHdrOrMrt;
            dst.depthCleared |= u.depthCleared;
            dst.depthNoOp    &= u.depthNoOp;
            dst.isOutputImg  |= u.isOutputImg;
            return;
        }
    }
    if (cbm.flatUseCount < kMaxCbFlatUses) {
        cbm.flatUses[cbm.flatUseCount++] = u;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EndCommandBuffer(VkCommandBuffer commandBuffer) {
    PFN_vkEndCommandBuffer pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->EndCommandBuffer;
            CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
            if (cbm) {
                finalizeOpenFlatPassLocked(*cbm);
                cbm->recording = false;
                cbm->activeSwapView = VK_NULL_HANDLE;
                cbm->openPassW = 0u;
                cbm->openPassH = 0u;
            }
        }
    }
    return pfn ? pfn(commandBuffer) : VK_ERROR_INITIALIZATION_FAILED;
}

static bool ensureDebugRingPipelineLocked(DeviceSlot& d, VkFormat colorFmt) {
    if (colorFmt == VK_FORMAT_UNDEFINED) return false;
    if (!d.CreateShaderModule || !d.CreateDescriptorSetLayout || !d.CreateDescriptorPool ||
        !d.AllocateDescriptorSets || !d.UpdateDescriptorSets || !d.CreatePipelineLayout ||
        !d.CreateGraphicsPipelines || !d.CmdBindPipeline || !d.CmdBindDescriptorSets ||
        !d.CmdSetViewport || !d.CmdSetScissor || !d.CmdDraw ||
        !d.CmdBeginRendering || !d.CmdEndRendering) {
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

    if (d.debugPipe != VK_NULL_HANDLE) {
        retireDebugPipeLocked(d, d.debugPipe);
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
static VKAPI_ATTR void VKAPI_CALL layer_CmdBindPipeline(
    VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline
) {
    PFN_vkCmdBindPipeline pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdBindPipeline;
            if (d->allowedProcess && pipelineBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS) {
                CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
                if (cbm) {
                    const PipeMeta* pm = findPipeLocked(*d, pipeline);
                    cbm->hasBoundGraphicsPipe = true;
                    cbm->boundPipePatched = pm ? pm->patched : true;
                    cbm->boundHasDynamicFsr = pm ? pm->hasDynamicFsr : false;
                    if (pm) {
                        if ((pm->dynMask & kPipeDynDepthTest) == 0u)  cbm->curDepthTest = pm->depthTest;
                        if ((pm->dynMask & kPipeDynDepthWrite) == 0u) cbm->curDepthWrite = pm->depthWrite;
                        if ((pm->dynMask & kPipeDynDepthCmp) == 0u)   cbm->curDepthCmpAlways = pm->depthCmpAlways;
                    }
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, pipelineBindPoint, pipeline);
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
            if (d->allowedProcess) {
                CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
                if (cbm) cbm->boundHasDynamicFsr = true;
                const char* vkOptEnv = getenv("SF_VR_ENABLE_VK_OPT");
                const bool siblingVkOpt = gGate.vrSceneMode && vkOptEnv && strcmp(vkOptEnv, "1") == 0;
                if (!siblingVkOpt && pFragmentSize && (pFragmentSize->width > 1u || pFragmentSize->height > 1u)) {
                    // Application explicitly drives coarse pipeline VRS -> respect app VRS without mutating!
                    d->applicationVrs = true;
                    strncpy(d->statusReason, "app_owned_vrs", sizeof(d->statusReason) - 1);
                }
            }
            upgradeCombiner = d->allowedProcess && d->vrsCapable && !d->applicationVrs && d->cfg.enabled &&
                              (d->cfg.mode == SF_FLAT_MODE_NEUTRAL ||
                               d->cfg.mode == SF_FLAT_MODE_FIXED ||
                               d->cfg.mode == SF_FLAT_MODE_THEATER_VRS);
        }
    }
    if (!pfn) return;
    if (upgradeCombiner && pFragmentSize && combinerOps &&
        pFragmentSize->width == 1u && pFragmentSize->height == 1u &&
        combinerOps[1] == VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR) {
        // Upgrade vkd3d-proton's default {1,1} + {KEEP, KEEP} -> {KEEP, REPLACE} (requires only base FSR feature,
        // never non-trivial combiner ops!). Passes without a VRS attachment evaluate attachment rate as {1,1}.
        VkFragmentShadingRateCombinerOpKHR modOps[2] = {
            combinerOps[0],
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR,
        };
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
        if (!d || !d->allowedProcess || !d->cfg.enabled || !d->cfg.debug || d->drewDebugThisPresent) return;
        CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
        if (!cbm || !cbm->isPrimary || !cbm->recording || !cbm->eligibleSubmit ||
            cbm->inSuspendedChain || cbm->drewDebugRing) {
            return;
        }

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
        d->drewDebugThisPresent = true;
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

static bool extractSceneSubViewport(
    const float vp[4], uint32_t extW, uint32_t extH,
    uint16_t& outX, uint16_t& outY, uint16_t& outW, uint16_t& outH
) {
    if (extW == 0u || extH == 0u) return false;
    const float vx0 = (vp[2] >= 0.0f) ? vp[0] : (vp[0] + vp[2]);
    const float vy0 = (vp[3] >= 0.0f) ? vp[1] : (vp[1] + vp[3]);
    const float vw  = (vp[2] >= 0.0f) ? vp[2] : -vp[2];
    const float vh  = (vp[3] >= 0.0f) ? vp[3] : -vp[3];
    if (!__builtin_isfinite(vx0) || !__builtin_isfinite(vy0) ||
        !__builtin_isfinite(vw)  || !__builtin_isfinite(vh)) {
        return false;
    }
    if (vx0 < -1.0f || vy0 < -1.0f || vw < 320.0f || vh < 180.0f) return false;
    if ((vx0 + vw) > (static_cast<float>(extW) + 1.5f) ||
        (vy0 + vh) > (static_cast<float>(extH) + 1.5f)) {
        return false;
    }
    const uint32_t ix = (vx0 > 0.0f) ? static_cast<uint32_t>(vx0 + 0.5f) : 0u;
    const uint32_t iy = (vy0 > 0.0f) ? static_cast<uint32_t>(vy0 + 0.5f) : 0u;
    uint32_t iw = static_cast<uint32_t>(vw + 0.5f);
    uint32_t ih = static_cast<uint32_t>(vh + 0.5f);
    if (ix + iw > extW) iw = (extW > ix) ? (extW - ix) : 0u;
    if (iy + ih > extH) ih = (extH > iy) ? (extH - iy) : 0u;
    if (iw < 320u || ih < 180u || iw > 65535u || ih > 65535u) return false;

    const uint64_t lhs = static_cast<uint64_t>(iw) * static_cast<uint64_t>(extH);
    const uint64_t rhs = static_cast<uint64_t>(ih) * static_cast<uint64_t>(extW);
    const uint64_t diff = (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
    if (diff * 16ULL > lhs) return false;

    outX = static_cast<uint16_t>(ix);
    outY = static_cast<uint16_t>(iy);
    outW = static_cast<uint16_t>(iw);
    outH = static_cast<uint16_t>(ih);
    return true;
}

static void noteDrawOnCmdBufLocked(CmdBufMeta& cbm, uint32_t approxVerts, uint32_t instCount, uint32_t subDraws = 1u) {
    if (gGate.vrSceneMode || subDraws == 0u) return;
    // Depth is known-bypassed ONLY when depthTestEnable is explicitly FALSE, or depthWriteEnable is FALSE with compareOp == ALWAYS!
    const bool depthBypassed =
        (cbm.curDepthTest == 1u) ||
        (cbm.curDepthWrite == 1u && cbm.curDepthCmpAlways == 1u);
    const bool isGeo = !depthBypassed;

    FlatPassSummary& ev = cbm.isPrimary ? cbm.openFlatUse.ev : cbm.secSummary;
    if (cbm.isPrimary && !cbm.inFlatPass) return;

    if (ev.totalDraws == 0u && depthBypassed && subDraws == 1u && approxVerts <= 6u && instCount <= 1u) {
        ev.firstDrawBypassQuad = true;
    }
    ev.totalDraws += subDraws;
    if (isGeo) ev.geoDraws += subDraws;

    if (cbm.hasVp) {
        const uint32_t w = isGeo ? (subDraws * 4u) : 1u;
        if (cbm.isPrimary) {
            uint16_t sx = 0u, sy = 0u, sw = 0u, sh = 0u;
            if (cbm.openPassW > 0u && cbm.openPassH > 0u &&
                extractSceneSubViewport(cbm.lastVp, cbm.openPassW, cbm.openPassH, sx, sy, sw, sh)) {
                if (sx == ev.vpX && sy == ev.vpY && sw == ev.vpW && sh == ev.vpH) {
                    ev.vpWeight += w;
                } else if (w >= ev.vpWeight) {
                    ev.vpX = sx; ev.vpY = sy; ev.vpW = sw; ev.vpH = sh;
                    ev.vpWeight = w;
                }
            }
        } else {
            if (!ev.hasRawVp || w >= ev.vpWeight) {
                memcpy(ev.rawVp, cbm.lastVp, sizeof(ev.rawVp));
                ev.hasRawVp = true;
                ev.vpWeight = w;
            }
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetDepthTestEnable(
    VkCommandBuffer commandBuffer, VkBool32 depthTestEnable
) {
    PFN_vkCmdSetDepthTestEnable pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetDepthTestEnable;
            if (d->allowedProcess) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    cbm->curDepthTest = depthTestEnable ? 2u : 1u;
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, depthTestEnable);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetDepthWriteEnable(
    VkCommandBuffer commandBuffer, VkBool32 depthWriteEnable
) {
    PFN_vkCmdSetDepthWriteEnable pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetDepthWriteEnable;
            if (d->allowedProcess) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    cbm->curDepthWrite = depthWriteEnable ? 2u : 1u;
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, depthWriteEnable);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetDepthCompareOp(
    VkCommandBuffer commandBuffer, VkCompareOp depthCompareOp
) {
    PFN_vkCmdSetDepthCompareOp pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetDepthCompareOp;
            if (d->allowedProcess) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    cbm->curDepthCmpAlways = (depthCompareOp == VK_COMPARE_OP_ALWAYS) ? 1u : 2u;
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, depthCompareOp);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetViewport(
    VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewport* pViewports
) {
    PFN_vkCmdSetViewport pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetViewport;
            if (d->allowedProcess && firstViewport == 0u && viewportCount > 0u && pViewports != nullptr) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    cbm->lastVp[0] = pViewports[0].x;
                    cbm->lastVp[1] = pViewports[0].y;
                    cbm->lastVp[2] = pViewports[0].width;
                    cbm->lastVp[3] = pViewports[0].height;
                    cbm->hasVp = true;
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, firstViewport, viewportCount, pViewports);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdSetViewportWithCount(
    VkCommandBuffer commandBuffer, uint32_t viewportCount, const VkViewport* pViewports
) {
    PFN_vkCmdSetViewportWithCount pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdSetViewportWithCount;
            if (d->allowedProcess && viewportCount > 0u && pViewports != nullptr) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    cbm->lastVp[0] = pViewports[0].x;
                    cbm->lastVp[1] = pViewports[0].y;
                    cbm->lastVp[2] = pViewports[0].width;
                    cbm->lastVp[3] = pViewports[0].height;
                    cbm->hasVp = true;
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, viewportCount, pViewports);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdDraw(
    VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance
) {
    PFN_vkCmdDraw pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdDraw;
            if (d->allowedProcess && instanceCount > 0u) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    noteDrawOnCmdBufLocked(*cbm, vertexCount, instanceCount, 1u);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, vertexCount, instanceCount, firstVertex, firstInstance);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdDrawIndexed(
    VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex,
    int32_t vertexOffset, uint32_t firstInstance
) {
    PFN_vkCmdDrawIndexed pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdDrawIndexed;
            if (d->allowedProcess && instanceCount > 0u) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    noteDrawOnCmdBufLocked(*cbm, indexCount, instanceCount, 1u);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdDrawIndirect(
    VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride
) {
    PFN_vkCmdDrawIndirect pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdDrawIndirect;
            if (d->allowedProcess && drawCount > 0u) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    noteDrawOnCmdBufLocked(*cbm, 36u, 1u, drawCount);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, buffer, offset, drawCount, stride);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdDrawIndexedIndirect(
    VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride
) {
    PFN_vkCmdDrawIndexedIndirect pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdDrawIndexedIndirect;
            if (d->allowedProcess && drawCount > 0u) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    noteDrawOnCmdBufLocked(*cbm, 36u, 1u, drawCount);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, buffer, offset, drawCount, stride);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdDrawIndirectCount(
    VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
    VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride
) {
    PFN_vkCmdDrawIndirectCount pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdDrawIndirectCount;
            if (d->allowedProcess && maxDrawCount > 0u) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    noteDrawOnCmdBufLocked(*cbm, 36u, 1u, maxDrawCount < 16u ? maxDrawCount : 16u);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdDrawIndexedIndirectCount(
    VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
    VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride
) {
    PFN_vkCmdDrawIndexedIndirectCount pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdDrawIndexedIndirectCount;
            if (d->allowedProcess && maxDrawCount > 0u) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    noteDrawOnCmdBufLocked(*cbm, 36u, 1u, maxDrawCount < 16u ? maxDrawCount : 16u);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdDrawMultiEXT(
    VkCommandBuffer commandBuffer, uint32_t drawCount, const void* pVertexInfo,
    uint32_t instanceCount, uint32_t firstInstance, uint32_t stride
) {
    PfnCmdDrawMultiEXT pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdDrawMultiEXT;
            if (d->allowedProcess && drawCount > 0u && instanceCount > 0u) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    noteDrawOnCmdBufLocked(*cbm, 36u, instanceCount, drawCount);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, drawCount, pVertexInfo, instanceCount, firstInstance, stride);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdDrawMultiIndexedEXT(
    VkCommandBuffer commandBuffer, uint32_t drawCount, const void* pIndexInfo,
    uint32_t instanceCount, uint32_t firstInstance, uint32_t stride, const int32_t* pVertexOffset
) {
    PfnCmdDrawMultiIndexedEXT pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdDrawMultiIndexedEXT;
            if (d->allowedProcess && drawCount > 0u && instanceCount > 0u) {
                if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
                    noteDrawOnCmdBufLocked(*cbm, 36u, instanceCount, drawCount);
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, drawCount, pIndexInfo, instanceCount, firstInstance, stride, pVertexOffset);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdExecuteCommands(
    VkCommandBuffer commandBuffer, uint32_t commandBufferCount, const VkCommandBuffer* pCommandBuffers
) {
    PFN_vkCmdExecuteCommands pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdExecuteCommands;
            if (!gGate.vrSceneMode && d->allowedProcess && pCommandBuffers != nullptr && commandBufferCount > 0u) {
                CmdBufMeta* prim = findCmdBufLocked(*d, commandBuffer);
                if (prim && prim->isPrimary && prim->inFlatPass) {
                    FlatPassSummary& dst = prim->openFlatUse.ev;
                    for (uint32_t i = 0u; i < commandBufferCount; ++i) {
                        const CmdBufMeta* sec = findCmdBufLocked(*d, pCommandBuffers[i]);
                        if (!sec) continue;
                        const FlatPassSummary& sev = sec->secSummary;
                        if (dst.totalDraws == 0u && sev.firstDrawBypassQuad) {
                            dst.firstDrawBypassQuad = true;
                        }
                        dst.totalDraws += sev.totalDraws;
                        dst.geoDraws   += sev.geoDraws;
                        if (sev.hasRawVp && prim->openPassW > 0u && prim->openPassH > 0u) {
                            uint16_t sx = 0u, sy = 0u, sw = 0u, sh = 0u;
                            if (extractSceneSubViewport(sev.rawVp, prim->openPassW, prim->openPassH, sx, sy, sw, sh)) {
                                if (sx == dst.vpX && sy == dst.vpY && sw == dst.vpW && sh == dst.vpH) {
                                    dst.vpWeight += sev.vpWeight;
                                } else if (sev.vpWeight >= dst.vpWeight) {
                                    dst.vpX = sx; dst.vpY = sy; dst.vpW = sw; dst.vpH = sh;
                                    dst.vpWeight = sev.vpWeight;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    if (pfn) pfn(commandBuffer, commandBufferCount, pCommandBuffers);
}

static void notePresentSrcImgLocked(DeviceSlot& d, VkImage srcImg, VkImage dstImg) {
    if (srcImg == VK_NULL_HANDLE || dstImg == VK_NULL_HANDLE || srcImg == dstImg) return;
    if (!isSwapchainImageKeyLocked(d, handleKey64(dstImg))) return;
    d.sawHeadlessPresentXfer = true;
    const uint64_t h = handleKey64(srcImg);
    if (h == 0ULL || h == kTombstoneU64) return;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (d.presentSrcImgs[i] == h) return;
    }
    d.presentSrcImgs[d.presentSrcCursor++ & 7u] = h;
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdCopyImage(
    VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout,
    VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageCopy* pRegions
) {
    PFN_vkCmdCopyImage pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdCopyImage;
            if (d->allowedProcess) notePresentSrcImgLocked(*d, srcImage, dstImage);
        }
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
        if (d) {
            pfn = d->CmdCopyImage2;
            if (d->allowedProcess && pCopyImageInfo) {
                notePresentSrcImgLocked(*d, pCopyImageInfo->srcImage, pCopyImageInfo->dstImage);
            }
        }
    }
    if (!pfn || !pCopyImageInfo) return;
    pfn(commandBuffer, pCopyImageInfo);
    maybeDrawDebugRingOnTransferredSwapchain(commandBuffer, pCopyImageInfo->dstImage, pCopyImageInfo->dstImageLayout);
}

static void noteYFlippedBlitSrcLocked(DeviceSlot& d, VkImage srcImage, int32_t sy0, int32_t sy1, int32_t dy0, int32_t dy1) {
    const int64_t sSpan   = static_cast<int64_t>(sy1) - static_cast<int64_t>(sy0);
    const int64_t dSpan   = static_cast<int64_t>(dy1) - static_cast<int64_t>(dy0);
    const int64_t absS    = sSpan < 0 ? -sSpan : sSpan;
    const int64_t absD    = dSpan < 0 ? -dSpan : dSpan;
    const int64_t minSpan = gGate.vrSceneMode ? 640 : 360;
    if (absS < minSpan || absD < minSpan || (sSpan > 0) == (dSpan > 0)) return;
    const uint64_t h = handleKey64(srcImage);
    if (h == 0ULL || h == kTombstoneU64) return;
    for (uint32_t i = 0; i < 4u; ++i) {
        if (d.yFlippedBlitSrcImgs[i] == h) return;
    }
    d.yFlippedBlitSrcImgs[d.yFlippedBlitCursor++ & 3u] = h;
}

static bool hasYFlippedBlitSrcLocked(const DeviceSlot& d, uint64_t colH, uint64_t resH) {
    for (uint32_t i = 0; i < 4u; ++i) {
        const uint64_t h = d.yFlippedBlitSrcImgs[i];
        if (h != 0ULL && (h == colH || h == resH)) return true;
    }
    return false;
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBlitImage(
    VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout,
    VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageBlit* pRegions, VkFilter filter
) {
    PFN_vkCmdBlitImage pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdBlitImage;
            if (d->allowedProcess) {
                notePresentSrcImgLocked(*d, srcImage, dstImage);
                if (pRegions && regionCount > 0u) {
                    noteYFlippedBlitSrcLocked(*d, srcImage,
                                              pRegions[0].srcOffsets[0].y, pRegions[0].srcOffsets[1].y,
                                              pRegions[0].dstOffsets[0].y, pRegions[0].dstOffsets[1].y);
                }
            }
        }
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
        if (d) {
            pfn = d->CmdBlitImage2;
            if (d->allowedProcess && pBlitImageInfo) {
                notePresentSrcImgLocked(*d, pBlitImageInfo->srcImage, pBlitImageInfo->dstImage);
                if (pBlitImageInfo->pRegions && pBlitImageInfo->regionCount > 0u) {
                    const VkImageBlit2& r0 = pBlitImageInfo->pRegions[0];
                    noteYFlippedBlitSrcLocked(*d, pBlitImageInfo->srcImage,
                                              r0.srcOffsets[0].y, r0.srcOffsets[1].y,
                                              r0.dstOffsets[0].y, r0.dstOffsets[1].y);
                }
            }
        }
    }
    if (!pfn || !pBlitImageInfo) return;
    pfn(commandBuffer, pBlitImageInfo);
    maybeDrawDebugRingOnTransferredSwapchain(commandBuffer, pBlitImageInfo->dstImage, pBlitImageInfo->dstImageLayout);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdResolveImage(
    VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout,
    VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageResolve* pRegions
) {
    PFN_vkCmdResolveImage pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdResolveImage;
            if (d->allowedProcess) notePresentSrcImgLocked(*d, srcImage, dstImage);
        }
    }
    if (!pfn) return;
    pfn(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions);
    maybeDrawDebugRingOnTransferredSwapchain(commandBuffer, dstImage, dstImageLayout);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdResolveImage2(
    VkCommandBuffer commandBuffer, const VkResolveImageInfo2* pResolveImageInfo
) {
    PFN_vkCmdResolveImage2 pfn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (d) {
            pfn = d->CmdResolveImage2;
            if (d->allowedProcess && pResolveImageInfo) {
                notePresentSrcImgLocked(*d, pResolveImageInfo->srcImage, pResolveImageInfo->dstImage);
            }
        }
    }
    if (!pfn || !pResolveImageInfo) return;
    pfn(commandBuffer, pResolveImageInfo);
    maybeDrawDebugRingOnTransferredSwapchain(commandBuffer, pResolveImageInfo->dstImage, pResolveImageInfo->dstImageLayout);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBeginRendering(
    VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo
) {
    PFN_vkCmdBeginRendering pfnBegin = nullptr;
    PFN_vkCmdSetFragmentShadingRateKHR pfnSetFsr = nullptr;
    VkImageView rateView = VK_NULL_HANDLE;
    const void* chainPNext = pRenderingInfo ? pRenderingInfo->pNext : nullptr;
    bool needDynSetFsr = false;

    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (!d) return;
        pfnBegin = d->CmdBeginRendering;
        pfnSetFsr = d->CmdSetFragmentShadingRateKHR;
        if (!pRenderingInfo || !d->allowedProcess) {
            // Fast exit outside lock below
        } else {
            d->renderingInstances++;
            if (pRenderingInfo->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) {
                d->secondaryInstances++;
            }

            const bool isResuming   = (pRenderingInfo->flags & VK_RENDERING_RESUMING_BIT) != 0u;
            const bool isSuspending = (pRenderingInfo->flags & VK_RENDERING_SUSPENDING_BIT) != 0u;

            CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
            if (cbm) {
                cbm->inSuspendedChain = isSuspending;
                cbm->activeSwapView = VK_NULL_HANDLE;
                if (cbm->isPrimary && cbm->recording && cbm->eligibleSubmit &&
                    !isSuspending && !isResuming && !cbm->drewDebugRing && !d->drewDebugThisPresent &&
                    d->cfg.enabled && d->cfg.debug &&
                    pRenderingInfo->colorAttachmentCount == 1u &&
                    pRenderingInfo->pColorAttachments != nullptr &&
                    pRenderingInfo->pColorAttachments[0].imageView != VK_NULL_HANDLE &&
                    pRenderingInfo->pColorAttachments[0].storeOp == VK_ATTACHMENT_STORE_OP_STORE &&
                    pRenderingInfo->renderArea.offset.x == 0 &&
                    pRenderingInfo->renderArea.offset.y == 0 &&
                    pRenderingInfo->renderArea.extent.width == d->swapchainW &&
                    pRenderingInfo->renderArea.extent.height == d->swapchainH) {
                    const VkRenderingAttachmentInfo& ca0 = pRenderingInfo->pColorAttachments[0];
                    VkImageView candSwapView = (ca0.resolveMode != VK_RESOLVE_MODE_NONE && ca0.resolveImageView != VK_NULL_HANDLE)
                                                   ? ca0.resolveImageView
                                                   : ca0.imageView;
                    VkImageLayout candSwapLayout = (ca0.resolveMode != VK_RESOLVE_MODE_NONE && ca0.resolveImageView != VK_NULL_HANDLE)
                                                       ? ca0.resolveImageLayout
                                                       : ca0.imageLayout;
                    const ViewMeta* svm = findViewLocked(*d, candSwapView);
                    if (svm && svm->isSwapchain && svm->samples == VK_SAMPLE_COUNT_1_BIT) {
                        cbm->activeSwapView = svm->view;
                        cbm->activeSwapImage = svm->image;
                        cbm->activeSwapFormat = (svm->format != VK_FORMAT_UNDEFINED) ? svm->format : d->swapchainFormat;
                        cbm->activeSwapLayout = candSwapLayout;
                        cbm->activeSwapW = d->swapchainW;
                        cbm->activeSwapH = d->swapchainH;
                    }
                }
            }

            // Full DXVK + vkd3d-proton SUSPENDING/RESUMING scene pass support!
            // Because every pass at `(extW, extH)` binds the persistent `SharedExtentRate` `VkImageView`
            // and uploads happen strictly at queue-submission boundaries, SUSPENDING -> RESUMING chains
            // (including vkd3d-proton speculative fixup CBs) ALWAYS match 100% with zero barriers inside CBs!
            bool pNextClean = true;
            VkSampleCountFlagBits pNextMsrtssSamples = VK_SAMPLE_COUNT_1_BIT;
            for (const auto* rn = reinterpret_cast<const VkBaseInStructure*>(pRenderingInfo->pNext); rn; rn = rn->pNext) {
                if (rn->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_INFO_EXT) {
                    d->applicationVrs = true;
                    strncpy(d->statusReason, "app_owned_vrs", sizeof(d->statusReason) - 1);
                    pNextClean = false;
                    break;
                }
                if (rn->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR) {
                    const auto* rfsr = reinterpret_cast<const VkRenderingFragmentShadingRateAttachmentInfoKHR*>(rn);
                    if (rfsr->imageView != VK_NULL_HANDLE) {
                        d->applicationVrs = true;
                        strncpy(d->statusReason, "app_owned_vrs", sizeof(d->statusReason) - 1);
                        pNextClean = false;
                    } else if (rn == reinterpret_cast<const VkBaseInStructure*>(pRenderingInfo->pNext)) {
                        chainPNext = rn->pNext;
                    } else {
                        pNextClean = false;
                    }
                    break;
                }
                if (rn->sType == VK_STRUCTURE_TYPE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT) {
                    const auto* msr = reinterpret_cast<const VkMultisampledRenderToSingleSampledInfoEXT*>(rn);
                    if (msr->multisampledRenderToSingleSampledEnable == VK_TRUE) {
                        pNextMsrtssSamples = msr->rasterizationSamples;
                    }
                }
            }

            const uint32_t extW = pRenderingInfo->renderArea.extent.width;
            const uint32_t extH = pRenderingInfo->renderArea.extent.height;
            const bool isVrMode = gGate.vrSceneMode;
            if (gGate.isTestProcess) {
                refreshEngineFlagsFromEnvLocked(false);
            }
            if (cbm && cbm->isPrimary) {
                finalizeOpenFlatPassLocked(*cbm);
            }
            // Support BOTH OpenXR/Vulkan `VK_KHR_multiview` (`viewMask == 0x3`) AND Unity/DXVK D3D11
            // Single-Pass Instanced `SV_RenderTargetArrayIndex` (`viewMask == 0 && layerCount == 2`)!
            const bool isVrStereoArray = isVrMode &&
                                         (pRenderingInfo->viewMask == 0x3u ||
                                          (pRenderingInfo->viewMask == 0u && pRenderingInfo->layerCount == 2u));

            auto isAllowed2DView = [isVrStereoArray](const ViewMeta* vm) -> bool {
                if (!vm) return false;
                if (vm->type != VK_IMAGE_VIEW_TYPE_2D && vm->type != VK_IMAGE_VIEW_TYPE_2D_ARRAY) return false;
                if (vm->baseMip != 0u) return false;
                if (vm->layerCount == 1u || vm->layerCount == VK_REMAINING_ARRAY_LAYERS) return true;
                if (isVrStereoArray && vm->layerCount >= 2u) return true;
                return false;
            };

            const bool depthNull = (pRenderingInfo->pDepthAttachment == nullptr ||
                                    pRenderingInfo->pDepthAttachment->imageView == VK_NULL_HANDLE);
            bool hasValidDepth = !depthNull;
            const ViewMeta* color0Meta = (pRenderingInfo->colorAttachmentCount >= 1u &&
                                          pRenderingInfo->pColorAttachments != nullptr &&
                                          pRenderingInfo->pColorAttachments[0].imageView != VK_NULL_HANDLE)
                                             ? findViewLocked(*d, pRenderingInfo->pColorAttachments[0].imageView)
                                             : nullptr;
            const ViewMeta* resolve0Meta = (pRenderingInfo->colorAttachmentCount >= 1u &&
                                            pRenderingInfo->pColorAttachments != nullptr &&
                                            pRenderingInfo->pColorAttachments[0].resolveMode != VK_RESOLVE_MODE_NONE &&
                                            pRenderingInfo->pColorAttachments[0].resolveImageView != VK_NULL_HANDLE)
                                               ? findViewLocked(*d, pRenderingInfo->pColorAttachments[0].resolveImageView)
                                               : nullptr;
            const ViewMeta* depthMeta = (!depthNull)
                                            ? findViewLocked(*d, pRenderingInfo->pDepthAttachment->imageView)
                                            : nullptr;

            // In Flat mode, use full backing attachment dimensions so DXVK 3.x trimmed `LOAD` renderAreas
            // align 1:1 with absolute framebuffer FSR texel coordinates!
            uint32_t attW = extW;
            uint32_t attH = extH;
            if (!isVrMode) {
                if (color0Meta && color0Meta->width >= 640u && color0Meta->height >= 360u) {
                    attW = color0Meta->width;
                    attH = color0Meta->height;
                } else if (depthMeta && depthMeta->width >= 640u && depthMeta->height >= 360u) {
                    attW = depthMeta->width;
                    attH = depthMeta->height;
                }
            }
            const bool renderAreaValid = isVrMode
                ? (pRenderingInfo->renderArea.offset.x == 0 && pRenderingInfo->renderArea.offset.y == 0)
                : (pRenderingInfo->renderArea.offset.x >= 0 && pRenderingInfo->renderArea.offset.y >= 0 &&
                   extW > 0u && extH > 0u &&
                   static_cast<uint32_t>(pRenderingInfo->renderArea.offset.x) + extW <= attW &&
                   static_cast<uint32_t>(pRenderingInfo->renderArea.offset.y) + extH <= attH);

            bool isDepthOnlyPrepass = false;
            if (color0Meta == nullptr ||
                (pRenderingInfo->colorAttachmentCount >= 1u && pRenderingInfo->pColorAttachments != nullptr &&
                 pRenderingInfo->pColorAttachments[0].storeOp == VK_ATTACHMENT_STORE_OP_NONE &&
                 pRenderingInfo->pColorAttachments[0].resolveMode == VK_RESOLVE_MODE_NONE)) {
                isDepthOnlyPrepass = (!isVrMode && hasValidDepth && depthMeta != nullptr);
                hasValidDepth = false;
            }
            if (cbm && cbm->isPrimary) {
                cbm->openPassW = attW;
                cbm->openPassH = attH;
            }

            bool extentMatchesScene = false;
            uint8_t vrEyeSlot = 0u;
            uint8_t vrDirectSubmit = 0u;
            if (isVrMode) {
                if (hasValidDepth && renderAreaValid) {
                    VkAttachmentLoadOp c0Load = (pRenderingInfo->colorAttachmentCount >= 1u && pRenderingInfo->pColorAttachments)
                                                    ? pRenderingInfo->pColorAttachments[0].loadOp
                                                    : VK_ATTACHMENT_LOAD_OP_LOAD;
                    extentMatchesScene = classifyVrSceneExtentAndSlotLocked(
                        *d, extW, extH, isVrStereoArray ? 0x3u : pRenderingInfo->viewMask,
                        color0Meta ? color0Meta->image : VK_NULL_HANDLE,
                        resolve0Meta ? resolve0Meta->image : VK_NULL_HANDLE,
                        c0Load, vrEyeSlot, vrDirectSubmit);
                }
            } else if (d->swapchainW >= 640u && d->swapchainH >= 360u &&
                       attW >= (d->swapchainW / 2u) && attW <= (d->swapchainW * 2u) &&
                       attH >= (d->swapchainH / 2u) && attH <= (d->swapchainH * 2u)) {
                uint64_t lhs = static_cast<uint64_t>(attW) * static_cast<uint64_t>(d->swapchainH);
                uint64_t rhs = static_cast<uint64_t>(attH) * static_cast<uint64_t>(d->swapchainW);
                uint64_t diff = (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
                extentMatchesScene = (diff * 16ULL <= lhs);  // Aspect ratio within <= 6.25% (rejects square shadow maps!)
            }

            // Record scene-sized depth-only Z-prepasses on primary CBs so their depth handle & sub-viewport
            // establish the upstream camera domain at submit time without needing attachment VRS themselves!
            if (isDepthOnlyPrepass && extentMatchesScene && renderAreaValid &&
                cbm && cbm->isPrimary && cbm->recording && cbm->eligibleSubmit) {
                FlatRecordedUse zp{};
                zp.extIdx = -1;
                zp.depthCleared = (pRenderingInfo->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) ? 1u : 0u;
                zp.depthKey = handleKey64(depthMeta->image);
                cbm->openFlatUse = zp;
                cbm->inFlatPass = true;
            }

            const VkRenderingFlags allowedFlags =
                VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT |
                VK_RENDERING_SUSPENDING_BIT |
                VK_RENDERING_RESUMING_BIT;
            bool flagsClean = (pRenderingInfo->flags & ~allowedFlags) == 0u;
            bool layerAndMaskOk = isVrStereoArray
                                      ? true
                                      : (pRenderingInfo->layerCount == 1u && pRenderingInfo->viewMask == 0u);

            if (!hasValidDepth) d->rejNoDepth++;
            else if (!extentMatchesScene || !renderAreaValid) d->rejExtent++;
            else if (!flagsClean || !layerAndMaskOk) d->rejFlags++;
            else if (!pNextClean) d->rejPNext++;

            bool ok = d->vrsCapable && !d->applicationVrs &&
                      pNextClean &&
                      flagsClean &&
                      layerAndMaskOk &&
                      renderAreaValid &&
                      extentMatchesScene &&
                      pRenderingInfo->colorAttachmentCount >= 1u &&
                      pRenderingInfo->pColorAttachments != nullptr &&
                      hasValidDepth;

            uint8_t passSampleCap = 0u;
            if (ok) {
                VkSampleCountFlagBits passSamples = VK_SAMPLE_COUNT_1_BIT;
                bool hasSampleRef = false;
                if (hasValidDepth) {
                    const ViewMeta* dvm = findViewLocked(*d, pRenderingInfo->pDepthAttachment->imageView);
                    if (!isAllowed2DView(dvm)) {
                        ok = false;
                        d->rejView++;
                    } else {
                        passSamples = dvm->samples;
                        hasSampleRef = true;
                    }
                }
                for (uint32_t c = 0; ok && c < pRenderingInfo->colorAttachmentCount; ++c) {
                    const VkRenderingAttachmentInfo& ca = pRenderingInfo->pColorAttachments[c];
                    if (ca.imageView == VK_NULL_HANDLE) continue;
                    const ViewMeta* cvm = findViewLocked(*d, ca.imageView);
                    if (!isAllowed2DView(cvm)) {
                        ok = false;
                        d->rejView++;
                        break;
                    }
                    if (!hasSampleRef) {
                        passSamples = cvm->samples;
                        hasSampleRef = true;
                    } else if (cvm->samples != passSamples) {
                        ok = false;
                        d->rejView++;
                        break;
                    }
                    if (ca.resolveMode != VK_RESOLVE_MODE_NONE && ca.resolveImageView != VK_NULL_HANDLE) {
                        const ViewMeta* rvm = findViewLocked(*d, ca.resolveImageView);
                        if (!isAllowed2DView(rvm) || rvm->samples != VK_SAMPLE_COUNT_1_BIT) {
                            ok = false;
                            d->rejView++;
                            break;
                        }
                    }
                }
                if (ok) {
                    VkSampleCountFlagBits effSamples = (pNextMsrtssSamples > passSamples) ? pNextMsrtssSamples : passSamples;
                    passSampleCap = maxFragForSampleCount(
                        d->hwHas4x4, d->maxFsrRasterSamples, d->maxFsrCoverageSamples, effSamples);
                    if (passSampleCap < 2u) {
                        ok = false;
                        d->rejView++;
                    }
                }
            }

            if (ok) {
                if (!cbm || !cbm->isPrimary || !cbm->recording || !cbm->eligibleSubmit ||
                    (cbm->hasBoundGraphicsPipe && !cbm->boundPipePatched)) {
                    ok = false;
                } else {
                    VkImage effOutImg = (resolve0Meta && resolve0Meta->image != VK_NULL_HANDLE)
                                            ? resolve0Meta->image
                                            : (color0Meta ? color0Meta->image : VK_NULL_HANDLE);
                    const uint32_t bindW = isVrMode ? extW : attW;
                    const uint32_t bindH = isVrMode ? extH : attH;
                    d->lastSceneW = bindW;
                    d->lastSceneH = bindH;
                    d->candidateInstances++;

                    bool activeInject = d->cfg.enabled &&
                                        (d->cfg.mode == SF_FLAT_MODE_NEUTRAL ||
                                         d->cfg.mode == SF_FLAT_MODE_FIXED ||
                                         d->cfg.mode == SF_FLAT_MODE_THEATER_VRS);

                    if (isVrMode) {
                        if (activeInject) {
                            int32_t eIdx = acquireSharedExtentLocked(
                                *d, bindW, bindH, passSampleCap, vrEyeSlot, vrDirectSubmit, 0ULL, 0ULL);
                            if (eIdx >= 0 && static_cast<uint32_t>(eIdx) < kMaxSharedExtents) {
                                d->sharedExtents[eIdx].lastColorImg   = color0Meta ? color0Meta->image : VK_NULL_HANDLE;
                                d->sharedExtents[eIdx].lastResolveImg = resolve0Meta ? resolve0Meta->image : VK_NULL_HANDLE;
                                cbm->sharedExtentMask |= (1ULL << static_cast<uint32_t>(eIdx));
                                rateView = d->sharedExtents[eIdx].view;
                                needDynSetFsr = (!cbm->hasBoundGraphicsPipe || cbm->boundHasDynamicFsr);
                                d->selectedInstances++;
                                strncpy(d->statusReason, "active", sizeof(d->statusReason) - 1);
                            }
                        } else if (d->cfg.enabled && d->cfg.mode == SF_FLAT_MODE_OBSERVE) {
                            strncpy(d->statusReason, "observing", sizeof(d->statusReason) - 1);
                        } else {
                            strncpy(d->statusReason, "disabled", sizeof(d->statusReason) - 1);
                        }
                    } else {
                        // Flat mode: bind persistent attachment-identity `(colorKey, depthKey)` rate view at record time;
                        // resolve scene vs terminal-composite role, active sub-viewport, and `vFlip` at submit time!
                        uint32_t liveColorCount = 0u;
                        for (uint32_t c = 0u; c < pRenderingInfo->colorAttachmentCount; ++c) {
                            if (pRenderingInfo->pColorAttachments[c].imageView != VK_NULL_HANDLE) ++liveColorCount;
                        }
                        const VkFormat c0Fmt = color0Meta ? color0Meta->format : VK_FORMAT_UNDEFINED;
                        const uint64_t outHk = handleKey64(effOutImg);
                        const uint64_t colHk = color0Meta ? handleKey64(color0Meta->image) : 0ULL;
                        const uint64_t depHk = depthMeta ? handleKey64(depthMeta->image) : 0ULL;
                        // Ubuntu 24.04 libvulkan-dev (1.3.275) predates VK_ATTACHMENT_LOAD_OP_NONE_KHR (1.3.279);
                        // VK_ATTACHMENT_LOAD_OP_NONE_EXT / _KHR / _NONE all share enum value 1000400000.
                        static constexpr VkAttachmentLoadOp kSfAttachmentLoadOpNone =
                            static_cast<VkAttachmentLoadOp>(1000400000);
                        const VkRenderingAttachmentInfo& da = *pRenderingInfo->pDepthAttachment;
                        const bool depNoOp =
                            (da.loadOp == kSfAttachmentLoadOpNone &&
                             da.storeOp == VK_ATTACHMENT_STORE_OP_NONE &&
                             (pRenderingInfo->pStencilAttachment == nullptr ||
                              pRenderingInfo->pStencilAttachment->imageView == VK_NULL_HANDLE ||
                              (pRenderingInfo->pStencilAttachment->loadOp == kSfAttachmentLoadOpNone &&
                               pRenderingInfo->pStencilAttachment->storeOp == VK_ATTACHMENT_STORE_OP_NONE)));

                        if (activeInject) {
                            int32_t eIdx = acquireSharedExtentLocked(
                                *d, bindW, bindH, passSampleCap, 0u, 0u, outHk, depHk);
                            if (eIdx >= 0 && static_cast<uint32_t>(eIdx) < kMaxSharedExtents) {
                                d->sharedExtents[eIdx].lastColorImg   = color0Meta ? color0Meta->image : VK_NULL_HANDLE;
                                d->sharedExtents[eIdx].lastResolveImg = resolve0Meta ? resolve0Meta->image : VK_NULL_HANDLE;
                                cbm->sharedExtentMask |= (1ULL << static_cast<uint32_t>(eIdx));
                                rateView = d->sharedExtents[eIdx].view;
                                needDynSetFsr = (!cbm->hasBoundGraphicsPipe || cbm->boundHasDynamicFsr);

                                FlatRecordedUse u{};
                                u.extIdx = static_cast<int16_t>(eIdx);
                                u.activeCfg = 1u;
                                u.isHdrOrMrt = (liveColorCount >= 2u || isHdrSceneRgbFloatFormat(c0Fmt)) ? 1u : 0u;
                                u.isDisplaySdr = (liveColorCount == 1u && isDisplaySdrColorFormat(c0Fmt)) ? 1u : 0u;
                                u.depthCleared = (da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) ? 1u : 0u;
                                u.depthNoOp = depNoOp ? 1u : 0u;
                                u.isOutputImg = ((color0Meta && color0Meta->isSwapchain) ||
                                                 (resolve0Meta && resolve0Meta->isSwapchain) ||
                                                 isSwapchainImageKeyLocked(*d, outHk) ||
                                                 isPresentSrcImgKeyLocked(*d, outHk) ||
                                                 isPresentSrcImgKeyLocked(*d, colHk))
                                                    ? 1u : 0u;
                                u.rawColorKey = colHk;
                                u.colorKey = outHk;
                                u.depthKey = depHk;
                                cbm->openFlatUse = u;
                                cbm->inFlatPass = true;
                                strncpy(d->statusReason, "active", sizeof(d->statusReason) - 1);
                            }
                        } else if (d->cfg.enabled && d->cfg.mode == SF_FLAT_MODE_OBSERVE) {
                            strncpy(d->statusReason, "observing", sizeof(d->statusReason) - 1);
                        } else {
                            strncpy(d->statusReason, "disabled", sizeof(d->statusReason) - 1);
                        }
                    }
                }
            }
        }
    }

    if (!pfnBegin) return;
    if (rateView == VK_NULL_HANDLE) {
        pfnBegin(commandBuffer, pRenderingInfo);
        return;
    }

    if (needDynSetFsr && pfnSetFsr) {
        const VkExtent2D kOneByOne{1u, 1u};
        const VkFragmentShadingRateCombinerOpKHR kOps[2] = {
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR,
        };
        pfnSetFsr(commandBuffer, &kOneByOne, kOps);
    }

    VkRenderingFragmentShadingRateAttachmentInfoKHR fsrAtt{
        VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR,
        chainPNext,
        rateView,
        VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
        {kSfFlatVrsTileSize, kSfFlatVrsTileSize}};
    VkRenderingInfo modRi = *pRenderingInfo;
    modRi.pNext = &fsrAtt;
    pfnBegin(commandBuffer, &modRi);
}

struct PostPassDebugDraw {
    PFN_vkCmdBeginRendering     pfnBegin = nullptr;
    PFN_vkCmdEndRendering       pfnEnd = nullptr;
    PFN_vkCmdPipelineBarrier    pfnBar = nullptr;
    PFN_vkCmdBindPipeline       pfnBindPipe = nullptr;
    PFN_vkCmdBindDescriptorSets pfnBindDs = nullptr;
    PFN_vkCmdSetViewport        pfnSetVp = nullptr;
    PFN_vkCmdSetScissor         pfnSetSc = nullptr;
    PFN_vkCmdDraw               pfnDraw = nullptr;
    VkPipeline                  dbgPipe = VK_NULL_HANDLE;
    VkPipelineLayout            dbgLayout = VK_NULL_HANDLE;
    VkDescriptorSet             dbgDs = VK_NULL_HANDLE;
    VkImage                     swapImg = VK_NULL_HANDLE;
    VkImageView                 swapView = VK_NULL_HANDLE;
    VkImageLayout               swapLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    uint32_t                    swapW = 0u;
    uint32_t                    swapH = 0u;
};

static void claimPostPassDebugDrawLocked(DeviceSlot& d, VkCommandBuffer commandBuffer, PostPassDebugDraw& out) {
    if (!d.allowedProcess) return;
    CmdBufMeta* cbm = findCmdBufLocked(d, commandBuffer);
    if (!cbm || cbm->activeSwapView == VK_NULL_HANDLE) return;

    VkImageView sv = cbm->activeSwapView;
    VkImage si = cbm->activeSwapImage;
    VkFormat sf = cbm->activeSwapFormat;
    VkImageLayout sl = cbm->activeSwapLayout;
    uint32_t sw = cbm->activeSwapW;
    uint32_t sh = cbm->activeSwapH;
    cbm->activeSwapView = VK_NULL_HANDLE;

    if (d.cfg.enabled && d.cfg.debug && !cbm->inSuspendedChain &&
        !cbm->drewDebugRing && !d.drewDebugThisPresent &&
        ensureDebugRingPipelineLocked(d, sf)) {
        int32_t rIdx = acquireRateResourceLocked(d, *cbm, sw, sh);
        if (rIdx >= 0 && static_cast<uint32_t>(rIdx) < kMaxRateResources &&
            ensureResourceDebugDescriptorSetLocked(d, d.resources[rIdx])) {
            FlatRateResource& res = d.resources[rIdx];
            res.needDebugUbo = true;
            cbm->drewDebugRing = true;
            d.drewDebugThisPresent = true;
            d.debugRingDraws++;
            out.pfnBegin = d.CmdBeginRendering;
            out.pfnEnd = d.CmdEndRendering;
            out.pfnBar = d.CmdPipelineBarrier;
            out.pfnBindPipe = d.CmdBindPipeline;
            out.pfnBindDs = d.CmdBindDescriptorSets;
            out.pfnSetVp = d.CmdSetViewport;
            out.pfnSetSc = d.CmdSetScissor;
            out.pfnDraw = d.CmdDraw;
            out.dbgPipe = d.debugPipe;
            out.dbgLayout = d.debugPipeLayout;
            out.dbgDs = res.debugDs;
            out.swapImg = si;
            out.swapView = sv;
            out.swapLayout = sl;
            out.swapW = sw;
            out.swapH = sh;
        }
    }
}

static void emitPostPassDebugDraw(VkCommandBuffer commandBuffer, const PostPassDebugDraw& dd) {
    if (dd.swapView == VK_NULL_HANDLE || dd.dbgPipe == VK_NULL_HANDLE || dd.dbgDs == VK_NULL_HANDLE ||
        !dd.pfnBegin || !dd.pfnEnd || !dd.pfnBar || !dd.pfnBindPipe || !dd.pfnBindDs ||
        !dd.pfnSetVp || !dd.pfnSetSc || !dd.pfnDraw) {
        return;
    }

    const bool needLayoutTransition = (dd.swapLayout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkImageMemoryBarrier preBar{};
    preBar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preBar.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    preBar.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    preBar.oldLayout = dd.swapLayout;
    preBar.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    preBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBar.image = dd.swapImg;
    preBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    dd.pfnBar(commandBuffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &preBar);

    VkRenderingAttachmentInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    cai.imageView = dd.swapView;
    cai.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    cai.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    cai.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = {{0, 0}, {dd.swapW, dd.swapH}};
    ri.layerCount = 1u;
    ri.colorAttachmentCount = 1u;
    ri.pColorAttachments = &cai;

    dd.pfnBegin(commandBuffer, &ri);
    dd.pfnBindPipe(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, dd.dbgPipe);
    dd.pfnBindDs(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, dd.dbgLayout, 0u, 1u, &dd.dbgDs, 0u, nullptr);
    VkViewport vp{0.0f, 0.0f, static_cast<float>(dd.swapW), static_cast<float>(dd.swapH), 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, {dd.swapW, dd.swapH}};
    dd.pfnSetVp(commandBuffer, 0u, 1u, &vp);
    dd.pfnSetSc(commandBuffer, 0u, 1u, &sc);
    dd.pfnDraw(commandBuffer, 3u, 1u, 0u, 0u);
    dd.pfnEnd(commandBuffer);

    if (needLayoutTransition) {
        VkImageMemoryBarrier postBar{};
        postBar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        postBar.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        postBar.dstAccessMask = 0u;
        postBar.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        postBar.newLayout = dd.swapLayout;
        postBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        postBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        postBar.image = dd.swapImg;
        postBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        dd.pfnBar(commandBuffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &postBar);
    }
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdEndRendering(VkCommandBuffer commandBuffer) {
    PFN_vkCmdEndRendering pfnEnd = nullptr;
    PostPassDebugDraw dd{};
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (!d) return;
        pfnEnd = d->CmdEndRendering;
        if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
            finalizeOpenFlatPassLocked(*cbm);
            cbm->openPassW = 0u;
            cbm->openPassH = 0u;
        }
        claimPostPassDebugDrawLocked(*d, commandBuffer, dd);
    }
    if (!pfnEnd) return;
    pfnEnd(commandBuffer);
    emitPostPassDebugDraw(commandBuffer, dd);
}

static void handleLegacyRenderPassBegin(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin,
    bool isRp2, VkSubpassContents contents, const VkSubpassBeginInfo* pSubpassBeginInfo
) {
    PFN_vkCmdBeginRenderPass pfn1 = nullptr;
    PFN_vkCmdBeginRenderPass2 pfn2 = nullptr;
    PFN_vkCmdSetFragmentShadingRateKHR pfnSetFsr = nullptr;
    PFN_vkCmdPipelineBarrier pfnBar = nullptr;
    PFN_vkCmdClearColorImage pfnClearCol = nullptr;
    bool fbPatched = false;
    bool isImageless = false;
    bool needDynSetFsr = false;
    bool needFallbackClear = false;
    uint32_t origAttCount = 0u;
    VkImage fallbackImg = VK_NULL_HANDLE;
    VkImageView extView = VK_NULL_HANDLE;

    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (!d) return;
        pfn1 = d->CmdBeginRenderPass;
        pfn2 = d->CmdBeginRenderPass2;
        pfnSetFsr = d->CmdSetFragmentShadingRateKHR;
        pfnBar = d->CmdPipelineBarrier;
        pfnClearCol = d->CmdClearColorImage;
        d->legacyRenderPasses++;

        if (pRenderPassBegin && d->allowedProcess) {
            d->renderingInstances++;
            VkSubpassContents effContents = (isRp2 && pSubpassBeginInfo) ? pSubpassBeginInfo->contents : contents;
            if (effContents == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS) {
                d->secondaryInstances++;
            }

            CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer);
            const RenderPassMeta* rpm = findRenderPassLocked(*d, pRenderPassBegin->renderPass);
            const FramebufferMeta* fbm = findFramebufferLocked(*d, pRenderPassBegin->framebuffer);

            const VkRenderPassAttachmentBeginInfo* origRpabi = nullptr;
            const auto* cur = reinterpret_cast<const VkBaseInStructure*>(pRenderPassBegin->pNext);
            while (cur) {
                if (cur->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
                    origRpabi = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(cur);
                    break;
                }
                cur = cur->pNext;
            }

            VkImageView color0View = VK_NULL_HANDLE;
            VkImageView resolve0View = VK_NULL_HANDLE;
            VkImageView depthView = VK_NULL_HANDLE;
            if (fbm && !fbm->isImageless) {
                color0View = fbm->color0View;
                resolve0View = fbm->resolve0View;
                depthView = fbm->depthView;
            } else if (fbm && fbm->isImageless && rpm && origRpabi && origRpabi->pAttachments) {
                if (rpm->color0AttIdx < origRpabi->attachmentCount) {
                    color0View = origRpabi->pAttachments[rpm->color0AttIdx];
                }
                if (rpm->resolve0AttIdx < origRpabi->attachmentCount) {
                    resolve0View = origRpabi->pAttachments[rpm->resolve0AttIdx];
                }
                if (rpm->depthAttIdx < origRpabi->attachmentCount) {
                    depthView = origRpabi->pAttachments[rpm->depthAttIdx];
                }
            }

            if (cbm) {
                if (cbm->isPrimary) finalizeOpenFlatPassLocked(*cbm);
                cbm->inSuspendedChain = false;
                cbm->activeSwapView = VK_NULL_HANDLE;
                if (cbm->isPrimary && cbm->recording && cbm->eligibleSubmit &&
                    !cbm->drewDebugRing && !d->drewDebugThisPresent &&
                    d->cfg.enabled && d->cfg.debug && rpm &&
                    pRenderPassBegin->renderArea.offset.x == 0 &&
                    pRenderPassBegin->renderArea.offset.y == 0 &&
                    pRenderPassBegin->renderArea.extent.width == d->swapchainW &&
                    pRenderPassBegin->renderArea.extent.height == d->swapchainH) {
                    VkImageView candView = (resolve0View != VK_NULL_HANDLE) ? resolve0View : color0View;
                    VkImageLayout candLayout = (resolve0View != VK_NULL_HANDLE)
                                                   ? rpm->resolve0FinalLayout
                                                   : rpm->color0FinalLayout;
                    const bool validEndLayout =
                        (candLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
                         candLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ||
                         candLayout == VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR);
                    if (candView != VK_NULL_HANDLE && validEndLayout) {
                        const ViewMeta* svm = findViewLocked(*d, candView);
                        if (svm && svm->isSwapchain && svm->samples == VK_SAMPLE_COUNT_1_BIT) {
                            cbm->activeSwapView = svm->view;
                            cbm->activeSwapImage = svm->image;
                            cbm->activeSwapFormat = (svm->format != VK_FORMAT_UNDEFINED) ? svm->format : d->swapchainFormat;
                            cbm->activeSwapLayout = candLayout;
                            cbm->activeSwapW = d->swapchainW;
                            cbm->activeSwapH = d->swapchainH;
                        }
                    }
                }
            }

            if (rpm && rpm->patched && fbm && fbm->patched &&
                fbm->sharedExtIdx >= 0 && static_cast<uint32_t>(fbm->sharedExtIdx) < kMaxSharedExtents) {
                uint32_t eIdx = static_cast<uint32_t>(fbm->sharedExtIdx);
                fbPatched = true;
                isImageless = fbm->isImageless;
                origAttCount = rpm->origAttCount;

                const uint32_t extW = pRenderPassBegin->renderArea.extent.width;
                const uint32_t extH = pRenderPassBegin->renderArea.extent.height;
                bool extentMatchesScene = false;
                if (gGate.vrSceneMode) {
                    if (extW == fbm->width && extH == fbm->height &&
                        pRenderPassBegin->renderArea.offset.x == 0 &&
                        pRenderPassBegin->renderArea.offset.y == 0) {
                        const ViewMeta* c0m = (color0View != VK_NULL_HANDLE) ? findViewLocked(*d, color0View) : nullptr;
                        const ViewMeta* r0m = (!isImageless && fbm->resolve0View != VK_NULL_HANDLE)
                                                  ? findViewLocked(*d, fbm->resolve0View)
                                                  : nullptr;
                        uint8_t dynEyeSlot = d->sharedExtents[eIdx].eyeSlot;
                        uint8_t dynDirectSubmit = 0u;
                        extentMatchesScene = classifyVrSceneExtentAndSlotLocked(
                            *d, extW, extH, rpm->isMultiview ? 0x3u : 0u,
                            c0m ? c0m->image : VK_NULL_HANDLE,
                            r0m ? r0m->image : VK_NULL_HANDLE,
                            VK_ATTACHMENT_LOAD_OP_CLEAR, dynEyeSlot, dynDirectSubmit);
                        if (extentMatchesScene && isImageless) {
                            int32_t dynIdx = acquireSharedExtentLocked(*d, extW, extH, rpm->sampleFragCap, dynEyeSlot, dynDirectSubmit);
                            if (dynIdx >= 0 && static_cast<uint32_t>(dynIdx) < kMaxSharedExtents) {
                                eIdx = static_cast<uint32_t>(dynIdx);
                            }
                        }
                        if (extentMatchesScene) {
                            d->sharedExtents[eIdx].lastColorImg   = c0m ? c0m->image : VK_NULL_HANDLE;
                            d->sharedExtents[eIdx].lastResolveImg = r0m ? r0m->image : VK_NULL_HANDLE;
                        }
                    }
                } else if (d->swapchainW >= 640u && d->swapchainH >= 360u &&
                           extW == fbm->width && extH == fbm->height &&
                           pRenderPassBegin->renderArea.offset.x == 0 &&
                           pRenderPassBegin->renderArea.offset.y == 0 &&
                           extW >= (d->swapchainW / 2u) && extW <= (d->swapchainW * 2u) &&
                           extH >= (d->swapchainH / 2u) && extH <= (d->swapchainH * 2u)) {
                    uint64_t lhs = static_cast<uint64_t>(extW) * static_cast<uint64_t>(d->swapchainH);
                    uint64_t rhs = static_cast<uint64_t>(extH) * static_cast<uint64_t>(d->swapchainW);
                    uint64_t diff = (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
                    extentMatchesScene = (diff * 16ULL <= lhs);
                    if (extentMatchesScene && isImageless) {
                        const ViewMeta* c0m = (color0View != VK_NULL_HANDLE) ? findViewLocked(*d, color0View) : nullptr;
                        const ViewMeta* r0m = (resolve0View != VK_NULL_HANDLE) ? findViewLocked(*d, resolve0View) : nullptr;
                        const ViewMeta* dm  = (depthView != VK_NULL_HANDLE) ? findViewLocked(*d, depthView) : nullptr;
                        VkImage effImg = (r0m && r0m->image != VK_NULL_HANDLE)
                                             ? r0m->image
                                             : (c0m ? c0m->image : VK_NULL_HANDLE);
                        int32_t dynIdx = acquireSharedExtentLocked(
                            *d, extW, extH, rpm->sampleFragCap, 0u, 0u,
                            handleKey64(effImg), dm ? handleKey64(dm->image) : 0ULL);
                        if (dynIdx >= 0 && static_cast<uint32_t>(dynIdx) < kMaxSharedExtents) {
                            eIdx = static_cast<uint32_t>(dynIdx);
                        }
                    }
                }

                const uint64_t eBit = (1ULL << eIdx);
                extView = d->sharedExtents[eIdx].view;

                if (!extentMatchesScene) d->rejExtent++;

                if (cbm && cbm->isPrimary && cbm->recording && cbm->eligibleSubmit &&
                    d->vrsCapable && !d->applicationVrs && extentMatchesScene &&
                    (!cbm->hasBoundGraphicsPipe || cbm->boundPipePatched)) {
                    d->lastSceneW = extW;
                    d->lastSceneH = extH;
                    d->candidateInstances++;
                    bool activeInject = d->cfg.enabled &&
                                        (d->cfg.mode == SF_FLAT_MODE_NEUTRAL ||
                                         d->cfg.mode == SF_FLAT_MODE_FIXED ||
                                         d->cfg.mode == SF_FLAT_MODE_THEATER_VRS);
                    if (activeInject) {
                        cbm->sharedExtentMask |= eBit;
                        needDynSetFsr = (!cbm->hasBoundGraphicsPipe || cbm->boundHasDynamicFsr);
                        if (gGate.vrSceneMode) {
                            d->selectedInstances++;
                        } else {
                            const ViewMeta* c0m = (color0View != VK_NULL_HANDLE) ? findViewLocked(*d, color0View) : nullptr;
                            const ViewMeta* r0m = (resolve0View != VK_NULL_HANDLE) ? findViewLocked(*d, resolve0View) : nullptr;
                            const ViewMeta* dm  = (depthView != VK_NULL_HANDLE) ? findViewLocked(*d, depthView) : nullptr;
                            VkImage effImg = (r0m && r0m->image != VK_NULL_HANDLE)
                                                 ? r0m->image
                                                 : (c0m ? c0m->image : VK_NULL_HANDLE);
                            const uint64_t outHk = handleKey64(effImg);
                            const uint64_t colHk = c0m ? handleKey64(c0m->image) : 0ULL;
                            const uint64_t depHk = dm ? handleKey64(dm->image) : 0ULL;

                            FlatRecordedUse u{};
                            u.extIdx = static_cast<int16_t>(eIdx);
                            u.activeCfg = 1u;
                            u.isHdrOrMrt = (rpm->colorAttCount >= 2u || rpm->isHdrColor0) ? 1u : 0u;
                            u.isDisplaySdr = (rpm->colorAttCount == 1u && isDisplaySdrColorFormat(rpm->color0Format)) ? 1u : 0u;
                            u.depthCleared = rpm->depthCleared ? 1u : 0u;
                            u.isOutputImg = ((c0m && c0m->isSwapchain) || (r0m && r0m->isSwapchain) ||
                                             isSwapchainImageKeyLocked(*d, outHk) ||
                                             isPresentSrcImgKeyLocked(*d, outHk) ||
                                             isPresentSrcImgKeyLocked(*d, colHk))
                                                ? 1u : 0u;
                            u.rawColorKey = colHk;
                            u.colorKey = outHk;
                            u.depthKey = depHk;
                            cbm->openPassW = extW;
                            cbm->openPassH = extH;
                            cbm->openFlatUse = u;
                            cbm->inFlatPass = true;
                        }
                        strncpy(d->statusReason, "active", sizeof(d->statusReason) - 1);
                    } else {
                        cbm->neutralExtentMask |= eBit;
                        if (d->cfg.enabled && d->cfg.mode == SF_FLAT_MODE_OBSERVE) {
                            strncpy(d->statusReason, "observing", sizeof(d->statusReason) - 1);
                        } else {
                            strncpy(d->statusReason, "disabled", sizeof(d->statusReason) - 1);
                        }
                    }
                } else if (cbm) {
                    cbm->neutralExtentMask |= eBit;
                }
            } else if (rpm && rpm->patched && fbm && fbm->patched && fbm->fallbackView != VK_NULL_HANDLE) {
                fbPatched = true;
                isImageless = fbm->isImageless;
                origAttCount = rpm->origAttCount;
                extView = fbm->fallbackView;
                fallbackImg = fbm->fallbackImg;
                needFallbackClear = (fallbackImg != VK_NULL_HANDLE);
                d->rejExtent++;
            } else if (rpm && !rpm->patched) {
                d->rejNoDepth++;
            }
        }
    }

    if (isRp2 ? (pfn2 == nullptr) : (pfn1 == nullptr)) return;
    if (!pRenderPassBegin || !fbPatched) {
        if (isRp2) pfn2(commandBuffer, pRenderPassBegin, pSubpassBeginInfo);
        else pfn1(commandBuffer, pRenderPassBegin, contents);
        return;
    }

    if (needFallbackClear && pfnBar && pfnClearCol) {
        VkImageMemoryBarrier toDst{};
        toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toDst.srcAccessMask = 0u;
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = fallbackImg;
        toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        pfnBar(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
               0u, 0u, nullptr, 0u, nullptr, 1u, &toDst);

        VkClearColorValue zeroCol{};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        pfnClearCol(commandBuffer, fallbackImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zeroCol, 1u, &rng);

        VkImageMemoryBarrier toFsr{};
        toFsr.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toFsr.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toFsr.dstAccessMask = VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT;
        toFsr.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toFsr.newLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        toFsr.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toFsr.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toFsr.image = fallbackImg;
        toFsr.subresourceRange = rng;
        pfnBar(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR |
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               0u, 0u, nullptr, 0u, nullptr, 1u, &toFsr);
    }

    if (needDynSetFsr && pfnSetFsr) {
        const VkExtent2D kOneByOne{1u, 1u};
        const VkFragmentShadingRateCombinerOpKHR kOps[2] = {
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR,
        };
        pfnSetFsr(commandBuffer, &kOneByOne, kOps);
    }

    VkRenderPassBeginInfo modRpbi = *pRenderPassBegin;
    VkClearValue modClears[16]{};
    if (origAttCount < 15u && pRenderPassBegin->clearValueCount <= origAttCount) {
        for (uint32_t i = 0u; i < pRenderPassBegin->clearValueCount && pRenderPassBegin->pClearValues != nullptr; ++i) {
            modClears[i] = pRenderPassBegin->pClearValues[i];
        }
        modRpbi.clearValueCount = origAttCount + 1u;
        modRpbi.pClearValues = modClears;
    }

    VkImageView modViews[16]{};
    VkRenderPassAttachmentBeginInfo modRpabi{};
    alignas(8) uint8_t prefixArena[1024];
    size_t arenaUsed = 0u;
    if (isImageless && extView != VK_NULL_HANDLE && origAttCount < 15u) {
        const VkRenderPassAttachmentBeginInfo* origRpabi = nullptr;
        const auto* cur = reinterpret_cast<const VkBaseInStructure*>(pRenderPassBegin->pNext);
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
                origRpabi = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(cur);
                break;
            }
            cur = cur->pNext;
        }
        if (origRpabi && origRpabi->attachmentCount == origAttCount && origRpabi->pAttachments != nullptr) {
            for (uint32_t i = 0u; i < origAttCount; ++i) modViews[i] = origRpabi->pAttachments[i];
            modViews[origAttCount] = extView;
            modRpabi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO;
            modRpabi.pNext = origRpabi->pNext;
            modRpabi.attachmentCount = origAttCount + 1u;
            modRpabi.pAttachments = modViews;
            const void* newHead = clonePNextPrefixToTarget(
                pRenderPassBegin->pNext, origRpabi, prefixArena, sizeof(prefixArena), arenaUsed, &modRpabi);
            if (newHead != nullptr) modRpbi.pNext = newHead;
        }
    }

    if (isRp2) pfn2(commandBuffer, &modRpbi, pSubpassBeginInfo);
    else pfn1(commandBuffer, &modRpbi, contents);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBeginRenderPass(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, VkSubpassContents contents
) {
    handleLegacyRenderPassBegin(commandBuffer, pRenderPassBegin, false, contents, nullptr);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdBeginRenderPass2(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, const VkSubpassBeginInfo* pSubpassBeginInfo
) {
    handleLegacyRenderPassBegin(commandBuffer, pRenderPassBegin, true, VK_SUBPASS_CONTENTS_INLINE, pSubpassBeginInfo);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdEndRenderPass(VkCommandBuffer commandBuffer) {
    PFN_vkCmdEndRenderPass pfnEnd = nullptr;
    PostPassDebugDraw dd{};
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (!d) return;
        pfnEnd = d->CmdEndRenderPass;
        if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
            finalizeOpenFlatPassLocked(*cbm);
            cbm->openPassW = 0u;
            cbm->openPassH = 0u;
        }
        claimPostPassDebugDrawLocked(*d, commandBuffer, dd);
    }
    if (!pfnEnd) return;
    pfnEnd(commandBuffer);
    emitPostPassDebugDraw(commandBuffer, dd);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdEndRenderPass2(
    VkCommandBuffer commandBuffer, const VkSubpassEndInfo* pSubpassEndInfo
) {
    PFN_vkCmdEndRenderPass2 pfnEnd2 = nullptr;
    PostPassDebugDraw dd{};
    {
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(commandBuffer);
        if (!d) return;
        pfnEnd2 = d->CmdEndRenderPass2;
        if (CmdBufMeta* cbm = findCmdBufLocked(*d, commandBuffer)) {
            finalizeOpenFlatPassLocked(*cbm);
            cbm->openPassW = 0u;
            cbm->openPassH = 0u;
        }
        claimPostPassDebugDrawLocked(*d, commandBuffer, dd);
    }
    if (!pfnEnd2) return;
    pfnEnd2(commandBuffer, pSubpassEndInfo);
    emitPostPassDebugDraw(commandBuffer, dd);
}

static void populateOneRateResource(
    DeviceSlot& d, int32_t resIdx, VkCommandBuffer cb, uint64_t submitMonoNs, uint64_t subSerial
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
        // Refresh staging on EVERY new submission serial (fixes stale gaze on reusable flags=0 D3D12 CBs!)
        if (!r.allocated || !r.inUse || r.lastSubmitSerial == subSerial || r.ownerCb != cb) return;
        r.lastSubmitSerial = subSerial;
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
    const uint32_t totalTiles = rateW * rateH;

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
            ubo.uGazeAndMode[2] = 3.0f;  // Dashed amber no-eye coarse-VRS (0% 1x1) indicator
            ubo.uBaseMinusEye[3] = 0.09f;
        }
        memcpy(mapped, &ubo, sizeof(ubo));
    }

    if (needVrsMap) {
        static constexpr uint8_t kCacheModeNoEyeCoarse = 250u;
        uint32_t effMaxFrag = (cfg.mode == SF_FLAT_MODE_THEATER_VRS && validGazePkt)
                                  ? ((pkt.maxFragmentSize >= 4u && cfg.maxFragment >= 4u) ? 4u : 2u)
                                  : (cfg.maxFragment >= 4u ? 4u : 2u);
        uint32_t cosFovBits = 0u, cosMidBits = 0u;
        if (validGazePkt) {
            memcpy(&cosFovBits, &pkt.cosFovea, sizeof(cosFovBits));
            memcpy(&cosMidBits, &pkt.cosMid, sizeof(cosMidBits));
            gazeAgeMs = (submitMonoNs > pkt.sampleMonoNs)
                            ? static_cast<float>(static_cast<double>(submitMonoNs - pkt.sampleMonoNs) * 1e-6)
                            : 0.0f;
        }
        CpuMapCacheKey ck{};
        ck.valid = true;
        ck.gazeSeq = validGazePkt ? pkt.sequence : 0ULL;
        ck.mode = (!cfg.enabled || cfg.mode == SF_FLAT_MODE_OFF || cfg.mode == SF_FLAT_MODE_OBSERVE)
                      ? static_cast<uint8_t>(SF_FLAT_MODE_NEUTRAL)
                  : (cfg.mode == SF_FLAT_MODE_THEATER_VRS && !validGazePkt)
                      ? kCacheModeNoEyeCoarse
                      : static_cast<uint8_t>(cfg.mode);
        ck.maxFrag = static_cast<uint8_t>(effMaxFrag);
        ck.allow4x4 = hwHas4x4 ? 1u : 0u;
        ck.enabled = cfg.enabled ? 1u : 0u;
        ck.renderW = renderW;
        ck.renderH = renderH;
        ck.cosFovBits = cosFovBits;
        ck.cosMidBits = cosMidBits;
        if (cfg.mode == SF_FLAT_MODE_THEATER_VRS && !validGazePkt) usedFallBack = true;

        bool cacheHit = false;
        if (totalTiles <= kCpuCacheMaxTiles) {
            LockGuard lk(gLock);
            if (cpuCacheKeyEquals(d.cpuCacheKeys[0], ck)) {
                memcpy(vrsDst, d.cpuTileCaches[0], totalTiles);
                stats = d.cpuCacheStats[0];
                cacheHit = true;
            }
        }

        if (!cacheHit) {
            if (!cfg.enabled || cfg.mode == SF_FLAT_MODE_OFF || cfg.mode == SF_FLAT_MODE_NEUTRAL ||
                cfg.mode == SF_FLAT_MODE_OBSERVE) {
                sfFlatVrsFillNeutral(vrsDst, totalTiles, &stats);
            } else if (cfg.mode == SF_FLAT_MODE_FIXED) {
                sfFlatVrsGenerateFixedCenterMap(vrsDst, renderW, renderH, 0.24f, 0.45f,
                                                cfg.maxFragment, hwHas4x4, &stats);
            } else if (cfg.mode == SF_FLAT_MODE_THEATER_VRS && validGazePkt) {
                sfFlatVrsGenerateAngularMap(
                    vrsDst, renderW, renderH,
                    pkt.eyeOrigin, pkt.gazeDirection,
                    pkt.screenOrigin, pkt.screenAxisU, pkt.screenAxisV,
                    pkt.cosFovea, pkt.cosMid, pkt.contentRect,
                    effMaxFrag, hwHas4x4, &stats);
            } else {
                sfFlatVrsFillCoarse(vrsDst, totalTiles, effMaxFrag, hwHas4x4, &stats);
            }
            if (totalTiles <= kCpuCacheMaxTiles) {
                LockGuard lk(gLock);
                memcpy(d.cpuTileCaches[0], vrsDst, totalTiles);
                d.cpuCacheStats[0] = stats;
                d.cpuCacheKeys[0] = ck;
            }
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
            strncpy(d.statusReason, "gaze_unavailable_coarse", sizeof(d.statusReason) - 1);
        }
    }
}

static ImageMeta* findImageMutByKeyLocked(DeviceSlot& d, uint64_t hk) {
    if (hk == 0ULL || hk == kTombstoneU64) return nullptr;
    const uint32_t mask = kMaxImages - 1u;
    uint32_t idx = hashHandle64(hk, mask);
    for (uint32_t step = 0u; step < kMaxImages; ++step) {
        ImageMeta& e = d.images[idx];
        if (e.hkey == hk) return &e;
        if (e.hkey == 0ULL) return nullptr;
        idx = (idx + 1u) & mask;
    }
    return nullptr;
}

static void mergeFlatUseIntoBatch(FlatRecordedUse* batch, uint32_t& ioCount, uint32_t cap, const FlatRecordedUse& src) {
    for (uint32_t i = 0u; i < ioCount && i < cap; ++i) {
        FlatRecordedUse& dst = batch[i];
        if (dst.extIdx == src.extIdx && dst.colorKey == src.colorKey && dst.depthKey == src.depthKey) {
            if (dst.ev.totalDraws == 0u && src.ev.firstDrawBypassQuad) {
                dst.ev.firstDrawBypassQuad = true;
            }
            dst.ev.totalDraws += src.ev.totalDraws;
            dst.ev.geoDraws   += src.ev.geoDraws;
            if (src.ev.vpW > 0u && src.ev.vpH > 0u && src.ev.vpWeight >= dst.ev.vpWeight) {
                dst.ev.vpX = src.ev.vpX;
                dst.ev.vpY = src.ev.vpY;
                dst.ev.vpW = src.ev.vpW;
                dst.ev.vpH = src.ev.vpH;
                dst.ev.vpWeight = src.ev.vpWeight;
            }
            dst.activeCfg    |= src.activeCfg;
            dst.isHdrOrMrt   |= src.isHdrOrMrt;
            dst.depthCleared |= src.depthCleared;
            dst.depthNoOp    &= src.depthNoOp;
            dst.isOutputImg  |= src.isOutputImg;
            return;
        }
    }
    if (ioCount < cap) batch[ioCount++] = src;
}

// Resolves Flat Theater pass roles, active sub-viewports, and `vFlip` at queue submission time across the
// full submitted CB batch (supporting secondary CBs, out-of-order D3D12 SUSPENDING/RESUMING chains, and
// shader-presented DXGI backbuffers without touching stereo VR Scene VRS!).
static void resolveSubmittedFlatBatchLocked(
    DeviceSlot& d, const FlatRecordedUse* batch, uint32_t batchCount,
    uint64_t& ioActiveMask, uint64_t& ioNeutralMask
) {
    if (batchCount == 0u) return;
    if (gGate.isTestProcess) {
        refreshEngineFlagsFromEnvLocked(false);
    }
    const bool liveActiveCfg = d.cfg.enabled &&
                               (d.cfg.mode == SF_FLAT_MODE_NEUTRAL ||
                                d.cfg.mode == SF_FLAT_MODE_FIXED ||
                                d.cfg.mode == SF_FLAT_MODE_THEATER_VRS);

    // Pass 1: Establish Z-prepass depth domains and HDR/MRT camera domains across the whole submission batch
    for (uint32_t i = 0u; i < batchCount; ++i) {
        const FlatRecordedUse& u = batch[i];
        if (u.extIdx < 0) {
            if (u.depthKey != 0ULL && (u.ev.geoDraws > 0u || u.depthCleared != 0u)) {
                addFlatKeyLocked(d.flatSceneDepthKeys, d.flatSceneDepthCount, 4u, u.depthKey);
                if (u.ev.vpW > 0u && u.ev.vpH > 0u) {
                    if (ImageMeta* dim = findImageMutByKeyLocked(d, u.depthKey)) {
                        dim->sceneVpX = u.ev.vpX; dim->sceneVpY = u.ev.vpY;
                        dim->sceneVpW = u.ev.vpW; dim->sceneVpH = u.ev.vpH;
                    }
                }
            }
            continue;
        }
        if (u.isHdrOrMrt != 0u && (u.ev.geoDraws > 0u || u.depthCleared != 0u)) {
            d.flatHdrSceneHold = 180u;
            d.sawHdrSceneThisFrame = true;
            addFlatKeyLocked(d.flatSceneDepthKeys, d.flatSceneDepthCount, 4u, u.depthKey);
            addFlatKeyLocked(d.flatSceneColorKeys, d.flatSceneColorCount, 8u, u.colorKey);
        }
    }

    // Pass 2: Pre-scan single-target SDR uses to establish forward SDR camera domains vs terminal composites
    bool isSceneSlot[64]{};
    for (uint32_t i = 0u; i < batchCount; ++i) {
        const FlatRecordedUse& u = batch[i];
        if (u.extIdx < 0 || static_cast<uint32_t>(u.extIdx) >= kMaxSharedExtents) continue;
        if (!liveActiveCfg || u.activeCfg == 0u) {
            isSceneSlot[i] = false;
            continue;
        }
        const bool effIsOutput =
            (u.isOutputImg != 0u) ||
            isSwapchainImageKeyLocked(d, u.colorKey) ||
            isPresentSrcImgKeyLocked(d, u.colorKey) ||
            isPresentSrcImgKeyLocked(d, u.rawColorKey);
        const bool onSceneDepth = hasFlatKeyLocked(d.flatSceneDepthKeys, d.flatSceneDepthCount, u.depthKey);
        const bool otherSceneCol = hasOtherFlatKeyLocked(d.flatSceneColorKeys, d.flatSceneColorCount, u.colorKey);
        const bool hasGeo = (u.ev.geoDraws > 0u) || (u.ev.totalDraws == 0u && onSceneDepth);

        if (u.isHdrOrMrt != 0u) {
            isSceneSlot[i] = hasGeo;
        } else if (u.isDisplaySdr != 0u) {
            if (onSceneDepth && hasGeo && !effIsOutput && !u.ev.firstDrawBypassQuad && u.depthNoOp == 0u) {
                // SDR pass sharing the established upstream HDR/MRT scene depth (e.g. Unity HDRP custom/refraction pass)
                isSceneSlot[i] = true;
                addFlatKeyLocked(d.flatSceneColorKeys, d.flatSceneColorCount, 8u, u.colorKey);
            } else if (d.flatHdrSceneHold > 0u ||
                       (effIsOutput && (otherSceneCol || d.hadOffscreenScenePrevFrame)) ||
                       (otherSceneCol && (u.ev.firstDrawBypassQuad || u.depthCleared == 0u)) ||
                       !hasGeo || u.depthNoOp != 0u) {
                // Terminal SDR composite / FinalBlit / Tonemap + 2D UI -> force 100% 1x1 neutral!
                isSceneSlot[i] = false;
                d.sawCompositeThisFrame = true;
                d.flatSkippedPresentSrc++;
            } else {
                // Primary SDR forward camera (Portal 2 D3D9 1x/MSAA, Unity Built-in Forward Direct, synthetic tests)
                isSceneSlot[i] = true;
                addFlatKeyLocked(d.flatSceneDepthKeys, d.flatSceneDepthCount, 4u, u.depthKey);
                addFlatKeyLocked(d.flatSceneColorKeys, d.flatSceneColorCount, 8u, u.colorKey);
            }
        } else {
            isSceneSlot[i] = hasGeo && (onSceneDepth || u.depthCleared != 0u);
            if (isSceneSlot[i]) {
                addFlatKeyLocked(d.flatSceneDepthKeys, d.flatSceneDepthCount, 4u, u.depthKey);
                addFlatKeyLocked(d.flatSceneColorKeys, d.flatSceneColorCount, 8u, u.colorKey);
            }
        }
    }

    // Pass 3: Configure `SharedExtentRate` (`subX/Y/W/H`, `vFlip`) and emit active vs neutral upload masks
    const bool havePresentSrcAny = hasAnyPresentSrcLocked(d);
    for (uint32_t i = 0u; i < batchCount; ++i) {
        const FlatRecordedUse& u = batch[i];
        if (u.extIdx < 0 || static_cast<uint32_t>(u.extIdx) >= kMaxSharedExtents) continue;
        const uint32_t eIdx = static_cast<uint32_t>(u.extIdx);
        SharedExtentRate& se = d.sharedExtents[eIdx];
        if (!se.allocated) continue;

        if (!isSceneSlot[i]) {
            ioNeutralMask |= (1ULL << eIdx);
            continue;
        }

        // Resolve active scene sub-viewport inside backing attachment `(se.renderW, se.renderH)`
        uint16_t subX = 0u, subY = 0u, subW = 0u, subH = 0u;
        ImageMeta* cim = findImageMutByKeyLocked(d, u.rawColorKey != 0ULL ? u.rawColorKey : u.colorKey);
        ImageMeta* dim = findImageMutByKeyLocked(d, u.depthKey);
        if (u.ev.vpW > 0u && u.ev.vpH > 0u &&
            uint32_t(u.ev.vpX) + uint32_t(u.ev.vpW) <= se.renderW &&
            uint32_t(u.ev.vpY) + uint32_t(u.ev.vpH) <= se.renderH) {
            subX = u.ev.vpX; subY = u.ev.vpY; subW = u.ev.vpW; subH = u.ev.vpH;
            if (cim) { cim->sceneVpX = subX; cim->sceneVpY = subY; cim->sceneVpW = subW; cim->sceneVpH = subH; }
            if (dim) { dim->sceneVpX = subX; dim->sceneVpY = subY; dim->sceneVpW = subW; dim->sceneVpH = subH; }
        } else if (cim && cim->sceneVpW > 0u && cim->sceneVpH > 0u &&
                   uint32_t(cim->sceneVpX) + uint32_t(cim->sceneVpW) <= se.renderW &&
                   uint32_t(cim->sceneVpY) + uint32_t(cim->sceneVpH) <= se.renderH) {
            subX = cim->sceneVpX; subY = cim->sceneVpY; subW = cim->sceneVpW; subH = cim->sceneVpH;
        } else if (dim && dim->sceneVpW > 0u && dim->sceneVpH > 0u &&
                   uint32_t(dim->sceneVpX) + uint32_t(dim->sceneVpW) <= se.renderW &&
                   uint32_t(dim->sceneVpY) + uint32_t(dim->sceneVpH) <= se.renderH) {
            subX = dim->sceneVpX; subY = dim->sceneVpY; subW = dim->sceneVpW; subH = dim->sceneVpH;
        } else {
            subW = static_cast<uint16_t>(se.renderW > 65535u ? 65535u : se.renderW);
            subH = static_cast<uint16_t>(se.renderH > 65535u ? 65535u : se.renderH);
        }
        se.subX = subX; se.subY = subY; se.subW = subW; se.subH = subH;
        d.lastActiveSubW = subW;
        d.lastActiveSubH = subH;

        const bool effIsOutput =
            (u.isOutputImg != 0u) ||
            isSwapchainImageKeyLocked(d, u.colorKey) ||
            isPresentSrcImgKeyLocked(d, u.colorKey) ||
            isPresentSrcImgKeyLocked(d, u.rawColorKey);
        uint8_t vFlip = 0u;
        if (gGate.forceVrsFlipY >= 0) {
            vFlip = (gGate.forceVrsFlipY != 0) ? 1u : 0u;
        } else if (hasYFlippedBlitSrcLocked(d, u.rawColorKey, u.colorKey)) {
            vFlip = 1u;
        } else if (gGate.isUnityEngine && !effIsOutput) {
            // Unity intermediate cameras (HDR/MRT RTHandles, or LDR offscreen RenderTextures composited downstream)
            // render bottom-up (`_ProjectionParams.x = -1`), whereas single-target direct SDR backbuffers render top-down!
            if (u.isHdrOrMrt != 0u || d.flatHdrSceneHold > 0u ||
                d.sawCompositeThisFrame || d.hadCompositePrevFrame ||
                d.hadOffscreenScenePrevFrame || havePresentSrcAny) {
                vFlip = 1u;
            }
        }
        se.vFlip = vFlip;
        d.lastVrVrsFlipY = (vFlip != 0u);
        if (vFlip != 0u) d.flatFlippedSelections++;
        else d.flatUnflippedSelections++;
        d.selectedInstances++;
        ioActiveMask |= (1ULL << eIdx);
    }
}

static void inspectAndPopulateSubmittedCb(
    DeviceSlot& d, VkCommandBuffer cb, uint64_t submitMonoNs, uint64_t subSerial,
    uint64_t& ioActiveMask, uint64_t& ioNeutralMask,
    FlatRecordedUse* flatBatch, uint32_t& ioFlatBatchCount, uint32_t flatBatchCap
) {
    int32_t idxs[kMaxCbExtents] = {-1, -1, -1, -1};
    {
        LockGuard lk(gLock);
        CmdBufMeta* cbm = findCmdBufLocked(d, cb);
        if (!cbm) return;
        cbm->submittedOnce = true;
        if (gGate.vrSceneMode) {
            ioActiveMask  |= cbm->sharedExtentMask;
            ioNeutralMask |= cbm->neutralExtentMask;
        } else {
            // Default EVERY bound extent on this CB (`sharedExtentMask`) into `ioNeutralMask` so any pass
            // exceeding `kMaxCbFlatUses` safely transitions out of `UNDEFINED` to `1x1` neutral (`maybeUploadSharedExtents`
            // applies `neutralMask &= ~activeMask`, so classified scene passes still win!).
            ioNeutralMask |= (cbm->neutralExtentMask | cbm->sharedExtentMask);
            if (flatBatch != nullptr) {
                for (uint32_t i = 0u; i < cbm->flatUseCount && i < kMaxCbFlatUses; ++i) {
                    mergeFlatUseIntoBatch(flatBatch, ioFlatBatchCount, flatBatchCap, cbm->flatUses[i]);
                }
            }
        }
        for (uint32_t s = 0; s < kMaxCbExtents; ++s) idxs[s] = cbm->boundResIdx[s];
    }
    for (uint32_t s = 0; s < kMaxCbExtents; ++s) {
        if (idxs[s] >= 0) populateOneRateResource(d, idxs[s], cb, submitMonoNs, subSerial);
    }
}

// Uploads dirty `SharedExtentRate` images at queue-submission boundaries (strictly outside any suspended render pass!).
static void maybeUploadSharedExtents(
    DeviceSlot& d, VkQueue queue, uint64_t activeMask, uint64_t neutralMask, uint64_t submitMonoNs
) {
    neutralMask &= ~activeMask;
    const uint64_t combinedMask = activeMask | neutralMask;
    if (combinedMask == 0ULL || queue == VK_NULL_HANDLE) return;

    struct DirtyExt {
        uint32_t       eIdx = 0u;
        VkImage        image = VK_NULL_HANDLE;
        bool           wasInit = false;
        bool           forceNeutral = false;
        uint32_t       renderW = 0u, renderH = 0u, rateW = 0u, rateH = 0u;
        uint16_t       subX = 0u, subY = 0u, subW = 0u, subH = 0u;
        VkDeviceSize   bufOffset = 0u;
        CpuMapCacheKey key{};
    };

    SfFlatConfig cfg{};
    bool hwHas4x4 = false;
    bool isVrMode = false;
    int32_t vrEyeTrackMode = 0, vrRoiLowPx = 616;
    float vrSynthX = 0.0f, vrSynthY = 0.0f;
    bool vrIsSgsr2 = false;
    const SfVrSharedGazeState* vrSh = nullptr;
    char brokerPath[448] = {};
    uint32_t swapW = 0u, swapH = 0u;
    uint64_t scGen = 0ULL;
    const SfTheaterGazePacket* gazeShm = nullptr;
    uint64_t nonce = 0ULL;
    uint32_t appid = 0u;
    {
        LockGuard lk(gLock);
        if (d.uploadPool == VK_NULL_HANDLE) return;
        cfg = d.cfg;
        hwHas4x4 = d.hwHas4x4;
        isVrMode = gGate.vrSceneMode;
        if (isVrMode) {
            vrEyeTrackMode = d.vrEyeTrackMode;
            vrRoiLowPx = d.vrRoiLowPx;
            vrSynthX = d.vrSynthGazeX;
            vrSynthY = d.vrSynthGazeY;
            vrIsSgsr2 = d.vrIsSgsr2;
            vrSh = resolveVrSharedGazeLocked();
            memcpy(brokerPath, gGate.brokerPath, sizeof(brokerPath));
        }
        swapW = d.swapchainW;
        swapH = d.swapchainH;
        scGen = d.swapchainGen;
        gazeShm = gGate.gazeShm;
        nonce = gGate.nonce;
        appid = gGate.appid;
    }

    VrSceneGazeSnapshot vrSnap{};
    SfTheaterGazePacket pkt{};
    bool validGazePkt = false;
    uint32_t effMaxFrag = (cfg.maxFragment >= 4u) ? 4u : 2u;
    uint32_t cosFovBits = 0u, cosMidBits = 0u;
    float gazeAgeMs = 0.0f;
    bool usedFallBack = false;

    if (isVrMode) {
        if (activeMask != 0ULL && cfg.enabled) {
            readVrSceneGazeSnapshotUnlocked(
                vrSh, brokerPath, vrEyeTrackMode, vrSynthX, vrSynthY, vrRoiLowPx, vrIsSgsr2, submitMonoNs, vrSnap);
            memcpy(&cosFovBits, &vrSnap.foveaFrac, sizeof(cosFovBits));
            memcpy(&cosMidBits, &vrSnap.midFrac, sizeof(cosMidBits));
            gazeAgeMs = vrSnap.gazeAgeMs;
            usedFallBack = vrSnap.forceNeutral;
            validGazePkt = !vrSnap.forceNeutral;
        }
    } else {
        uint32_t valW = swapW, valH = swapH;
        if (valW == 0u || valH == 0u) {
            LockGuard lk(gLock);
            for (uint32_t e = 0; e < kMaxSharedExtents; ++e) {
                if ((activeMask & (1ULL << e)) != 0ULL && d.sharedExtents[e].allocated) {
                    valW = d.sharedExtents[e].renderW;
                    valH = d.sharedExtents[e].renderH;
                    break;
                }
            }
        }
        validGazePkt = (activeMask != 0ULL &&
                        cfg.mode == SF_FLAT_MODE_THEATER_VRS && cfg.eyetrack && gazeShm &&
                        sfReadTheaterGazePacket(gazeShm, pkt) &&
                        sfValidateTheaterGazePacket(pkt, nonce, appid, valW, valH, scGen, submitMonoNs));
        effMaxFrag = (cfg.mode == SF_FLAT_MODE_THEATER_VRS && validGazePkt)
                         ? ((pkt.maxFragmentSize >= 4u && cfg.maxFragment >= 4u) ? 4u : 2u)
                         : (cfg.maxFragment >= 4u ? 4u : 2u);
        if (validGazePkt) {
            memcpy(&cosFovBits, &pkt.cosFovea, sizeof(cosFovBits));
            memcpy(&cosMidBits, &pkt.cosMid, sizeof(cosMidBits));
            gazeAgeMs = (submitMonoNs > pkt.sampleMonoNs)
                            ? static_cast<float>(static_cast<double>(submitMonoNs - pkt.sampleMonoNs) * 1e-6)
                            : 0.0f;
        }
        usedFallBack = (activeMask != 0ULL && cfg.mode == SF_FLAT_MODE_THEATER_VRS && !validGazePkt);
    }

    DirtyExt dirty[kMaxSharedExtents]{};
    uint32_t dirtyCount = 0u;
    uint32_t activeDirtyCount = 0u;
    VkDeviceSize totalBytes = 0u;
    VkCommandBuffer upCb = VK_NULL_HANDLE;
    VkFence upFence = VK_NULL_HANDLE;
    VkBuffer upBuf = VK_NULL_HANDLE;
    VkDeviceMemory upMem = VK_NULL_HANDLE;
    VkDeviceSize upCap = 0u;
    uint8_t* upMapped = nullptr;
    uint8_t* upScratch = nullptr;
    bool upCoherent = true;
    int32_t uSlot = -1;
    uint64_t dirtyExtentBits = 0ULL;
    VkDevice waitDev = VK_NULL_HANDLE;
    VkFence waitFenceOffLock = VK_NULL_HANDLE;
    PFN_vkWaitForFences pfnWaitFence = nullptr;
    PFN_vkBeginCommandBuffer pfnBegin = nullptr;
    PFN_vkEndCommandBuffer pfnEnd = nullptr;
    PFN_vkCmdPipelineBarrier pfnBar = nullptr;
    PFN_vkCmdCopyBufferToImage pfnCopy = nullptr;
    PFN_vkQueueSubmit pfnSubmit = nullptr;
    PFN_vkFlushMappedMemoryRanges pfnFlush = nullptr;

    SfVrSharedGazeMetaSnapshot vrMeta{};
    bool haveVrMeta = false;
    if (isVrMode && vrSh != nullptr) {
        haveVrMeta = sfReadVrSharedGazeMeta(vrSh, vrMeta);
    }

    {
        LockGuard lk(gLock);
        if (gGate.isTestProcess) {
            refreshEngineFlagsFromEnvLocked(false);
        }
        for (uint32_t e = 0; e < kMaxSharedExtents; ++e) {
            if ((combinedMask & (1ULL << e)) == 0ULL) continue;
            SharedExtentRate& se = d.sharedExtents[e];
            if (!se.allocated) continue;
            se.lastUsedSerial = d.submitSerial;

            const bool isNeutralOnly = ((activeMask & (1ULL << e)) == 0ULL);
            CpuMapCacheKey ck{};
            ck.valid = true;
            ck.eyeSlot = se.eyeSlot;
            if (isNeutralOnly) {
                ck.gazeSeq = 0ULL;
                ck.mode = static_cast<uint8_t>(SF_FLAT_MODE_NEUTRAL);
                ck.maxFrag = 1u;
                ck.allow4x4 = 0u;
                ck.enabled = 0u;
                ck.renderW = se.renderW;
                ck.renderH = se.renderH;
            } else {
                static constexpr uint8_t kCacheModeNoEyeCoarse = 250u;
                static constexpr uint8_t kCacheModeVrScene     = 251u;
                const uint32_t extEffMaxFrag =
                    (effMaxFrag > se.sampleFragCap) ? static_cast<uint32_t>(se.sampleFragCap) : effMaxFrag;
                const bool extAllow4x4 = hwHas4x4 && (se.sampleFragCap >= 4u);
                if (isVrMode) {
                    bool extFlipY = false;
                    if (gGate.forceVrsFlipY >= 0) {
                        extFlipY = (gGate.forceVrsFlipY != 0);
                    } else {
                        const bool submitBottomUp =
                            haveVrMeta && (vrMeta.flags & SF_VR_SHARED_GAZE_FLAG_SUBMIT_BOTTOM_UP) != 0u;
                        const uint64_t colH = handleKey64(se.lastColorImg);
                        const uint64_t resH = handleKey64(se.lastResolveImg);
                        const bool directToSubmit =
                            (se.directSubmit != 0u) ||
                            (haveVrMeta && (sfIsImgInVrSubmitRing(vrMeta, colH) || sfIsImgInVrSubmitRing(vrMeta, resH)));
                        if (directToSubmit) {
                            extFlipY = false;
                        } else if (hasYFlippedBlitSrcLocked(d, colH, resH)) {
                            extFlipY = true;
                        } else if (gGate.isUnityEngine) {
                            // Unity D3D11/Vulkan renders offscreen XR `RenderTexture`s (`_ProjectionParams.x = -1`,
                            // row 0 = bottom) and flips Y during its fullscreen post-process / FinalBlit into the
                            // top-down XR swapchain. Flip iff the submitted swapchain itself is top-down!
                            extFlipY = !submitBottomUp;
                        }
                    }
                    ck.vFlip = extFlipY ? 1u : 0u;
                    d.lastVrVrsFlipY = extFlipY;
                    ck.gazeSeq = validGazePkt ? vrSnap.cacheHash : 0ULL;
                    ck.mode = (!cfg.enabled || !validGazePkt)
                                  ? static_cast<uint8_t>(SF_FLAT_MODE_NEUTRAL)
                                  : kCacheModeVrScene;
                } else {
                    ck.vFlip = se.vFlip;
                    ck.subX = se.subX;
                    ck.subY = se.subY;
                    ck.subW = se.subW;
                    ck.subH = se.subH;
                    ck.gazeSeq = validGazePkt ? pkt.sequence : 0ULL;
                    ck.mode = (!cfg.enabled || cfg.mode == SF_FLAT_MODE_OFF || cfg.mode == SF_FLAT_MODE_OBSERVE)
                                  ? static_cast<uint8_t>(SF_FLAT_MODE_NEUTRAL)
                              : (cfg.mode == SF_FLAT_MODE_THEATER_VRS && !validGazePkt)
                                  ? kCacheModeNoEyeCoarse
                                  : static_cast<uint8_t>(cfg.mode);
                }
                ck.maxFrag = static_cast<uint8_t>(extEffMaxFrag);
                ck.allow4x4 = extAllow4x4 ? 1u : 0u;
                ck.enabled = cfg.enabled ? 1u : 0u;
                ck.renderW = se.renderW;
                ck.renderH = se.renderH;
                ck.cosFovBits = cosFovBits;
                ck.cosMidBits = cosMidBits;
            }

            if (se.layoutInitialized && cpuCacheKeyEquals(se.uploadedKey, ck)) {
                continue;  // Exact rate map already resident on GPU for this extent!
            }

            DirtyExt& de = dirty[dirtyCount++];
            dirtyExtentBits |= (1ULL << e);
            if (!isNeutralOnly) ++activeDirtyCount;
            de.eIdx = e;
            de.image = se.image;
            de.wasInit = se.layoutInitialized;
            de.forceNeutral = isNeutralOnly;
            de.renderW = se.renderW;
            de.renderH = se.renderH;
            de.rateW = se.rateW;
            de.rateH = se.rateH;
            de.subX = se.subX;
            de.subY = se.subY;
            de.subW = se.subW;
            de.subH = se.subH;
            de.bufOffset = totalBytes;
            de.key = ck;
            VkDeviceSize tileBytes = static_cast<VkDeviceSize>(se.rateW) * static_cast<VkDeviceSize>(se.rateH);
            totalBytes += (tileBytes + 63u) & ~VkDeviceSize(63u);
        }
        if (usedFallBack && cfg.enabled && cfg.mode == SF_FLAT_MODE_THEATER_VRS) {
            strncpy(d.statusReason, isVrMode ? "gaze_force_neutral_1x1" : "gaze_unavailable_coarse", sizeof(d.statusReason) - 1);
            d.lastGazeAgeMs = 0.0f;
        }
        if (dirtyCount == 0u) return;

        // Harvest completed upload ring fences
        for (uint32_t ui = 0; ui < kNumUploadSlots; ++ui) {
            UploadRingSlot& us = d.uploadSlots[ui];
            if (us.inFlight && !us.reserved && us.fence != VK_NULL_HANDLE &&
                d.GetFenceStatus(d.device, us.fence) == VK_SUCCESS) {
                d.ResetFences(d.device, 1u, &us.fence);
                us.inFlight = false;
            }
        }
        for (uint32_t i = 0; i < kNumUploadSlots; ++i) {
            uint32_t cand = (d.nextUploadSlot + i) & (kNumUploadSlots - 1u);
            if (!d.uploadSlots[cand].inFlight && !d.uploadSlots[cand].reserved) {
                uSlot = static_cast<int32_t>(cand);
                d.uploadSlots[cand].reserved = true;
                d.nextUploadSlot = cand + 1u;
                break;
            }
        }
        if (uSlot < 0) {
            // All 16 upload slots busy -> reserve oldest unreserved in-flight slot and wait OFF-LOCK!
            for (uint32_t i = 0; i < kNumUploadSlots; ++i) {
                uint32_t cand = (d.nextUploadSlot + i) & (kNumUploadSlots - 1u);
                if (!d.uploadSlots[cand].reserved && d.uploadSlots[cand].fence != VK_NULL_HANDLE && d.WaitForFences) {
                    uSlot = static_cast<int32_t>(cand);
                    d.uploadSlots[cand].reserved = true;
                    d.nextUploadSlot = cand + 1u;
                    waitDev = d.device;
                    waitFenceOffLock = d.uploadSlots[cand].fence;
                    pfnWaitFence = d.WaitForFences;
                    break;
                }
            }
        }
        if (uSlot < 0) return;
        d.uploadingExtentMask |= dirtyExtentBits;
        if (waitFenceOffLock == VK_NULL_HANDLE) {
            UploadRingSlot& us = d.uploadSlots[uSlot];
            if (!ensureUploadSlotCapacityLocked(d, us, totalBytes)) {
                us.reserved = false;
                d.uploadingExtentMask &= ~dirtyExtentBits;
                return;
            }
            upCb = us.cb;
            upFence = us.fence;
            upBuf = us.buf;
            upMem = us.mem;
            upCap = us.capacity;
            upMapped = us.mapped;
            upScratch = us.cpuScratch;
            upCoherent = us.hostCoherent;
            pfnBegin = d.BeginCommandBuffer;
            pfnEnd = d.EndCommandBuffer;
            pfnBar = d.CmdPipelineBarrier;
            pfnCopy = d.CmdCopyBufferToImage;
            pfnSubmit = d.QueueSubmit;
            pfnFlush = d.FlushMappedMemoryRanges;
        }
    }

    if (waitFenceOffLock != VK_NULL_HANDLE) {
        VkResult wr = pfnWaitFence(waitDev, 1u, &waitFenceOffLock, VK_TRUE, 50000000ULL);
        LockGuard lk(gLock);
        UploadRingSlot& us = d.uploadSlots[uSlot];
        if (wr != VK_SUCCESS) {
            us.reserved = false;
            d.uploadingExtentMask &= ~dirtyExtentBits;
            return;
        }
        d.ResetFences(d.device, 1u, &waitFenceOffLock);
        us.inFlight = false;
        if (!ensureUploadSlotCapacityLocked(d, us, totalBytes)) {
            us.reserved = false;
            d.uploadingExtentMask &= ~dirtyExtentBits;
            return;
        }
        upCb = us.cb;
        upFence = us.fence;
        upBuf = us.buf;
        upMem = us.mem;
        upCap = us.capacity;
        upMapped = us.mapped;
        upScratch = us.cpuScratch;
        upCoherent = us.hostCoherent;
        pfnBegin = d.BeginCommandBuffer;
        pfnEnd = d.EndCommandBuffer;
        pfnBar = d.CmdPipelineBarrier;
        pfnCopy = d.CmdCopyBufferToImage;
        pfnSubmit = d.QueueSubmit;
        pfnFlush = d.FlushMappedMemoryRanges;
    }

    auto abortUploadSlot = [&]() {
        LockGuard lk(gLock);
        d.uploadSlots[uSlot].reserved = false;
        d.uploadingExtentMask &= ~dirtyExtentBits;
    };

    if (!upCb || !upFence || !upBuf || !upMapped || !pfnBegin || !pfnEnd || !pfnBar || !pfnCopy || !pfnSubmit) {
        abortUploadSlot();
        return;
    }

    uint64_t t0 = nowMonoNs();
    SfFlatVrsMapStats lastActiveStats{};
    for (uint32_t di = 0; di < dirtyCount; ++di) {
        const DirtyExt& de = dirty[di];
        uint8_t* dst = upMapped + de.bufOffset;
        const uint32_t totalTiles = de.rateW * de.rateH;
        if (de.forceNeutral) {
            SfFlatVrsMapStats nst{};
            sfFlatVrsFillNeutral(dst, totalTiles, &nst);
            continue;
        }
        SfFlatVrsMapStats st{};
        const uint32_t cacheWay = (de.key.eyeSlot ^ de.key.vFlip) & 1u;
        bool hit = false;
        if (totalTiles <= kCpuCacheMaxTiles) {
            LockGuard lk(gLock);
            if (cpuCacheKeyEquals(d.cpuCacheKeys[cacheWay], de.key)) {
                memcpy(dst, d.cpuTileCaches[cacheWay], totalTiles);
                st = d.cpuCacheStats[cacheWay];
                hit = true;
            }
        }
        if (!hit) {
            const uint32_t deMaxFrag = de.key.maxFrag;
            const bool deAllow4x4 = (de.key.allow4x4 != 0u);
            auto genInto = [&](uint8_t* targetBuf) {
                if (isVrMode) {
                    const float effV0 = (de.key.vFlip != 0u) ? (1.0f - vrSnap.v[0]) : vrSnap.v[0];
                    const float effV1 = (de.key.vFlip != 0u) ? (1.0f - vrSnap.v[1]) : vrSnap.v[1];
                    if (!cfg.enabled || !validGazePkt) {
                        sfFlatVrsFillNeutral(targetBuf, totalTiles, &st);
                    } else if (de.key.eyeSlot == SF_VR_VRS_EYE_SBS) {
                        sfVrSceneVrsGenerateSbsMap(
                            targetBuf, de.renderW, de.renderH,
                            vrSnap.u[0], effV0, vrSnap.u[1], effV1,
                            vrSnap.foveaFrac, vrSnap.midFrac, deMaxFrag, deAllow4x4, &st);
                    } else if (de.key.eyeSlot == SF_VR_VRS_EYE_UNION) {
                        sfVrSceneVrsGenerateStereoUnionMap(
                            targetBuf, de.renderW, de.renderH,
                            vrSnap.u[0], effV0, vrSnap.u[1], effV1,
                            vrSnap.foveaFrac, vrSnap.midFrac, deMaxFrag, deAllow4x4, &st);
                    } else {
                        const uint32_t ei = (de.key.eyeSlot == SF_VR_VRS_EYE_RIGHT) ? 1u : 0u;
                        const float effVEye = (ei == 1u) ? effV1 : effV0;
                        sfVrSceneVrsGenerateEyeMap(
                            targetBuf, de.renderW, de.renderH,
                            vrSnap.u[ei], effVEye,
                            vrSnap.foveaFrac, vrSnap.midFrac, deMaxFrag, deAllow4x4, &st);
                    }
                    return;
                }
                const float invRW = (de.renderW > 0u) ? (1.0f / static_cast<float>(de.renderW)) : 1.0f;
                const float invRH = (de.renderH > 0u) ? (1.0f / static_cast<float>(de.renderH)) : 1.0f;
                const float rU0 = (de.subW > 0u && de.subH > 0u) ? (static_cast<float>(de.subX) * invRW) : 0.0f;
                const float rV0 = (de.subW > 0u && de.subH > 0u) ? (static_cast<float>(de.subY) * invRH) : 0.0f;
                const float rU1 = (de.subW > 0u && de.subH > 0u) ? (static_cast<float>(de.subX + de.subW) * invRW) : 1.0f;
                const float rV1 = (de.subW > 0u && de.subH > 0u) ? (static_cast<float>(de.subY + de.subH) * invRH) : 1.0f;

                if (!cfg.enabled || cfg.mode == SF_FLAT_MODE_OFF || cfg.mode == SF_FLAT_MODE_NEUTRAL ||
                    cfg.mode == SF_FLAT_MODE_OBSERVE) {
                    sfFlatVrsFillNeutral(targetBuf, totalTiles, &st);
                } else if (cfg.mode == SF_FLAT_MODE_FIXED) {
                    const float fixedRect[4] = {rU0, rV0, rU1, rV1};
                    sfFlatVrsGenerateFixedCenterMap(targetBuf, de.renderW, de.renderH, 0.24f, 0.45f,
                                                    deMaxFrag, deAllow4x4, &st, fixedRect);
                } else if (cfg.mode == SF_FLAT_MODE_THEATER_VRS && validGazePkt) {
                    float cu0 = pkt.contentRect[0], cv0 = pkt.contentRect[1];
                    float cu1 = pkt.contentRect[2], cv1 = pkt.contentRect[3];
                    if (!(cu1 > cu0 + 1e-4f && cv1 > cv0 + 1e-4f)) {
                        cu0 = 0.0f; cv0 = 0.0f; cu1 = 1.0f; cv1 = 1.0f;
                    }
                    float effRect[4];
                    float effOrigin[3];
                    float effAxisV[3];
                    effRect[0] = rU0 + cu0 * (rU1 - rU0);
                    effRect[2] = rU0 + cu1 * (rU1 - rU0);
                    if (de.key.vFlip != 0u) {
                        effRect[1] = rV0 + (1.0f - cv1) * (rV1 - rV0);
                        effRect[3] = rV0 + (1.0f - cv0) * (rV1 - rV0);
                        effOrigin[0] = pkt.screenOrigin[0] + pkt.screenAxisV[0];
                        effOrigin[1] = pkt.screenOrigin[1] + pkt.screenAxisV[1];
                        effOrigin[2] = pkt.screenOrigin[2] + pkt.screenAxisV[2];
                        effAxisV[0]  = -pkt.screenAxisV[0];
                        effAxisV[1]  = -pkt.screenAxisV[1];
                        effAxisV[2]  = -pkt.screenAxisV[2];
                    } else {
                        effRect[1] = rV0 + cv0 * (rV1 - rV0);
                        effRect[3] = rV0 + cv1 * (rV1 - rV0);
                        effOrigin[0] = pkt.screenOrigin[0];
                        effOrigin[1] = pkt.screenOrigin[1];
                        effOrigin[2] = pkt.screenOrigin[2];
                        effAxisV[0]  = pkt.screenAxisV[0];
                        effAxisV[1]  = pkt.screenAxisV[1];
                        effAxisV[2]  = pkt.screenAxisV[2];
                    }
                    sfFlatVrsGenerateAngularMap(
                        targetBuf, de.renderW, de.renderH,
                        pkt.eyeOrigin, pkt.gazeDirection,
                        effOrigin, pkt.screenAxisU, effAxisV,
                        pkt.cosFovea, pkt.cosMid, effRect,
                        deMaxFrag, deAllow4x4, &st);
                } else {
                    sfFlatVrsFillCoarse(targetBuf, totalTiles, deMaxFrag, deAllow4x4, &st);
                }
                if (!isVrMode && de.subW > 0u && de.subH > 0u &&
                    (de.subW < de.renderW || de.subH < de.renderH)) {
                    const uint32_t subTilesW = (static_cast<uint32_t>(de.subW) + 7u) / 8u;
                    const uint32_t subTilesH = (static_cast<uint32_t>(de.subH) + 7u) / 8u;
                    const uint32_t subTotal  = subTilesW * subTilesH;
                    if (subTotal > 0u && subTotal < st.totalTiles) {
                        const uint32_t padTiles = st.totalTiles - subTotal;
                        if (st.tiles4x4 >= padTiles) st.tiles4x4 -= padTiles;
                        else if (st.tiles2x2 >= padTiles) st.tiles2x2 -= padTiles;
                        st.totalTiles = subTotal;
                    }
                }
            };
            // Generate completely OFF-LOCK into reserved WB L1 scratch, then publish to 2-way cache briefly
            if (totalTiles <= kCpuCacheMaxTiles && upScratch != nullptr) {
                genInto(upScratch);
                memcpy(dst, upScratch, totalTiles);
                LockGuard lk(gLock);
                memcpy(d.cpuTileCaches[cacheWay], upScratch, totalTiles);
                d.cpuCacheStats[cacheWay] = st;
                d.cpuCacheKeys[cacheWay] = de.key;
            } else {
                genInto(dst);
            }
        }
        lastActiveStats = st;
    }
    if (!upCoherent && pfnFlush) {
        VkMappedMemoryRange rng{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, upMem, 0u, upCap};
        pfnFlush(d.device, 1u, &rng);
    }
    uint64_t t1 = nowMonoNs();

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    if (pfnBegin(upCb, &bi) != VK_SUCCESS) { abortUploadSlot(); return; }

    VkMemoryBarrier hostToXfer{};
    hostToXfer.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    hostToXfer.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
    hostToXfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    VkImageMemoryBarrier toDst[kMaxSharedExtents]{};
    VkImageMemoryBarrier toFsr[kMaxSharedExtents]{};
    for (uint32_t di = 0; di < dirtyCount; ++di) {
        const DirtyExt& de = dirty[di];
        toDst[di].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toDst[di].srcAccessMask = de.wasInit
                                      ? (VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT)
                                      : 0u;
        toDst[di].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst[di].oldLayout = de.wasInit
                                  ? VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR
                                  : VK_IMAGE_LAYOUT_UNDEFINED;
        toDst[di].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst[di].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst[di].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst[di].image = de.image;
        toDst[di].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    pfnBar(upCb,
           VK_PIPELINE_STAGE_HOST_BIT |
           VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR |
           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT,
           0u, 1u, &hostToXfer, 0u, nullptr, dirtyCount, toDst);

    for (uint32_t di = 0; di < dirtyCount; ++di) {
        const DirtyExt& de = dirty[di];
        VkBufferImageCopy bic{};
        bic.bufferOffset = de.bufOffset;
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        bic.imageExtent = {de.rateW, de.rateH, 1u};
        pfnCopy(upCb, upBuf, de.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);

        toFsr[di].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toFsr[di].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toFsr[di].dstAccessMask = VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT;
        toFsr[di].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toFsr[di].newLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
        toFsr[di].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toFsr[di].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toFsr[di].image = de.image;
        toFsr[di].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    }
    pfnBar(upCb, VK_PIPELINE_STAGE_TRANSFER_BIT,
           VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR |
           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
           0u, 0u, nullptr, 0u, nullptr, dirtyCount, toFsr);

    if (pfnEnd(upCb) != VK_SUCCESS) { abortUploadSlot(); return; }

    VkSubmitInfo siUp{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0u, nullptr, nullptr, 1u, &upCb, 0u, nullptr};
    if (pfnSubmit(queue, 1u, &siUp, upFence) != VK_SUCCESS) { abortUploadSlot(); return; }

    LockGuard lk(gLock);
    d.uploadSlots[uSlot].inFlight = true;
    d.uploadSlots[uSlot].reserved = false;
    d.uploadingExtentMask &= ~dirtyExtentBits;
    for (uint32_t di = 0; di < dirtyCount; ++di) {
        SharedExtentRate& se = d.sharedExtents[dirty[di].eIdx];
        if (se.allocated) {
            se.layoutInitialized = true;
            se.uploadedKey = dirty[di].key;
        }
    }
    d.mapUploads += activeDirtyCount;
    if (usedFallBack) d.neutralFallbacks++;
    if (activeDirtyCount > 0u && lastActiveStats.totalTiles > 0u) {
        float invT = 1.0f / static_cast<float>(lastActiveStats.totalTiles);
        d.lastCov1x1 = static_cast<float>(lastActiveStats.tiles1x1) * invT;
        d.lastCov2x2 = static_cast<float>(lastActiveStats.tiles2x2) * invT;
        d.lastCov4x4 = static_cast<float>(lastActiveStats.tiles4x4) * invT;
        d.lastCpuMapUs = static_cast<float>(static_cast<double>(t1 - t0) * 1e-3);
        d.lastGazeAgeMs = gazeAgeMs;
    } else if (activeMask == 0ULL) {
        d.lastCov1x1 = 1.0f;
        d.lastCov2x2 = 0.0f;
        d.lastCov4x4 = 0.0f;
    }
    if (usedFallBack && cfg.mode == SF_FLAT_MODE_THEATER_VRS) {
        strncpy(d.statusReason, isVrMode ? "gaze_force_neutral_1x1" : "gaze_unavailable_coarse", sizeof(d.statusReason) - 1);
    }
}

static void maybeTickHeadlessVrTelemetry(DeviceSlot& d, uint64_t nowNs) {
    if (!gGate.vrSceneMode) return;
    const uint64_t prevNs = __atomic_load_n(&d.lastHeadlessTickNs, __ATOMIC_RELAXED);
    if (prevNs != 0ULL && nowNs > prevNs && (nowNs - prevNs) < 200000000ULL) return;

    bool isHeadlessVr = false;
    {
        LockGuard lk(gLock);
        if (gGate.vrSceneMode && d.lastSwapchain == VK_NULL_HANDLE) {
            if (d.lastHeadlessTickNs == 0ULL || nowNs >= d.lastHeadlessTickNs + 200000000ULL) {
                __atomic_store_n(&d.lastHeadlessTickNs, nowNs, __ATOMIC_RELAXED);
                isHeadlessVr = true;
            }
        }
    }
    if (isHeadlessVr) {
        pollLiveConfigIfNeeded(d, nowNs);
        maybePublishStatusUnlocked(d, nowNs);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence
) {
    PFN_vkQueueSubmit pfn = nullptr;
    DeviceSlot* dPtr = nullptr;
    uint64_t subSerial = 0ULL;
    bool hasVrsWork = false;
    bool wantTimerStart = false;
    bool isHeadlessVr = false;
    {
        LockGuard lk(gLock);
        dPtr = findDeviceLocked(queue);
        if (dPtr) {
            pfn = dPtr->QueueSubmit;
            subSerial = ++dPtr->submitSerial;
            hasVrsWork = (dPtr->highWaterResources > 0u);
            wantTimerStart = (!gGate.vrSceneMode && dPtr->samplingFrame);
            isHeadlessVr = (gGate.vrSceneMode && dPtr->lastSwapchain == VK_NULL_HANDLE);
            if (dPtr->lastSwapchain == VK_NULL_HANDLE) dPtr->drewDebugThisPresent = false;
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    uint64_t nowNs = 0ULL;
    int32_t batchTimerSlot = -1;
    if (dPtr && dPtr->allowedProcess && pSubmits && submitCount > 0u && (hasVrsWork || wantTimerStart)) {
        nowNs = nowMonoNs();
        uint64_t usedActiveMask = 0ULL, usedNeutralMask = 0ULL;
        FlatRecordedUse flatBatch[64]{};
        uint32_t flatBatchCount = 0u;
        uint32_t totalCbs = 0u;
        for (uint32_t s = 0; s < submitCount; ++s) {
            totalCbs += pSubmits[s].commandBufferCount;
            if (hasVrsWork) {
                for (uint32_t c = 0; c < pSubmits[s].commandBufferCount; ++c) {
                    inspectAndPopulateSubmittedCb(
                        *dPtr, pSubmits[s].pCommandBuffers[c], nowNs, subSerial,
                        usedActiveMask, usedNeutralMask, flatBatch, flatBatchCount, 64u);
                }
            }
        }
        if (flatBatchCount > 0u && !gGate.vrSceneMode) {
            LockGuard lk(gLock);
            resolveSubmittedFlatBatchLocked(*dPtr, flatBatch, flatBatchCount, usedActiveMask, usedNeutralMask);
        }
        if ((usedActiveMask | usedNeutralMask) != 0ULL) {
            maybeUploadSharedExtents(*dPtr, queue, usedActiveMask, usedNeutralMask, nowNs);
        }
        if (wantTimerStart && totalCbs > 0u) {
            batchTimerSlot = beginSampledBatchTimer(*dPtr, queue);
        }
    }
    VkResult res = pfn(queue, submitCount, pSubmits, fence);
    if (batchTimerSlot >= 0) {
        endSampledBatchTimer(*dPtr, queue, batchTimerSlot, res == VK_SUCCESS);
    }
    if (dPtr && dPtr->allowedProcess) {
        LockGuard lk(gLock);
        if (dPtr->lastSwapchain == VK_NULL_HANDLE && dPtr->sawHeadlessPresentXfer) {
            latchPresentBoundaryLocked(*dPtr);
        }
    }
    if (isHeadlessVr && (nowNs != 0ULL || (subSerial & 7ULL) == 1ULL)) {
        if (nowNs == 0ULL) nowNs = nowMonoNs();
        maybeTickHeadlessVrTelemetry(*dPtr, nowNs);
    }
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_QueueSubmit2(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits, VkFence fence
) {
    PFN_vkQueueSubmit2 pfn = nullptr;
    DeviceSlot* dPtr = nullptr;
    uint64_t subSerial = 0ULL;
    bool hasVrsWork = false;
    bool wantTimerStart = false;
    bool isHeadlessVr = false;
    {
        LockGuard lk(gLock);
        dPtr = findDeviceLocked(queue);
        if (dPtr) {
            pfn = dPtr->QueueSubmit2;
            subSerial = ++dPtr->submitSerial;
            hasVrsWork = (dPtr->highWaterResources > 0u);
            wantTimerStart = (!gGate.vrSceneMode && dPtr->samplingFrame);
            isHeadlessVr = (gGate.vrSceneMode && dPtr->lastSwapchain == VK_NULL_HANDLE);
            if (dPtr->lastSwapchain == VK_NULL_HANDLE) dPtr->drewDebugThisPresent = false;
        }
    }
    if (!pfn) return VK_ERROR_INITIALIZATION_FAILED;
    uint64_t nowNs = 0ULL;
    int32_t batchTimerSlot = -1;
    if (dPtr && dPtr->allowedProcess && pSubmits && submitCount > 0u && (hasVrsWork || wantTimerStart)) {
        nowNs = nowMonoNs();
        uint64_t usedActiveMask = 0ULL, usedNeutralMask = 0ULL;
        FlatRecordedUse flatBatch[64]{};
        uint32_t flatBatchCount = 0u;
        uint32_t totalCbs = 0u;
        for (uint32_t s = 0; s < submitCount; ++s) {
            totalCbs += pSubmits[s].commandBufferInfoCount;
            if (hasVrsWork) {
                for (uint32_t c = 0; c < pSubmits[s].commandBufferInfoCount; ++c) {
                    inspectAndPopulateSubmittedCb(
                        *dPtr, pSubmits[s].pCommandBufferInfos[c].commandBuffer, nowNs, subSerial,
                        usedActiveMask, usedNeutralMask, flatBatch, flatBatchCount, 64u);
                }
            }
        }
        if (flatBatchCount > 0u && !gGate.vrSceneMode) {
            LockGuard lk(gLock);
            resolveSubmittedFlatBatchLocked(*dPtr, flatBatch, flatBatchCount, usedActiveMask, usedNeutralMask);
        }
        if ((usedActiveMask | usedNeutralMask) != 0ULL) {
            maybeUploadSharedExtents(*dPtr, queue, usedActiveMask, usedNeutralMask, nowNs);
        }
        if (wantTimerStart && totalCbs > 0u) {
            batchTimerSlot = beginSampledBatchTimer(*dPtr, queue);
        }
    }
    VkResult res = pfn(queue, submitCount, pSubmits, fence);
    if (batchTimerSlot >= 0) {
        endSampledBatchTimer(*dPtr, queue, batchTimerSlot, res == VK_SUCCESS);
    }
    if (dPtr && dPtr->allowedProcess) {
        LockGuard lk(gLock);
        if (dPtr->lastSwapchain == VK_NULL_HANDLE && dPtr->sawHeadlessPresentXfer) {
            latchPresentBoundaryLocked(*dPtr);
        }
    }
    if (isHeadlessVr && (nowNs != 0ULL || (subSerial & 7ULL) == 1ULL)) {
        if (nowNs == 0ULL) nowNs = nowMonoNs();
        maybeTickHeadlessVrTelemetry(*dPtr, nowNs);
    }
    return res;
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
    const char* enSc = getenv("SF_VR_ENABLE_SCENE_VRS");
    const bool isSc = (enSc && strcmp(enSc, "1") == 0);
    strncpy(lp.layerName, isSc ? "VK_LAYER_SF_vr_scene_vrs" : "VK_LAYER_SF_vr_flat_vrs", sizeof(lp.layerName) - 1);
    strncpy(lp.description,
            isSc ? "Steam Frame Stereo VR Eye-Tracked Scene Variable Rate Shading Layer"
                 : "Steam Frame Theater Eye-Tracked Foveated Rendering Layer",
            sizeof(lp.description) - 1);
    lp.specVersion = VK_API_VERSION_1_3;
    lp.implementationVersion = 1u;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateInstanceExtensionProperties(
    const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* /*pProperties*/
) {
    if (pLayerName && (strcmp(pLayerName, "VK_LAYER_SF_vr_flat_vrs") == 0 ||
                       strcmp(pLayerName, "VK_LAYER_SF_vr_scene_vrs") == 0)) {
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
    if (pLayerName && (strcmp(pLayerName, "VK_LAYER_SF_vr_flat_vrs") == 0 ||
                       strcmp(pLayerName, "VK_LAYER_SF_vr_scene_vrs") == 0)) {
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

static inline bool isFlatOnlyCmdHook(const char* pName) {
    return strcmp(pName, "vkCmdSetViewport") == 0 ||
           strcmp(pName, "vkCmdSetViewportWithCount") == 0 ||
           strcmp(pName, "vkCmdSetViewportWithCountEXT") == 0 ||
           strcmp(pName, "vkCmdSetDepthTestEnable") == 0 ||
           strcmp(pName, "vkCmdSetDepthTestEnableEXT") == 0 ||
           strcmp(pName, "vkCmdSetDepthWriteEnable") == 0 ||
           strcmp(pName, "vkCmdSetDepthWriteEnableEXT") == 0 ||
           strcmp(pName, "vkCmdSetDepthCompareOp") == 0 ||
           strcmp(pName, "vkCmdSetDepthCompareOpEXT") == 0 ||
           strcmp(pName, "vkCmdDraw") == 0 ||
           strcmp(pName, "vkCmdDrawIndexed") == 0 ||
           strcmp(pName, "vkCmdDrawIndirect") == 0 ||
           strcmp(pName, "vkCmdDrawIndexedIndirect") == 0 ||
           strcmp(pName, "vkCmdDrawIndirectCount") == 0 ||
           strcmp(pName, "vkCmdDrawIndirectCountKHR") == 0 ||
           strcmp(pName, "vkCmdDrawIndexedIndirectCount") == 0 ||
           strcmp(pName, "vkCmdDrawIndexedIndirectCountKHR") == 0 ||
           strcmp(pName, "vkCmdDrawMultiEXT") == 0 ||
           strcmp(pName, "vkCmdDrawMultiIndexedEXT") == 0 ||
           strcmp(pName, "vkCmdExecuteCommands") == 0;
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
    // Bypass Flat-only per-draw/state hooks completely in Stereo VR Scene VRS and non-target processes (zero `gLock` contention!)
    if (device != VK_NULL_HANDLE && isFlatOnlyCmdHook(pName)) {
        PFN_vkGetDeviceProcAddr nextGdpa = nullptr;
        bool bypass = false;
        {
            LockGuard lk(gLock);
            DeviceSlot* d = findDeviceLocked(device);
            if (!d) return nullptr;
            if (gGate.vrSceneMode || !d->allowedProcess) {
                bypass = true;
                nextGdpa = d->gdpa;
            }
        }
        if (bypass) return nextGdpa ? nextGdpa(device, pName) : nullptr;
    }
    if (strcmp(pName, "vkDestroyDevice") == 0)           return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyDevice);
    if (strcmp(pName, "vkCreateRenderPass") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateRenderPass);
    if (strcmp(pName, "vkCreateRenderPass2") == 0 ||
        strcmp(pName, "vkCreateRenderPass2KHR") == 0)    return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateRenderPass2);
    if (strcmp(pName, "vkDestroyRenderPass") == 0)       return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyRenderPass);
    if (strcmp(pName, "vkCreateFramebuffer") == 0)       return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateFramebuffer);
    if (strcmp(pName, "vkDestroyFramebuffer") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyFramebuffer);
    if (strcmp(pName, "vkCreateGraphicsPipelines") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateGraphicsPipelines);
    if (strcmp(pName, "vkDestroyPipeline") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyPipeline);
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
    if (strcmp(pName, "vkCmdEndRenderPass") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdEndRenderPass);
    if (strcmp(pName, "vkCmdEndRenderPass2") == 0 ||
        strcmp(pName, "vkCmdEndRenderPass2KHR") == 0)    return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdEndRenderPass2);
    if (strcmp(pName, "vkCmdBindPipeline") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBindPipeline);
    if (strcmp(pName, "vkCmdSetViewport") == 0)          return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetViewport);
    if (strcmp(pName, "vkCmdSetViewportWithCount") == 0 ||
        strcmp(pName, "vkCmdSetViewportWithCountEXT") == 0) {
        if (device == VK_NULL_HANDLE) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetViewportWithCount);
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        return (d && d->CmdSetViewportWithCount) ? reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetViewportWithCount) : nullptr;
    }
    if (strcmp(pName, "vkCmdSetDepthTestEnable") == 0 ||
        strcmp(pName, "vkCmdSetDepthTestEnableEXT") == 0) {
        if (device == VK_NULL_HANDLE) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetDepthTestEnable);
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        return (d && d->CmdSetDepthTestEnable) ? reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetDepthTestEnable) : nullptr;
    }
    if (strcmp(pName, "vkCmdSetDepthWriteEnable") == 0 ||
        strcmp(pName, "vkCmdSetDepthWriteEnableEXT") == 0) {
        if (device == VK_NULL_HANDLE) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetDepthWriteEnable);
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        return (d && d->CmdSetDepthWriteEnable) ? reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetDepthWriteEnable) : nullptr;
    }
    if (strcmp(pName, "vkCmdSetDepthCompareOp") == 0 ||
        strcmp(pName, "vkCmdSetDepthCompareOpEXT") == 0) {
        if (device == VK_NULL_HANDLE) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetDepthCompareOp);
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        return (d && d->CmdSetDepthCompareOp) ? reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetDepthCompareOp) : nullptr;
    }
    if (strcmp(pName, "vkCmdDraw") == 0)                 return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDraw);
    if (strcmp(pName, "vkCmdDrawIndexed") == 0)          return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawIndexed);
    if (strcmp(pName, "vkCmdDrawIndirect") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawIndirect);
    if (strcmp(pName, "vkCmdDrawIndexedIndirect") == 0)  return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawIndexedIndirect);
    if (strcmp(pName, "vkCmdDrawIndirectCount") == 0 ||
        strcmp(pName, "vkCmdDrawIndirectCountKHR") == 0) {
        if (device == VK_NULL_HANDLE) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawIndirectCount);
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        return (d && d->CmdDrawIndirectCount) ? reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawIndirectCount) : nullptr;
    }
    if (strcmp(pName, "vkCmdDrawIndexedIndirectCount") == 0 ||
        strcmp(pName, "vkCmdDrawIndexedIndirectCountKHR") == 0) {
        if (device == VK_NULL_HANDLE) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawIndexedIndirectCount);
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        return (d && d->CmdDrawIndexedIndirectCount) ? reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawIndexedIndirectCount) : nullptr;
    }
    if (strcmp(pName, "vkCmdDrawMultiEXT") == 0) {
        if (device == VK_NULL_HANDLE) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawMultiEXT);
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        return (d && d->CmdDrawMultiEXT) ? reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawMultiEXT) : nullptr;
    }
    if (strcmp(pName, "vkCmdDrawMultiIndexedEXT") == 0) {
        if (device == VK_NULL_HANDLE) return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawMultiIndexedEXT);
        LockGuard lk(gLock);
        DeviceSlot* d = findDeviceLocked(device);
        return (d && d->CmdDrawMultiIndexedEXT) ? reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdDrawMultiIndexedEXT) : nullptr;
    }
    if (strcmp(pName, "vkCmdExecuteCommands") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdExecuteCommands);
    if (strcmp(pName, "vkCmdSetFragmentShadingRateKHR") == 0)
                                                         return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdSetFragmentShadingRateKHR);
    if (strcmp(pName, "vkCmdCopyImage") == 0)            return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdCopyImage);
    if (strcmp(pName, "vkCmdCopyImage2") == 0 ||
        strcmp(pName, "vkCmdCopyImage2KHR") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdCopyImage2);
    if (strcmp(pName, "vkCmdBlitImage") == 0)            return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBlitImage);
    if (strcmp(pName, "vkCmdBlitImage2") == 0 ||
        strcmp(pName, "vkCmdBlitImage2KHR") == 0)        return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdBlitImage2);
    if (strcmp(pName, "vkCmdResolveImage") == 0)         return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdResolveImage);
    if (strcmp(pName, "vkCmdResolveImage2") == 0 ||
        strcmp(pName, "vkCmdResolveImage2KHR") == 0)     return reinterpret_cast<PFN_vkVoidFunction>(&layer_CmdResolveImage2);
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
    if (instance != VK_NULL_HANDLE && isFlatOnlyCmdHook(pName)) {
        PFN_vkGetInstanceProcAddr nextGipa = nullptr;
        bool bypass = false;
        {
            LockGuard lk(gLock);
            ensureProcessGateLocked();
            if (gGate.vrSceneMode || !gGate.allowed) {
                bypass = true;
                InstanceSlot* s = findInstanceLocked(instance);
                if (s) nextGipa = s->gipa;
            }
        }
        if (bypass) return nextGipa ? nextGipa(instance, pName) : nullptr;
    }
    if (strcmp(pName, "vkCreateInstance") == 0)                      return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateInstance);
    if (strcmp(pName, "vkDestroyInstance") == 0)                     return reinterpret_cast<PFN_vkVoidFunction>(&layer_DestroyInstance);
    if (strcmp(pName, "vkCreateDevice") == 0)                        return reinterpret_cast<PFN_vkVoidFunction>(&layer_CreateDevice);
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0)    return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateInstanceLayerProperties);
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0)return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateInstanceExtensionProperties);
    if (strcmp(pName, "vkEnumerateDeviceLayerProperties") == 0)      return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateDeviceLayerProperties);
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0)  return reinterpret_cast<PFN_vkVoidFunction>(&layer_EnumerateDeviceExtensionProperties);
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)                   return reinterpret_cast<PFN_vkVoidFunction>(&sf_flat_GetDeviceProcAddr);

    if (strcmp(pName, "vkDestroyDevice") == 0 ||
        strcmp(pName, "vkCreateRenderPass") == 0 ||
        strcmp(pName, "vkCreateRenderPass2") == 0 ||
        strcmp(pName, "vkCreateRenderPass2KHR") == 0 ||
        strcmp(pName, "vkDestroyRenderPass") == 0 ||
        strcmp(pName, "vkCreateFramebuffer") == 0 ||
        strcmp(pName, "vkDestroyFramebuffer") == 0 ||
        strcmp(pName, "vkCreateGraphicsPipelines") == 0 ||
        strcmp(pName, "vkDestroyPipeline") == 0 ||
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
        strcmp(pName, "vkCmdEndRenderPass") == 0 ||
        strcmp(pName, "vkCmdEndRenderPass2") == 0 ||
        strcmp(pName, "vkCmdEndRenderPass2KHR") == 0 ||
        strcmp(pName, "vkCmdBindPipeline") == 0 ||
        strcmp(pName, "vkCmdSetViewport") == 0 ||
        strcmp(pName, "vkCmdSetViewportWithCount") == 0 ||
        strcmp(pName, "vkCmdSetViewportWithCountEXT") == 0 ||
        strcmp(pName, "vkCmdSetDepthTestEnable") == 0 ||
        strcmp(pName, "vkCmdSetDepthTestEnableEXT") == 0 ||
        strcmp(pName, "vkCmdSetDepthWriteEnable") == 0 ||
        strcmp(pName, "vkCmdSetDepthWriteEnableEXT") == 0 ||
        strcmp(pName, "vkCmdSetDepthCompareOp") == 0 ||
        strcmp(pName, "vkCmdSetDepthCompareOpEXT") == 0 ||
        strcmp(pName, "vkCmdDraw") == 0 ||
        strcmp(pName, "vkCmdDrawIndexed") == 0 ||
        strcmp(pName, "vkCmdDrawIndirect") == 0 ||
        strcmp(pName, "vkCmdDrawIndexedIndirect") == 0 ||
        strcmp(pName, "vkCmdDrawIndirectCount") == 0 ||
        strcmp(pName, "vkCmdDrawIndirectCountKHR") == 0 ||
        strcmp(pName, "vkCmdDrawIndexedIndirectCount") == 0 ||
        strcmp(pName, "vkCmdDrawIndexedIndirectCountKHR") == 0 ||
        strcmp(pName, "vkCmdDrawMultiEXT") == 0 ||
        strcmp(pName, "vkCmdDrawMultiIndexedEXT") == 0 ||
        strcmp(pName, "vkCmdExecuteCommands") == 0 ||
        strcmp(pName, "vkCmdSetFragmentShadingRateKHR") == 0 ||
        strcmp(pName, "vkCmdCopyImage") == 0 ||
        strcmp(pName, "vkCmdCopyImage2") == 0 ||
        strcmp(pName, "vkCmdCopyImage2KHR") == 0 ||
        strcmp(pName, "vkCmdBlitImage") == 0 ||
        strcmp(pName, "vkCmdBlitImage2") == 0 ||
        strcmp(pName, "vkCmdBlitImage2KHR") == 0 ||
        strcmp(pName, "vkCmdResolveImage") == 0 ||
        strcmp(pName, "vkCmdResolveImage2") == 0 ||
        strcmp(pName, "vkCmdResolveImage2KHR") == 0 ||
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
