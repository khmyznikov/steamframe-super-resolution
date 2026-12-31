/* Steam Frame Phase 4: Compositor-Fused Calm SGSR v1 + Ridge FXAA Layer (libVkLayer_SF_vr_compositor.so)
 *
 * Surgical implicit Vulkan layer targeting SteamVR's vrcompositor (DrawSceneFoveated):
 *   - Inactive (zero-hook passthrough) for every process except `vrcompositor` (or SF_VR_COMP_FORCE=1 in tests)
 *   - Identifies Valve's `shaders/vulkan/fsharp_vr_ps.spv` deterministically (64-bit FNV-1a + exact SPIR-V ABI check)
 *   - Builds pre-specialized Calm SGSR v1 + Texel-Snapped Ridge FXAA pipelines alongside Valve's stock VkPipeline
 *   - Hot-switches live via `compfuse=0|1`, `fxaa=0|1`, `hud=0|1`, `sharpness=...` in live.ini inside vkCmdBindPipeline
 *     with ZERO filesystem edits to /opt/steamvr and instant zero-restart A/B toggling!
 *   - Freestanding C++17 (-fno-exceptions -fno-rtti -nostdlib++, NEEDED: libc.so.6, libm.so.6 only)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include "../core/compositor_lease.h"
#include "fsharp_vr_calm_spv.h"
#include "fsharp_vr_crisp_spv.h"
#include "fsharp_2d_calm_spv.h"
#include "fsharp_2d_crisp_spv.h"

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

static constexpr size_t   kValveFsharpVrPsBytes            = 13236u;
static constexpr uint64_t kValveFsharpVrPsFnv1a            = 0x7ca37477b97e6d47ull;
static constexpr size_t   kValveFsharp2dPsBytes            = 13972u;
static constexpr uint64_t kValveFsharp2dPsFnv1a            = 0x12a9832209bedbc7ull;
static constexpr size_t   kValveFsharp2dGammaPsBytes       = 14652u;
static constexpr uint64_t kValveFsharp2dGammaPsFnv1a       = 0x11abfc66ada81b4aull;
static constexpr size_t   kValveFsharp2dDrPsBytes          = 14484u;
static constexpr uint64_t kValveFsharp2dDrPsFnv1a          = 0x9e5e2718eecd05f9ull;
static constexpr size_t   kValveFsharp2dDrGammaPsBytes     = 15164u;
static constexpr uint64_t kValveFsharp2dDrGammaPsFnv1a     = 0x7be940b560455217ull;

static constexpr const char* kDefaultLeaseBin              = "/home/steamos/.local/share/Steam/logs/sf-vr-openxr/compositor_lease.bin";
static constexpr const char* kDefaultTheaterLeaseBin       = "/home/steamos/.local/share/Steam/logs/sf-vr-openxr/theater_compositor_lease.bin";
static constexpr const char* kDefaultStatusJson            = "/home/steamos/.local/share/Steam/logs/sf-vr-openxr/compositor_status.json";

enum ShaderFamily : uint8_t {
    FAMILY_NONE        = 0u,
    FAMILY_VR_3D       = 1u, // fsharp_vr_ps.spv (DrawSceneFoveated)
    FAMILY_2D_REG      = 2u, // fsharp_2d_ps.spv
    FAMILY_2D_GAMMA    = 3u, // fsharp_2d_gamma_ps.spv
    FAMILY_2D_DR       = 4u, // fsharp_2d_drawregion_ps.spv
    FAMILY_2D_DR_GAMMA = 5u, // fsharp_2d_drawregion_gamma_ps.spv
};

static inline bool isTheater2dFamily(uint8_t fam) {
    return fam >= FAMILY_2D_REG && fam <= FAMILY_2D_DR_GAMMA;
}

static uint64_t fnv1a64(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 0x100000001b3ull;
    }
    return h;
}

// Exact-hash allowlist by default; structural SPIR-V fallback requires explicit SF_VR_COMP_ALLOW_HEURISTIC=1.
static bool matchesFsharpVrPsAbi(const uint32_t* code, size_t byteSize) {
    if (!code || byteSize < 40u || (byteSize & 3u) != 0u) return false;
    if (byteSize == kValveFsharpVrPsBytes && fnv1a64(code, byteSize) == kValveFsharpVrPsFnv1a) {
        return true;
    }
    const char* allowHeur = getenv("SF_VR_COMP_ALLOW_HEURISTIC");
    if (!allowHeur || strcmp(allowHeur, "1") != 0) {
        return false;
    }
    const size_t wordCount = byteSize >> 2;
    if (code[0] != 0x07230203u) return false; // SPIR-V magic

    bool hasPsMain5Iface = false;
    bool hasBind4 = false, hasBind5 = false, hasBind6 = false, hasBind9 = false, hasBind25 = false;
    bool hasMem2Off80 = false, hasMem3Off96 = false, hasMem6Off192 = false;

    size_t i = 5u;
    while (i < wordCount) {
        uint32_t w0 = code[i];
        uint16_t wc = static_cast<uint16_t>(w0 >> 16);
        uint16_t op = static_cast<uint16_t>(w0 & 0xffffu);
        if (wc == 0u || i + wc > wordCount) break;

        if (op == 15u /* OpEntryPoint */ && wc >= 6u && code[i + 1] == 4u /* Fragment */) {
            const char* name = reinterpret_cast<const char*>(&code[i + 3]);
            size_t maxChars = (wc - 3u) * 4u;
            size_t len = 0u;
            while (len < maxChars && name[len] != '\0') ++len;
            if (len == 7u && memcmp(name, "PS_main", 7u) == 0) {
                size_t nameWords = (len + 1u + 3u) >> 2;
                size_t ifaceCount = wc - 3u - nameWords;
                if (ifaceCount == 5u) hasPsMain5Iface = true;
            }
        } else if (op == 71u /* OpDecorate */ && wc >= 4u && code[i + 2] == 33u /* Binding */) {
            uint32_t b = code[i + 3];
            if (b == 4u)       hasBind4 = true;
            else if (b == 5u)  hasBind5 = true;
            else if (b == 6u)  hasBind6 = true;
            else if (b == 9u)  hasBind9 = true;
            else if (b == 25u) hasBind25 = true;
        } else if (op == 72u /* OpMemberDecorate */ && wc >= 5u && code[i + 3] == 35u /* Offset */) {
            uint32_t mem = code[i + 2];
            uint32_t off = code[i + 4];
            if (mem == 2u && off == 80u)       hasMem2Off80 = true;
            else if (mem == 3u && off == 96u)  hasMem3Off96 = true;
            else if (mem == 6u && off == 192u) hasMem6Off192 = true;
        }
        i += wc;
    }
    return hasPsMain5Iface && hasBind4 && hasBind5 && !hasBind6 && hasBind9 && hasBind25 &&
           hasMem2Off80 && hasMem3Off96 && hasMem6Off192;
}

static uint8_t classifyCompositorFragSpv(const uint32_t* code, size_t byteSize) {
    if (!code || byteSize < 40u || (byteSize & 3u) != 0u) return FAMILY_NONE;
    if (matchesFsharpVrPsAbi(code, byteSize)) return FAMILY_VR_3D;

    const uint64_t h = fnv1a64(code, byteSize);
    if (byteSize == kValveFsharp2dPsBytes && h == kValveFsharp2dPsFnv1a)               return FAMILY_2D_REG;
    if (byteSize == kValveFsharp2dGammaPsBytes && h == kValveFsharp2dGammaPsFnv1a)     return FAMILY_2D_GAMMA;
    if (byteSize == kValveFsharp2dDrPsBytes && h == kValveFsharp2dDrPsFnv1a)           return FAMILY_2D_DR;
    if (byteSize == kValveFsharp2dDrGammaPsBytes && h == kValveFsharp2dDrGammaPsFnv1a) return FAMILY_2D_DR_GAMMA;

    const char* allowHeur = getenv("SF_VR_COMP_ALLOW_HEURISTIC");
    if (!allowHeur || strcmp(allowHeur, "1") != 0 || code[0] != 0x07230203u) {
        return FAMILY_NONE;
    }

    const size_t wordCount = byteSize >> 2;
    bool hasPsMain3Iface = false;
    bool hasBind4 = false, hasBind5 = false, hasBind6 = false, hasBind9 = false, hasBind25 = false;
    bool hasUbo5Off20 = false, hasUbo5Off28 = false;
    bool hasUbo4Off384 = false, hasUbo4Off512 = false, hasUbo4Off516 = false;
    bool hasDrOff440 = false, hasSrgbThresh = false;

    size_t i = 5u;
    while (i < wordCount) {
        uint32_t w0 = code[i];
        uint16_t wc = static_cast<uint16_t>(w0 >> 16);
        uint16_t op = static_cast<uint16_t>(w0 & 0xffffu);
        if (wc == 0u || i + wc > wordCount) break;

        if (op == 15u /* OpEntryPoint */ && wc >= 6u && code[i + 1] == 4u /* Fragment */) {
            const char* name = reinterpret_cast<const char*>(&code[i + 3]);
            size_t maxChars = (wc - 3u) * 4u;
            size_t len = 0u;
            while (len < maxChars && name[len] != '\0') ++len;
            if (len == 7u && memcmp(name, "PS_main", 7u) == 0) {
                size_t nameWords = (len + 1u + 3u) >> 2;
                size_t ifaceCount = wc - 3u - nameWords;
                if (ifaceCount == 3u) hasPsMain3Iface = true;
            }
        } else if (op == 71u /* OpDecorate */ && wc >= 4u && code[i + 2] == 33u /* Binding */) {
            uint32_t b = code[i + 3];
            if (b == 4u)       hasBind4 = true;
            else if (b == 5u)  hasBind5 = true;
            else if (b == 6u)  hasBind6 = true;
            else if (b == 9u)  hasBind9 = true;
            else if (b == 25u) hasBind25 = true;
        } else if (op == 72u /* OpMemberDecorate */ && wc >= 5u && code[i + 3] == 35u /* Offset */) {
            uint32_t mem = code[i + 2];
            uint32_t off = code[i + 4];
            if (mem == 2u && off == 20u)  hasUbo5Off20 = true;
            if (mem == 3u && off == 28u)  hasUbo5Off28 = true;
            if (mem == 6u && off == 384u) hasUbo4Off384 = true;
            if (off == 512u)              hasUbo4Off512 = true;
            if (off == 516u)              hasUbo4Off516 = true;
            if (mem == 11u && off == 440u) hasDrOff440 = true;
        } else if (op == 43u /* OpConstant */ && wc == 4u && code[i + 3] == 0x3d25aee6u /* 0.04045f */) {
            hasSrgbThresh = true;
        }
        i += wc;
    }

    if (hasPsMain3Iface && hasBind4 && hasBind5 && !hasBind6 && hasBind9 && hasBind25 &&
        hasUbo5Off20 && hasUbo5Off28 && hasUbo4Off384 && hasUbo4Off512 && hasUbo4Off516) {
        if (hasDrOff440) return hasSrgbThresh ? FAMILY_2D_DR_GAMMA : FAMILY_2D_DR;
        return hasSrgbThresh ? FAMILY_2D_GAMMA : FAMILY_2D_REG;
    }
    return FAMILY_NONE;
}

static bool detectTargetCompositorProcess() {
    if (const char* dis = getenv("DISABLE_SF_VR_COMPOSITOR"); dis && strcmp(dis, "1") == 0) {
        return false;
    }
    if (const char* force = getenv("SF_VR_COMP_FORCE"); force && strcmp(force, "1") == 0) {
        return true;
    }
    int fd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[32] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    return strcmp(buf, "vrcompositor") == 0;
}

struct InstanceSlot {
    void*                                    key = nullptr;
    VkInstance                               instance = VK_NULL_HANDLE;
    bool                                     active = false;
    PFN_vkGetInstanceProcAddr                gipa = nullptr;
    PFN_vkDestroyInstance                    DestroyInstance = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties EnumDevExts = nullptr;
};

struct ShaderByteCache {
    VkShaderModule mod = VK_NULL_HANDLE;
    uint32_t*      words = nullptr;
    size_t         byteSize = 0;
};

static constexpr uint32_t kMaxOrigMods = 24u;
static constexpr uint32_t kMaxPipes    = 32u;

struct OrigModEntry {
    VkShaderModule mod = VK_NULL_HANDLE;
    uint8_t        family = FAMILY_NONE;
};

struct FsharpPipeEntry {
    VkPipeline orig = VK_NULL_HANDLE;
    uint8_t    family = FAMILY_NONE;
    // Calm variants: [fxaa: 0..1][hud: 0..1][sharpTier: 0..2] (12 pipelines)
    VkPipeline variants[2][2][3];
    // Crisp variants: [hud: 0..1][sharpTier: 0..2] (6 pipelines, FXAA always off)
    VkPipeline crispVariants[2][3];
};

struct DeviceSlot {
    void*                            key = nullptr;
    VkDevice                         device = VK_NULL_HANDLE;
    bool                             active = false;
    bool                             closing = false;
    uint32_t                         pendingJobs = 0;
    PFN_vkGetDeviceProcAddr          gdpa = nullptr;
    PFN_vkDestroyDevice              DestroyDevice = nullptr;
    PFN_vkCreateShaderModule         CreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule        DestroyShaderModule = nullptr;
    PFN_vkCreateGraphicsPipelines    CreateGraphicsPipelines = nullptr;
    PFN_vkDestroyPipeline            DestroyPipeline = nullptr;
    PFN_vkCmdBindPipeline            CmdBindPipeline = nullptr;

    OrigModEntry                     fsharpOrigMods[kMaxOrigMods];
    ShaderByteCache                  recentVertSpv[128];
    uint32_t                         recentVertNext = 0;
    VkShaderModule                   calmMod = VK_NULL_HANDLE;
    VkShaderModule                   crispMod = VK_NULL_HANDLE;
    VkShaderModule                   calm2dMod = VK_NULL_HANDLE;
    VkShaderModule                   crisp2dMod = VK_NULL_HANDLE;
    FsharpPipeEntry                  pipes[kMaxPipes];
};

static constexpr uint32_t kMaxInstances = 8u;
static constexpr uint32_t kMaxDevices   = 8u;

static SpinLock     gLock;
static InstanceSlot gInstances[kMaxInstances];
alignas(DeviceSlot) static unsigned char gDevicesStorage[kMaxDevices * sizeof(DeviceSlot)];
static DeviceSlot* const gDevices = reinterpret_cast<DeviceSlot*>(gDevicesStorage);

// Resets a DeviceSlot in-place via memset instead of materializing a temporary `DeviceSlot{}` rvalue
// (which triggers GCC 13 `in gimple_add_tmp_var, at gimplify.cc:774` ICE on Ubuntu 24.04).
static void resetDeviceSlot(DeviceSlot& d) {
    memset(&d, 0, sizeof(d));
}

struct RuntimeState {
    volatile uint32_t packedLease          = 0u; // Lock-free 3D VR lease consumed by hook_CmdBindPipeline
    volatile uint32_t leaseAppId           = 0u;
    volatile uint32_t packedTheaterLease   = 0u; // Lock-free 2D Theater lease consumed by hook_CmdBindPipeline
    volatile uint32_t theaterLeaseAppId    = 0u;
    volatile uint32_t shaderMatched        = 0u;
    volatile uint32_t pipelinesReady       = 0u;
    volatile uint32_t crispPipelinesReady  = 0u;
    volatile uint32_t theaterShaderMatched = 0u;
    volatile uint32_t theaterPipesReady    = 0u;
    volatile uint64_t origBinds            = 0u;
    volatile uint64_t fusedBinds           = 0u;
    volatile uint64_t theaterOrigBinds     = 0u;
    volatile uint64_t theaterFusedBinds    = 0u;
    volatile uint32_t pollerStop           = 0u;
    bool              pollerRunning        = false;
    pthread_t         pollerTid            = 0;
};
static RuntimeState gRt;

static bool isSceneProcessAlive(uint32_t scenePid) {
    if (scenePid == 0u) return true;
    if (kill(static_cast<pid_t>(scenePid), 0) == 0) return true;
    return errno == EPERM;
}

static uint32_t pollCompositorLeaseOnce(uint32_t& outAppId) {
    outAppId = 0u;
    const char* path = getenv(kSfEnvCompositorLeaseFile);
    if (!path || !path[0]) path = kDefaultLeaseBin;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0u;
    SfCompositorLeasePacket pkt = {};
    ssize_t n = read(fd, &pkt, sizeof(pkt));
    close(fd);
    if (n != static_cast<ssize_t>(sizeof(pkt))) return 0u;

    uint64_t nowNs = nowMonoNs();
    if (sfEvaluateCompositorLease(pkt, nowNs) == 0u) return 0u;
    if (!isSceneProcessAlive(pkt.scenePid)) return 0u;

    // Run compositor Ridge FXAA ONLY in mode=passthru (raw un-AA'd game buffers);
    // skip double-FXAA texture softening when SGSR 1 or SGSR 2 already anti-aliased the eye image!
    bool isPt = (pkt.isPassthru != 0u);
    uint32_t algo = (pkt.compAlgo == SF_COMP_ALGO_CRISP) ? SF_COMP_ALGO_CRISP : SF_COMP_ALGO_CALM;
    bool fxaaEff = (pkt.fxaa != 0u) && isPt && (algo == SF_COMP_ALGO_CALM);
    uint32_t tier = (pkt.sharpTier <= 2u) ? pkt.sharpTier : 1u;
    outAppId = pkt.activeAppId;
    return sfPackCompositorState(true, tier, fxaaEff, pkt.hud != 0u, isPt, algo);
}

static uint32_t pollTheaterCompositorLeaseOnce(uint32_t& outAppId) {
    outAppId = 0u;
    const char* path = getenv(kSfEnvTheaterCompLeaseFile);
    if (!path || !path[0]) path = kDefaultTheaterLeaseBin;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0u;
    SfTheaterCompositorLeasePacket pkt = {};
    ssize_t n = read(fd, &pkt, sizeof(pkt));
    close(fd);
    if (n != static_cast<ssize_t>(sizeof(pkt))) return 0u;

    uint64_t nowNs = nowMonoNs();
    uint32_t packed = sfEvaluateTheaterCompositorLease(pkt, nowNs);
    if (packed == 0u) return 0u;
    if (!isSceneProcessAlive(pkt.gamePid)) return 0u;

    outAppId = pkt.activeAppId;
    return packed;
}

// Writes status JSON strictly OFF-LOCK (called only from SCHED_OTHER worker threads, never SCHED_FIFO render thread).
static void writeStatusJsonOffLock() {
    uint32_t matched    = __atomic_load_n(&gRt.shaderMatched, __ATOMIC_ACQUIRE);
    uint32_t ready      = __atomic_load_n(&gRt.pipelinesReady, __ATOMIC_ACQUIRE);
    uint32_t crispReady = __atomic_load_n(&gRt.crispPipelinesReady, __ATOMIC_ACQUIRE);
    uint32_t thMatched  = __atomic_load_n(&gRt.theaterShaderMatched, __ATOMIC_ACQUIRE);
    uint32_t thReady    = __atomic_load_n(&gRt.theaterPipesReady, __ATOMIC_ACQUIRE);
    if (matched == 0u && ready == 0u && crispReady == 0u && thMatched == 0u && thReady == 0u) return;

    const char* statusPath = getenv("SF_VR_COMP_STATUS_FILE");
    if (!statusPath || !statusPath[0]) statusPath = kDefaultStatusJson;

    uint32_t packed    = __atomic_load_n(&gRt.packedLease, __ATOMIC_ACQUIRE);
    uint32_t appId     = __atomic_load_n(&gRt.leaseAppId, __ATOMIC_ACQUIRE);
    uint32_t thPacked  = __atomic_load_n(&gRt.packedTheaterLease, __ATOMIC_ACQUIRE);
    uint32_t thAppId   = __atomic_load_n(&gRt.theaterLeaseAppId, __ATOMIC_ACQUIRE);
    uint64_t origB     = __atomic_load_n(&gRt.origBinds, __ATOMIC_RELAXED);
    uint64_t fusedB    = __atomic_load_n(&gRt.fusedBinds, __ATOMIC_RELAXED);
    uint64_t thOrigB   = __atomic_load_n(&gRt.theaterOrigBinds, __ATOMIC_RELAXED);
    uint64_t thFusedB  = __atomic_load_n(&gRt.theaterFusedBinds, __ATOMIC_RELAXED);

    uint32_t varIdx = 0u;
    bool isPt = false;
    uint32_t compAlgo = 0u;
    bool active = sfUnpackCompositorState(packed, varIdx, isPt, &compAlgo);
    uint32_t tier = active ? (varIdx & 3u) : 1u;
    if (tier > 2u) tier = 1u;
    bool fxaaOn = active && ((varIdx & 4u) != 0u) && (compAlgo == SF_COMP_ALGO_CALM);
    bool hudOn  = active && ((varIdx & 8u) != 0u);
    const char* algoStr = (active && compAlgo == SF_COMP_ALGO_CRISP) ? "crisp" : "calm";

    uint32_t thTier = 1u, thAlgo = 0u;
    bool thFxaa = false, thHud = false;
    bool thActive = sfUnpackTheaterCompositorState(thPacked, thTier, thFxaa, thHud, thAlgo);
    const char* thModeStr = !thActive ? "stock" : (thAlgo == SF_COMP_ALGO_CRISP ? "crisp" : "calm");

    char tmpPath[300] = {};
    snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", statusPath);
    int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    char buf[1152] = {};
    int n = snprintf(
        buf, sizeof(buf),
        "{\n"
        "  \"pid\": %d,\n"
        "  \"lease_appid\": %u,\n"
        "  \"shader_matched\": %s,\n"
        "  \"pipelines_ready\": %u,\n"
        "  \"crisp_pipelines_ready\": %u,\n"
        "  \"compfuse_on\": %s,\n"
        "  \"comp_algo\": \"%s\",\n"
        "  \"fxaa_on\": %s,\n"
        "  \"hud_on\": %s,\n"
        "  \"sharp_tier\": %u,\n"
        "  \"orig_binds\": %llu,\n"
        "  \"fused_binds\": %llu,\n"
        "  \"theater_lease_appid\": %u,\n"
        "  \"theater_shader_matched\": %s,\n"
        "  \"theater_pipelines_ready\": %u,\n"
        "  \"theater_upscale_mode\": \"%s\",\n"
        "  \"theater_sharp_tier\": %u,\n"
        "  \"theater_orig_binds\": %llu,\n"
        "  \"theater_fused_binds\": %llu\n"
        "}\n",
        static_cast<int>(getpid()),
        appId,
        matched ? "true" : "false",
        ready,
        crispReady,
        active ? "true" : "false",
        algoStr,
        fxaaOn ? "true" : "false",
        hudOn ? "true" : "false",
        tier,
        static_cast<unsigned long long>(origB),
        static_cast<unsigned long long>(fusedB),
        thAppId,
        thMatched ? "true" : "false",
        thReady,
        thModeStr,
        thTier,
        static_cast<unsigned long long>(thOrigB),
        static_cast<unsigned long long>(thFusedB));
    if (n > 0) {
        ssize_t wr = write(fd, buf, static_cast<size_t>(n));
        (void)wr;
    }
    close(fd);
    (void)rename(tmpPath, statusPath);
}

static void refreshLeaseSnapshotOffLock(bool forceWriteStatus) {
    uint32_t appId = 0u;
    uint32_t nextPacked = pollCompositorLeaseOnce(appId);
    uint32_t prevPacked = __atomic_load_n(&gRt.packedLease, __ATOMIC_RELAXED);
    __atomic_store_n(&gRt.leaseAppId, appId, __ATOMIC_RELAXED);
    __atomic_store_n(&gRt.packedLease, nextPacked, __ATOMIC_RELEASE);

    uint32_t thAppId = 0u;
    uint32_t nextThPacked = pollTheaterCompositorLeaseOnce(thAppId);
    uint32_t prevThPacked = __atomic_load_n(&gRt.packedTheaterLease, __ATOMIC_RELAXED);
    __atomic_store_n(&gRt.theaterLeaseAppId, thAppId, __ATOMIC_RELAXED);
    __atomic_store_n(&gRt.packedTheaterLease, nextThPacked, __ATOMIC_RELEASE);

    if (forceWriteStatus || nextPacked != prevPacked || nextThPacked != prevThPacked) {
        writeStatusJsonOffLock();
    }
}

static void* leasePollerThread(void*) {
    uint64_t lastStatusNs  = 0u;
    uint64_t lastOrigB     = 0u;
    uint64_t lastFusedB    = 0u;
    uint64_t lastThOrigB   = 0u;
    uint64_t lastThFusedB  = 0u;
    while (__atomic_load_n(&gRt.pollerStop, __ATOMIC_ACQUIRE) == 0u) {
        uint64_t nowNs = nowMonoNs();
        uint64_t curOrigB    = __atomic_load_n(&gRt.origBinds, __ATOMIC_RELAXED);
        uint64_t curFusedB   = __atomic_load_n(&gRt.fusedBinds, __ATOMIC_RELAXED);
        uint64_t curThOrigB  = __atomic_load_n(&gRt.theaterOrigBinds, __ATOMIC_RELAXED);
        uint64_t curThFusedB = __atomic_load_n(&gRt.theaterFusedBinds, __ATOMIC_RELAXED);
        bool countsChanged = (curOrigB != lastOrigB) || (curFusedB != lastFusedB) ||
                             (curThOrigB != lastThOrigB) || (curThFusedB != lastThFusedB);
        bool periodic = countsChanged || ((nowNs - lastStatusNs) >= 500000000ULL);
        if (periodic) {
            lastStatusNs = nowNs;
            lastOrigB    = curOrigB;
            lastFusedB   = curFusedB;
            lastThOrigB  = curThOrigB;
            lastThFusedB = curThFusedB;
        }
        refreshLeaseSnapshotOffLock(periodic);
        timespec ts = {0, 60000000L}; // 60 ms off-lock SCHED_OTHER poll
        nanosleep(&ts, nullptr);
    }
    return nullptr;
}

static void ensureLeasePollerStartedLocked() {
    if (gRt.pollerRunning) return;
    __atomic_store_n(&gRt.pollerStop, 0u, __ATOMIC_RELEASE);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
    sched_param sp = {};
    pthread_attr_setschedparam(&attr, &sp);
    if (pthread_create(&gRt.pollerTid, &attr, &leasePollerThread, nullptr) == 0) {
        gRt.pollerRunning = true;
    }
    pthread_attr_destroy(&attr);
}

static InstanceSlot* findInstance(const void* obj) {
    void* k = dispatchKey(obj);
    for (uint32_t i = 0; i < kMaxInstances; ++i) {
        if (gInstances[i].key == k) return &gInstances[i];
    }
    return nullptr;
}

static DeviceSlot* findDevice(const void* obj) {
    void* k = dispatchKey(obj);
    for (uint32_t i = 0; i < kMaxDevices; ++i) {
        if (gDevices[i].key == k) return &gDevices[i];
    }
    return nullptr;
}

static uint8_t findTrackedModuleFamily(const DeviceSlot& ds, VkShaderModule mod) {
    if (mod == VK_NULL_HANDLE) return FAMILY_NONE;
    for (uint32_t i = 0; i < kMaxOrigMods; ++i) {
        if (ds.fsharpOrigMods[i].mod == mod) return ds.fsharpOrigMods[i].family;
    }
    return FAMILY_NONE;
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_CreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkShaderModule* pShaderModule
) {
    PFN_vkCreateShaderModule nextFn = nullptr;
    bool isTarget = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* ds = findDevice(device);
        if (ds) {
            nextFn = ds->CreateShaderModule;
            isTarget = ds->active;
        }
    }
    if (!nextFn) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult rc = nextFn(device, pCreateInfo, pAllocator, pShaderModule);
    if (rc != VK_SUCCESS || !isTarget || !pCreateInfo || !pShaderModule || !pCreateInfo->pCode) return rc;

    const uint8_t fam = classifyCompositorFragSpv(pCreateInfo->pCode, pCreateInfo->codeSize);
    if (fam != FAMILY_NONE) {
        LockGuard lk(gLock);
        DeviceSlot* ds = findDevice(device);
        if (ds) {
            for (uint32_t i = 0; i < kMaxOrigMods; ++i) {
                if (ds->fsharpOrigMods[i].mod == VK_NULL_HANDLE || ds->fsharpOrigMods[i].mod == *pShaderModule) {
                    ds->fsharpOrigMods[i].mod = *pShaderModule;
                    ds->fsharpOrigMods[i].family = fam;
                    break;
                }
            }
            if (fam == FAMILY_VR_3D) {
                if (ds->calmMod == VK_NULL_HANDLE) {
                    VkShaderModuleCreateInfo smCi = {
                        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                        sizeof(kFsharpVrCalmSpv), kFsharpVrCalmSpv
                    };
                    (void)nextFn(device, &smCi, nullptr, &ds->calmMod);
                }
                if (ds->crispMod == VK_NULL_HANDLE) {
                    VkShaderModuleCreateInfo smCi = {
                        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                        sizeof(kFsharpVrCrispSpv), kFsharpVrCrispSpv
                    };
                    (void)nextFn(device, &smCi, nullptr, &ds->crispMod);
                }
                __atomic_store_n(&gRt.shaderMatched, 1u, __ATOMIC_RELEASE);
            } else if (isTheater2dFamily(fam)) {
                if (ds->calm2dMod == VK_NULL_HANDLE) {
                    VkShaderModuleCreateInfo smCi = {
                        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                        sizeof(kFsharp2dCalmSpv), kFsharp2dCalmSpv
                    };
                    (void)nextFn(device, &smCi, nullptr, &ds->calm2dMod);
                }
                if (ds->crisp2dMod == VK_NULL_HANDLE) {
                    VkShaderModuleCreateInfo smCi = {
                        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                        sizeof(kFsharp2dCrispSpv), kFsharp2dCrispSpv
                    };
                    (void)nextFn(device, &smCi, nullptr, &ds->crisp2dMod);
                }
                __atomic_store_n(&gRt.theaterShaderMatched, 1u, __ATOMIC_RELEASE);
            }
        }
        refreshLeaseSnapshotOffLock(true);
    } else if (pCreateInfo->codeSize >= 20u && pCreateInfo->codeSize <= 65536u && (pCreateInfo->codeSize & 3u) == 0u &&
               pCreateInfo->pCode[0] == 0x07230203u) {
        // Cache small vertex SPIR-V modules (e.g. 5.4 KB distort_vs_reproject_fv.spv) so async SCHED_OTHER
        // compilation owns a private VkShaderModule independent of vrcompositor's temporary module lifetime!
        auto* copyWords = static_cast<uint32_t*>(malloc(pCreateInfo->codeSize));
        if (copyWords) {
            memcpy(copyWords, pCreateInfo->pCode, pCreateInfo->codeSize);
            LockGuard lk(gLock);
            DeviceSlot* ds = findDevice(device);
            if (ds) {
                int slot = -1;
                for (int k = 0; k < 128; ++k) {
                    if (ds->recentVertSpv[k].mod == VK_NULL_HANDLE) { slot = k; break; }
                }
                if (slot < 0) slot = static_cast<int>(ds->recentVertNext++ & 127u);
                if (ds->recentVertSpv[slot].words) free(ds->recentVertSpv[slot].words);
                ds->recentVertSpv[slot].mod = *pShaderModule;
                ds->recentVertSpv[slot].words = copyWords;
                ds->recentVertSpv[slot].byteSize = pCreateInfo->codeSize;
                copyWords = nullptr;
            }
            if (copyWords) free(copyWords);
        }
    }
    return rc;
}

static VKAPI_ATTR void VKAPI_CALL hook_DestroyShaderModule(
    VkDevice device, VkShaderModule shaderModule, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroyShaderModule nextFn = nullptr;
    {
        LockGuard lk(gLock);
        DeviceSlot* ds = findDevice(device);
        if (ds) {
            nextFn = ds->DestroyShaderModule;
            for (uint32_t i = 0; i < kMaxOrigMods; ++i) {
                if (ds->fsharpOrigMods[i].mod == shaderModule) {
                    ds->fsharpOrigMods[i] = OrigModEntry{};
                }
            }
            for (uint32_t v = 0; v < 128u; ++v) {
                if (ds->recentVertSpv[v].mod == shaderModule) {
                    free(ds->recentVertSpv[v].words);
                    ds->recentVertSpv[v] = ShaderByteCache{};
                }
            }
        }
    }
    if (nextFn) nextFn(device, shaderModule, pAllocator);
}

struct AsyncPipeBuildJob {
    VkDevice                         device = VK_NULL_HANDLE;
    PFN_vkCreateGraphicsPipelines    CreateGraphicsPipelines = nullptr;
    PFN_vkDestroyShaderModule        DestroyShaderModule = nullptr;
    PFN_vkDestroyPipeline            DestroyPipeline = nullptr;
    VkPipeline                       origPipe = VK_NULL_HANDLE;
    uint8_t                          family = FAMILY_NONE;
    VkShaderModule                   vertCloneMod = VK_NULL_HANDLE;
    VkShaderModule                   calmMod = VK_NULL_HANDLE;
    VkShaderModule                   crispMod = VK_NULL_HANDLE;
    char                             vertEntryName[64] = {};

    VkGraphicsPipelineCreateInfo            ci = {};
    VkVertexInputBindingDescription         viBinds[16] = {};
    VkVertexInputAttributeDescription       viAttrs[32] = {};
    VkPipelineVertexInputStateCreateInfo    vi = {};
    bool                                    hasVi = false;
    VkPipelineInputAssemblyStateCreateInfo  ia = {};
    bool                                    hasIa = false;
    VkPipelineTessellationStateCreateInfo   ts = {};
    bool                                    hasTs = false;
    VkViewport                              vps[8] = {};
    VkRect2D                                scs[8] = {};
    VkPipelineViewportStateCreateInfo       vp = {};
    bool                                    hasVp = false;
    VkPipelineRasterizationStateCreateInfo  rs = {};
    bool                                    hasRs = false;
    VkSampleMask                            sMask[2] = {};
    VkPipelineMultisampleStateCreateInfo    ms = {};
    bool                                    hasMs = false;
    VkPipelineDepthStencilStateCreateInfo   ds = {};
    bool                                    hasDs = false;
    VkPipelineColorBlendAttachmentState     cbAtts[8] = {};
    VkPipelineColorBlendStateCreateInfo     cb = {};
    bool                                    hasCb = false;
    VkDynamicState                          dynStates[64] = {};
    VkPipelineDynamicStateCreateInfo        dyn = {};
    bool                                    hasDyn = false;
};

static void* asyncCompileVariantsThread(void* arg) {
    auto* job = static_cast<AsyncPipeBuildJob*>(arg);

    VkPipeline built[2][2][3] = {};
    VkPipeline builtCrisp[2][3] = {};
    uint32_t builtCount = 0;
    uint32_t builtCrispCount = 0;
    static constexpr float kSharpTiers[3] = {0.65f, 1.00f, 1.40f};

    struct SpecData {
        int32_t enableFxaa;
        int32_t enableHud;
        float   sharpMult;
        int32_t applyGamma;
        int32_t drawRegion;
    };
    VkSpecializationMapEntry mapEntries[5] = {
        {0u, 0u,  sizeof(int32_t)},
        {1u, 4u,  sizeof(int32_t)},
        {2u, 8u,  sizeof(float)},
        {3u, 12u, sizeof(int32_t)},
        {4u, 16u, sizeof(int32_t)},
    };
    const bool is2d = isTheater2dFamily(job->family);
    const uint32_t specCount = is2d ? 5u : 3u;
    const size_t   specBytes = is2d ? sizeof(SpecData) : 12u;
    const int32_t  applyGamma = (job->family == FAMILY_2D_GAMMA || job->family == FAMILY_2D_DR_GAMMA) ? 1 : 0;
    const int32_t  drawRegion = (job->family == FAMILY_2D_DR    || job->family == FAMILY_2D_DR_GAMMA) ? 1 : 0;

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = job->vertCloneMod;
    stages[0].pName = job->vertEntryName;

    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = job->calmMod;
    stages[1].pName = "main";

    VkGraphicsPipelineCreateInfo modCi = job->ci;
    modCi.pNext = nullptr;
    modCi.flags &= ~(VK_PIPELINE_CREATE_DERIVATIVE_BIT | VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT);
    modCi.stageCount = 2u;
    modCi.pStages = stages;
    modCi.pVertexInputState   = job->hasVi  ? &job->vi  : nullptr;
    modCi.pInputAssemblyState = job->hasIa  ? &job->ia  : nullptr;
    modCi.pTessellationState  = job->hasTs  ? &job->ts  : nullptr;
    modCi.pViewportState      = job->hasVp  ? &job->vp  : nullptr;
    modCi.pRasterizationState = job->hasRs  ? &job->rs  : nullptr;
    modCi.pMultisampleState   = job->hasMs  ? &job->ms  : nullptr;
    modCi.pDepthStencilState  = job->hasDs  ? &job->ds  : nullptr;
    modCi.pColorBlendState    = job->hasCb  ? &job->cb  : nullptr;
    modCi.pDynamicState       = job->hasDyn ? &job->dyn : nullptr;
    modCi.basePipelineHandle  = VK_NULL_HANDLE;
    modCi.basePipelineIndex   = -1;

    for (int fx = 0; fx < 2; ++fx) {
        for (int hd = 0; hd < 2; ++hd) {
            for (int st = 0; st < 3; ++st) {
                SpecData sd = {fx, hd, kSharpTiers[st], applyGamma, drawRegion};
                VkSpecializationInfo specInfo = {specCount, mapEntries, specBytes, &sd};
                stages[1].pSpecializationInfo = &specInfo;

                VkPipeline vp = VK_NULL_HANDLE;
                if (job->CreateGraphicsPipelines(job->device, VK_NULL_HANDLE, 1u, &modCi, nullptr, &vp) == VK_SUCCESS &&
                    vp != VK_NULL_HANDLE) {
                    built[fx][hd][st] = vp;
                    ++builtCount;
                }
            }
        }
    }

    if (job->crispMod != VK_NULL_HANDLE) {
        stages[1].module = job->crispMod;
        for (int hd = 0; hd < 2; ++hd) {
            for (int st = 0; st < 3; ++st) {
                SpecData sd = {0, hd, kSharpTiers[st], applyGamma, drawRegion};
                VkSpecializationInfo specInfo = {specCount, mapEntries, specBytes, &sd};
                stages[1].pSpecializationInfo = &specInfo;

                VkPipeline vp = VK_NULL_HANDLE;
                if (job->CreateGraphicsPipelines(job->device, VK_NULL_HANDLE, 1u, &modCi, nullptr, &vp) == VK_SUCCESS &&
                    vp != VK_NULL_HANDLE) {
                    builtCrisp[hd][st] = vp;
                    ++builtCrispCount;
                }
            }
        }
    }

    if (job->vertCloneMod != VK_NULL_HANDLE && job->DestroyShaderModule) {
        job->DestroyShaderModule(job->device, job->vertCloneMod, nullptr);
    }

    bool stored = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* ds = findDevice(job->device);
        if (ds && ds->active && !ds->closing && builtCount > 0u) {
            for (uint32_t k = 0; k < kMaxPipes; ++k) {
                if (ds->pipes[k].orig == job->origPipe) {
                    for (int fx = 0; fx < 2; ++fx)
                        for (int hd = 0; hd < 2; ++hd)
                            for (int st = 0; st < 3; ++st)
                                if (ds->pipes[k].variants[fx][hd][st] != VK_NULL_HANDLE)
                                    ds->DestroyPipeline(job->device, ds->pipes[k].variants[fx][hd][st], nullptr);
                    for (int hd = 0; hd < 2; ++hd)
                        for (int st = 0; st < 3; ++st)
                            if (ds->pipes[k].crispVariants[hd][st] != VK_NULL_HANDLE)
                                ds->DestroyPipeline(job->device, ds->pipes[k].crispVariants[hd][st], nullptr);
                    ds->pipes[k].family = job->family;
                    memcpy(ds->pipes[k].variants, built, sizeof(built));
                    memcpy(ds->pipes[k].crispVariants, builtCrisp, sizeof(builtCrisp));
                    if (is2d) {
                        __atomic_fetch_add(&gRt.theaterPipesReady, builtCount + builtCrispCount, __ATOMIC_RELEASE);
                    } else {
                        __atomic_store_n(&gRt.pipelinesReady, builtCount, __ATOMIC_RELEASE);
                        __atomic_store_n(&gRt.crispPipelinesReady, builtCrispCount, __ATOMIC_RELEASE);
                    }
                    stored = true;
                    break;
                }
            }
        }
        if (!stored && job->DestroyPipeline) {
            for (int fx = 0; fx < 2; ++fx)
                for (int hd = 0; hd < 2; ++hd)
                    for (int st = 0; st < 3; ++st)
                        if (built[fx][hd][st] != VK_NULL_HANDLE)
                            job->DestroyPipeline(job->device, built[fx][hd][st], nullptr);
            for (int hd = 0; hd < 2; ++hd)
                for (int st = 0; st < 3; ++st)
                    if (builtCrisp[hd][st] != VK_NULL_HANDLE)
                        job->DestroyPipeline(job->device, builtCrisp[hd][st], nullptr);
        }
        if (ds && ds->pendingJobs > 0u) {
            ds->pendingJobs--;
        }
    }
    if (stored) {
        refreshLeaseSnapshotOffLock(true);
    }

    free(job);
    return nullptr;
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_CreateGraphicsPipelines(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo* pCreateInfos, const VkAllocationCallbacks* pAllocator,
    VkPipeline* pPipelines
) {
    PFN_vkCreateGraphicsPipelines nextFn = nullptr;
    bool isTarget = false;
    {
        LockGuard lk(gLock);
        DeviceSlot* ds = findDevice(device);
        if (ds) {
            nextFn = ds->CreateGraphicsPipelines;
            isTarget = ds->active;
        }
    }
    if (!nextFn) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult rc = nextFn(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    if (rc != VK_SUCCESS || !isTarget || !pCreateInfos || !pPipelines) return rc;

    for (uint32_t i = 0; i < createInfoCount; ++i) {
        const VkGraphicsPipelineCreateInfo& ci = pCreateInfos[i];
        if (!ci.pStages || ci.stageCount != 2u || pPipelines[i] == VK_NULL_HANDLE) continue;

        int vertIdx = -1, fragIdx = -1;
        for (uint32_t s = 0; s < ci.stageCount; ++s) {
            if (ci.pStages[s].stage == VK_SHADER_STAGE_VERTEX_BIT)   vertIdx = static_cast<int>(s);
            if (ci.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fragIdx = static_cast<int>(s);
        }
        if (vertIdx < 0 || fragIdx < 0) continue;

        VkShaderModule calmMod = VK_NULL_HANDLE;
        VkShaderModule crispMod = VK_NULL_HANDLE;
        VkShaderModule vertCloneMod = VK_NULL_HANDLE;
        uint8_t fam = FAMILY_NONE;
        PFN_vkCreateShaderModule createSmFn = nullptr;
        PFN_vkDestroyShaderModule destroySmFn = nullptr;
        PFN_vkDestroyPipeline destroyPipeFn = nullptr;
        const uint32_t* vertWords = nullptr;
        size_t vertBytes = 0;

        {
            LockGuard lk(gLock);
            DeviceSlot* ds = findDevice(device);
            if (!ds || ds->closing) continue;
            fam = findTrackedModuleFamily(*ds, ci.pStages[fragIdx].module);
            if (fam == FAMILY_NONE) continue;
            calmMod  = isTheater2dFamily(fam) ? ds->calm2dMod  : ds->calmMod;
            crispMod = isTheater2dFamily(fam) ? ds->crisp2dMod : ds->crispMod;
            if (calmMod == VK_NULL_HANDLE) continue;
            createSmFn = ds->CreateShaderModule;
            destroySmFn = ds->DestroyShaderModule;
            destroyPipeFn = ds->DestroyPipeline;
            for (uint32_t v = 0; v < 128u; ++v) {
                if (ds->recentVertSpv[v].mod == ci.pStages[vertIdx].module && ds->recentVertSpv[v].words) {
                    vertWords = ds->recentVertSpv[v].words;
                    vertBytes = ds->recentVertSpv[v].byteSize;
                    break;
                }
            }
            if (!vertWords || !createSmFn) continue;

            VkShaderModuleCreateInfo vsmCi = {
                VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vertBytes, vertWords
            };
            if (createSmFn(device, &vsmCi, nullptr, &vertCloneMod) != VK_SUCCESS || vertCloneMod == VK_NULL_HANDLE) {
                continue;
            }

            // Reserve pipe slot and count active background compile worker before releasing gLock
            bool reserved = false;
            for (uint32_t k = 0; k < kMaxPipes; ++k) {
                if (ds->pipes[k].orig == VK_NULL_HANDLE || ds->pipes[k].orig == pPipelines[i]) {
                    for (int fx = 0; fx < 2; ++fx)
                        for (int hd = 0; hd < 2; ++hd)
                            for (int st = 0; st < 3; ++st)
                                if (ds->pipes[k].variants[fx][hd][st] != VK_NULL_HANDLE) {
                                    ds->DestroyPipeline(device, ds->pipes[k].variants[fx][hd][st], nullptr);
                                    ds->pipes[k].variants[fx][hd][st] = VK_NULL_HANDLE;
                                }
                    for (int hd = 0; hd < 2; ++hd)
                        for (int st = 0; st < 3; ++st)
                            if (ds->pipes[k].crispVariants[hd][st] != VK_NULL_HANDLE) {
                                ds->DestroyPipeline(device, ds->pipes[k].crispVariants[hd][st], nullptr);
                                ds->pipes[k].crispVariants[hd][st] = VK_NULL_HANDLE;
                            }
                    ds->pipes[k].orig = pPipelines[i];
                    ds->pipes[k].family = fam;
                    reserved = true;
                    break;
                }
            }
            if (!reserved) {
                destroySmFn(device, vertCloneMod, nullptr);
                continue;
            }
            ds->pendingJobs++;
        }

        auto* job = static_cast<AsyncPipeBuildJob*>(calloc(1, sizeof(AsyncPipeBuildJob)));
        if (!job) {
            if (destroySmFn) destroySmFn(device, vertCloneMod, nullptr);
            LockGuard lk(gLock);
            DeviceSlot* ds = findDevice(device);
            if (ds && ds->pendingJobs > 0u) ds->pendingJobs--;
            continue;
        }
        job->device = device;
        job->CreateGraphicsPipelines = nextFn;
        job->DestroyShaderModule = destroySmFn;
        job->DestroyPipeline = destroyPipeFn;
        job->origPipe = pPipelines[i];
        job->family = fam;
        job->vertCloneMod = vertCloneMod;
        job->calmMod = calmMod;
        job->crispMod = crispMod;
        strncpy(job->vertEntryName, ci.pStages[vertIdx].pName ? ci.pStages[vertIdx].pName : "main",
                sizeof(job->vertEntryName) - 1);
        job->ci = ci;

        if (ci.pVertexInputState) {
            job->hasVi = true;
            job->vi = *ci.pVertexInputState;
            job->vi.pNext = nullptr;
            uint32_t nb = job->vi.vertexBindingDescriptionCount > 16u ? 16u : job->vi.vertexBindingDescriptionCount;
            uint32_t na = job->vi.vertexAttributeDescriptionCount > 32u ? 32u : job->vi.vertexAttributeDescriptionCount;
            if (nb && ci.pVertexInputState->pVertexBindingDescriptions)
                memcpy(job->viBinds, ci.pVertexInputState->pVertexBindingDescriptions, nb * sizeof(VkVertexInputBindingDescription));
            if (na && ci.pVertexInputState->pVertexAttributeDescriptions)
                memcpy(job->viAttrs, ci.pVertexInputState->pVertexAttributeDescriptions, na * sizeof(VkVertexInputAttributeDescription));
            job->vi.vertexBindingDescriptionCount = nb;
            job->vi.pVertexBindingDescriptions = nb ? job->viBinds : nullptr;
            job->vi.vertexAttributeDescriptionCount = na;
            job->vi.pVertexAttributeDescriptions = na ? job->viAttrs : nullptr;
        }
        if (ci.pInputAssemblyState) {
            job->hasIa = true;
            job->ia = *ci.pInputAssemblyState;
            job->ia.pNext = nullptr;
        }
        if (ci.pTessellationState) {
            job->hasTs = true;
            job->ts = *ci.pTessellationState;
            job->ts.pNext = nullptr;
        }
        if (ci.pViewportState) {
            job->hasVp = true;
            job->vp = *ci.pViewportState;
            job->vp.pNext = nullptr;
            uint32_t nv = job->vp.viewportCount > 8u ? 8u : job->vp.viewportCount;
            uint32_t ns = job->vp.scissorCount  > 8u ? 8u : job->vp.scissorCount;
            if (nv && ci.pViewportState->pViewports) {
                memcpy(job->vps, ci.pViewportState->pViewports, nv * sizeof(VkViewport));
                job->vp.pViewports = job->vps;
            } else {
                job->vp.pViewports = nullptr;
            }
            if (ns && ci.pViewportState->pScissors) {
                memcpy(job->scs, ci.pViewportState->pScissors, ns * sizeof(VkRect2D));
                job->vp.pScissors = job->scs;
            } else {
                job->vp.pScissors = nullptr;
            }
        }
        if (ci.pRasterizationState) {
            job->hasRs = true;
            job->rs = *ci.pRasterizationState;
            job->rs.pNext = nullptr;
        }
        if (ci.pMultisampleState) {
            job->hasMs = true;
            job->ms = *ci.pMultisampleState;
            job->ms.pNext = nullptr;
            if (ci.pMultisampleState->pSampleMask) {
                job->sMask[0] = ci.pMultisampleState->pSampleMask[0];
                job->ms.pSampleMask = job->sMask;
            }
        }
        if (ci.pDepthStencilState) {
            job->hasDs = true;
            job->ds = *ci.pDepthStencilState;
            job->ds.pNext = nullptr;
        }
        if (ci.pColorBlendState) {
            job->hasCb = true;
            job->cb = *ci.pColorBlendState;
            job->cb.pNext = nullptr;
            uint32_t nc = job->cb.attachmentCount > 8u ? 8u : job->cb.attachmentCount;
            if (nc && ci.pColorBlendState->pAttachments) {
                memcpy(job->cbAtts, ci.pColorBlendState->pAttachments, nc * sizeof(VkPipelineColorBlendAttachmentState));
                job->cb.pAttachments = job->cbAtts;
            } else {
                job->cb.pAttachments = nullptr;
            }
            job->cb.attachmentCount = nc;
        }
        if (ci.pDynamicState) {
            job->hasDyn = true;
            job->dyn = *ci.pDynamicState;
            job->dyn.pNext = nullptr;
            uint32_t nd = job->dyn.dynamicStateCount > 64u ? 64u : job->dyn.dynamicStateCount;
            if (nd && ci.pDynamicState->pDynamicStates) {
                memcpy(job->dynStates, ci.pDynamicState->pDynamicStates, nd * sizeof(VkDynamicState));
                job->dyn.pDynamicStates = job->dynStates;
            } else {
                job->dyn.pDynamicStates = nullptr;
            }
            job->dyn.dynamicStateCount = nd;
        }

        // CRITICAL: PTHREAD_EXPLICIT_SCHED + SCHED_OTHER prevents inheriting vrcompositor's SCHED_FIFO policy
        // so shader IR3 compilation NEVER counts against vrcompositor's RLIMIT_RTTIME (Signal 24 SIGXCPU)!
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
        sched_param sp = {};
        pthread_attr_setschedparam(&attr, &sp);

        pthread_t tid;
        if (pthread_create(&tid, &attr, &asyncCompileVariantsThread, job) != 0) {
            if (destroySmFn) destroySmFn(device, vertCloneMod, nullptr);
            free(job);
            LockGuard lk(gLock);
            DeviceSlot* ds = findDevice(device);
            if (ds && ds->pendingJobs > 0u) ds->pendingJobs--;
        }
        pthread_attr_destroy(&attr);
    }
    return rc;
}

static VKAPI_ATTR void VKAPI_CALL hook_DestroyPipeline(
    VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* pAllocator
) {
    PFN_vkDestroyPipeline nextFn = nullptr;
    VkPipeline toDestroy[24] = {};
    uint32_t destroyCount = 0;
    {
        LockGuard lk(gLock);
        DeviceSlot* ds = findDevice(device);
        if (ds) {
            nextFn = ds->DestroyPipeline;
            if (pipeline != VK_NULL_HANDLE) {
                for (uint32_t k = 0; k < kMaxPipes; ++k) {
                    if (ds->pipes[k].orig == pipeline) {
                        ds->pipes[k].orig = VK_NULL_HANDLE;
                        ds->pipes[k].family = FAMILY_NONE;
                        for (int fx = 0; fx < 2; ++fx) {
                            for (int hd = 0; hd < 2; ++hd) {
                                for (int st = 0; st < 3; ++st) {
                                    if (ds->pipes[k].variants[fx][hd][st] != VK_NULL_HANDLE && destroyCount < 24u) {
                                        toDestroy[destroyCount++] = ds->pipes[k].variants[fx][hd][st];
                                        ds->pipes[k].variants[fx][hd][st] = VK_NULL_HANDLE;
                                    }
                                }
                            }
                        }
                        for (int hd = 0; hd < 2; ++hd) {
                            for (int st = 0; st < 3; ++st) {
                                if (ds->pipes[k].crispVariants[hd][st] != VK_NULL_HANDLE && destroyCount < 24u) {
                                    toDestroy[destroyCount++] = ds->pipes[k].crispVariants[hd][st];
                                    ds->pipes[k].crispVariants[hd][st] = VK_NULL_HANDLE;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    if (nextFn) {
        for (uint32_t i = 0; i < destroyCount; ++i) nextFn(device, toDestroy[i], nullptr);
        nextFn(device, pipeline, pAllocator);
    }
}

static VKAPI_ATTR void VKAPI_CALL hook_CmdBindPipeline(
    VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint, VkPipeline pipeline
) {
    PFN_vkCmdBindPipeline nextFn = nullptr;
    VkPipeline bindPipe = pipeline;
    {
        LockGuard lk(gLock);
        // commandBuffer shares dispatch table pointer with its parent VkDevice!
        DeviceSlot* ds = findDevice(commandBuffer);
        if (ds) {
            nextFn = ds->CmdBindPipeline;
            if (ds->active && pipelineBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS && pipeline != VK_NULL_HANDLE) {
                for (uint32_t k = 0; k < kMaxPipes; ++k) {
                    if (ds->pipes[k].orig == pipeline) {
                        if (isTheater2dFamily(ds->pipes[k].family)) {
                            uint32_t thPacked = __atomic_load_n(&gRt.packedTheaterLease, __ATOMIC_ACQUIRE);
                            uint32_t thTier = 1u, thAlgo = 0u;
                            bool thFxaa = false, thHud = false;
                            if (sfUnpackTheaterCompositorState(thPacked, thTier, thFxaa, thHud, thAlgo)) {
                                int st = static_cast<int>(thTier > 2u ? 1u : thTier);
                                int fx = thFxaa ? 1 : 0;
                                int hd = thHud  ? 1 : 0;
                                VkPipeline cand = (thAlgo == SF_COMP_ALGO_CRISP)
                                    ? ds->pipes[k].crispVariants[hd][st]
                                    : ds->pipes[k].variants[fx][hd][st];
                                if (cand != VK_NULL_HANDLE) {
                                    bindPipe = cand;
                                    __atomic_fetch_add(&gRt.theaterFusedBinds, 1ULL, __ATOMIC_RELAXED);
                                } else {
                                    __atomic_fetch_add(&gRt.theaterOrigBinds, 1ULL, __ATOMIC_RELAXED);
                                }
                            } else {
                                __atomic_fetch_add(&gRt.theaterOrigBinds, 1ULL, __ATOMIC_RELAXED);
                            }
                        } else {
                            uint32_t packed = __atomic_load_n(&gRt.packedLease, __ATOMIC_ACQUIRE);
                            uint32_t varIdx = 0u;
                            bool isPt = false;
                            uint32_t compAlgo = 0u;
                            if (sfUnpackCompositorState(packed, varIdx, isPt, &compAlgo)) {
                                int st = static_cast<int>(varIdx & 3u);
                                if (st > 2) st = 1;
                                int fx = ((varIdx & 4u) != 0u) ? 1 : 0;
                                int hd = ((varIdx & 8u) != 0u) ? 1 : 0;
                                VkPipeline cand = (compAlgo == SF_COMP_ALGO_CRISP)
                                    ? ds->pipes[k].crispVariants[hd][st]
                                    : ds->pipes[k].variants[fx][hd][st];
                                if (cand != VK_NULL_HANDLE) {
                                    bindPipe = cand;
                                    __atomic_fetch_add(&gRt.fusedBinds, 1ULL, __ATOMIC_RELAXED);
                                } else {
                                    __atomic_fetch_add(&gRt.origBinds, 1ULL, __ATOMIC_RELAXED);
                                }
                            } else {
                                __atomic_fetch_add(&gRt.origBinds, 1ULL, __ATOMIC_RELAXED);
                            }
                        }
                        break;
                    }
                }
            }
        }
    }
    if (nextFn) nextFn(commandBuffer, pipelineBindPoint, bindPipe);
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_CreateInstance(
    const VkInstanceCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkInstance* pInstance
) {
    VkLayerInstanceCreateInfo* chainInfo = nullptr;
    if (pCreateInfo) {
        auto* cur = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(pCreateInfo->pNext));
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && cur->function == VK_LAYER_LINK_INFO) {
                chainInfo = cur;
                break;
            }
            cur = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(cur->pNext));
        }
    }
    if (!chainInfo || !chainInfo->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr gipa = chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    chainInfo->u.pLayerInfo = chainInfo->u.pLayerInfo->pNext;

    auto createFn = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!createFn) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult rc = createFn(pCreateInfo, pAllocator, pInstance);
    if (rc != VK_SUCCESS || !pInstance) return rc;

    bool active = detectTargetCompositorProcess();
    LockGuard lk(gLock);
    void* k = dispatchKey(*pInstance);
    for (uint32_t i = 0; i < kMaxInstances; ++i) {
        if (gInstances[i].key == nullptr || gInstances[i].key == k) {
            gInstances[i].key = k;
            gInstances[i].instance = *pInstance;
            gInstances[i].active = active;
            gInstances[i].gipa = gipa;
            gInstances[i].DestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(*pInstance, "vkDestroyInstance"));
            gInstances[i].EnumDevExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
                gipa(*pInstance, "vkEnumerateDeviceExtensionProperties"));
            break;
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hook_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyInstance nextFn = nullptr;
    {
        LockGuard lk(gLock);
        InstanceSlot* is = findInstance(instance);
        if (is) {
            nextFn = is->DestroyInstance;
            memset(is, 0, sizeof(*is));
        }
    }
    if (nextFn) nextFn(instance, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_CreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks* pAllocator, VkDevice* pDevice
) {
    VkLayerDeviceCreateInfo* chainInfo = nullptr;
    if (pCreateInfo) {
        auto* cur = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(pCreateInfo->pNext));
        while (cur) {
            if (cur->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && cur->function == VK_LAYER_LINK_INFO) {
                chainInfo = cur;
                break;
            }
            cur = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(cur->pNext));
        }
    }
    if (!chainInfo || !chainInfo->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr gipa = chainInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr   gdpa = chainInfo->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    chainInfo->u.pLayerInfo = chainInfo->u.pLayerInfo->pNext;

    bool active = false;
    VkInstance inst = VK_NULL_HANDLE;
    {
        LockGuard lk(gLock);
        InstanceSlot* is = findInstance(physicalDevice);
        if (is) {
            inst = is->instance;
            active = is->active;
        } else {
            active = detectTargetCompositorProcess();
        }
    }

    auto createFn = reinterpret_cast<PFN_vkCreateDevice>(gipa(inst, "vkCreateDevice"));
    if (!createFn) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult rc = createFn(physicalDevice, pCreateInfo, pAllocator, pDevice);
    if (rc != VK_SUCCESS || !pDevice) return rc;

    LockGuard lk(gLock);
    void* k = dispatchKey(*pDevice);
    for (uint32_t i = 0; i < kMaxDevices; ++i) {
        if (gDevices[i].key == nullptr || gDevices[i].key == k) {
            DeviceSlot& ds = gDevices[i];
            resetDeviceSlot(ds);
            ds.key = k;
            ds.device = *pDevice;
            ds.active = active;
            ds.gdpa = gdpa;
            ds.DestroyDevice           = reinterpret_cast<PFN_vkDestroyDevice>(gdpa(*pDevice, "vkDestroyDevice"));
            ds.CreateShaderModule      = reinterpret_cast<PFN_vkCreateShaderModule>(gdpa(*pDevice, "vkCreateShaderModule"));
            ds.DestroyShaderModule     = reinterpret_cast<PFN_vkDestroyShaderModule>(gdpa(*pDevice, "vkDestroyShaderModule"));
            ds.CreateGraphicsPipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(gdpa(*pDevice, "vkCreateGraphicsPipelines"));
            ds.DestroyPipeline         = reinterpret_cast<PFN_vkDestroyPipeline>(gdpa(*pDevice, "vkDestroyPipeline"));
            ds.CmdBindPipeline         = reinterpret_cast<PFN_vkCmdBindPipeline>(gdpa(*pDevice, "vkCmdBindPipeline"));
            if (active) {
                ensureLeasePollerStartedLocked();
            }
            break;
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hook_DestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
    PFN_vkDestroyDevice nextFn = nullptr;
    bool stopPoller = false;
    pthread_t pollerTid = 0;
    {
        LockGuard lk(gLock);
        DeviceSlot* ds = findDevice(device);
        if (ds) {
            ds->closing = true;
            ds->active = false;
        }
        bool anyActive = false;
        for (uint32_t i = 0; i < kMaxDevices; ++i) {
            if (gDevices[i].key != nullptr && gDevices[i].active) {
                anyActive = true;
                break;
            }
        }
        if (!anyActive && gRt.pollerRunning) {
            __atomic_store_n(&gRt.pollerStop, 1u, __ATOMIC_RELEASE);
            pollerTid = gRt.pollerTid;
            gRt.pollerRunning = false;
            gRt.pollerTid = 0;
            stopPoller = true;
        }
    }
    if (stopPoller) {
        (void)pthread_join(pollerTid, nullptr);
    }
    // Drain any in-flight background SCHED_OTHER pipeline compile workers before destroying calmMod / VkDevice!
    for (;;) {
        uint32_t pending = 0;
        {
            LockGuard lk(gLock);
            DeviceSlot* ds = findDevice(device);
            pending = ds ? ds->pendingJobs : 0u;
        }
        if (pending == 0u) break;
        usleep(500);
    }
    {
        LockGuard lk(gLock);
        DeviceSlot* ds = findDevice(device);
        if (ds) {
            nextFn = ds->DestroyDevice;
            for (uint32_t k = 0; k < kMaxPipes; ++k) {
                for (int fx = 0; fx < 2; ++fx) {
                    for (int hd = 0; hd < 2; ++hd) {
                        for (int st = 0; st < 3; ++st) {
                            if (ds->pipes[k].variants[fx][hd][st] != VK_NULL_HANDLE && ds->DestroyPipeline) {
                                ds->DestroyPipeline(device, ds->pipes[k].variants[fx][hd][st], nullptr);
                            }
                        }
                    }
                }
                for (int hd = 0; hd < 2; ++hd) {
                    for (int st = 0; st < 3; ++st) {
                        if (ds->pipes[k].crispVariants[hd][st] != VK_NULL_HANDLE && ds->DestroyPipeline) {
                            ds->DestroyPipeline(device, ds->pipes[k].crispVariants[hd][st], nullptr);
                        }
                    }
                }
            }
            for (uint32_t v = 0; v < 128u; ++v) {
                if (ds->recentVertSpv[v].words) free(ds->recentVertSpv[v].words);
            }
            if (ds->calmMod != VK_NULL_HANDLE && ds->DestroyShaderModule) {
                ds->DestroyShaderModule(device, ds->calmMod, nullptr);
            }
            if (ds->crispMod != VK_NULL_HANDLE && ds->DestroyShaderModule) {
                ds->DestroyShaderModule(device, ds->crispMod, nullptr);
            }
            if (ds->calm2dMod != VK_NULL_HANDLE && ds->DestroyShaderModule) {
                ds->DestroyShaderModule(device, ds->calm2dMod, nullptr);
            }
            if (ds->crisp2dMod != VK_NULL_HANDLE && ds->DestroyShaderModule) {
                ds->DestroyShaderModule(device, ds->crisp2dMod, nullptr);
            }
            resetDeviceSlot(*ds);
        }
    }
    if (nextFn) nextFn(device, pAllocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_EnumerateInstanceLayerProperties(
    uint32_t* pPropertyCount, VkLayerProperties* pProperties
) {
    if (!pPropertyCount) return VK_ERROR_INITIALIZATION_FAILED;
    if (!pProperties) { *pPropertyCount = 1u; return VK_SUCCESS; }
    if (*pPropertyCount < 1u) return VK_INCOMPLETE;
    *pPropertyCount = 1u;
    VkLayerProperties& lp = pProperties[0];
    memset(&lp, 0, sizeof(lp));
    strncpy(lp.layerName, "VK_LAYER_SF_vr_compositor", sizeof(lp.layerName) - 1);
    strncpy(lp.description, "Steam Frame Phase 4 Compositor-Fused Calm SGSRv1 + Ridge FXAA Layer", sizeof(lp.description) - 1);
    lp.specVersion = VK_API_VERSION_1_3;
    lp.implementationVersion = 1u;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_EnumerateInstanceExtensionProperties(
    const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* /*pProperties*/
) {
    if (pLayerName && strcmp(pLayerName, "VK_LAYER_SF_vr_compositor") == 0) {
        if (pPropertyCount) *pPropertyCount = 0u;
        return VK_SUCCESS;
    }
    return VK_ERROR_LAYER_NOT_PRESENT;
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_EnumerateDeviceLayerProperties(
    VkPhysicalDevice /*physicalDevice*/, uint32_t* pPropertyCount, VkLayerProperties* pProperties
) {
    return hook_EnumerateInstanceLayerProperties(pPropertyCount, pProperties);
}

static VKAPI_ATTR VkResult VKAPI_CALL hook_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice, const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* pProperties
) {
    if (pLayerName && strcmp(pLayerName, "VK_LAYER_SF_vr_compositor") == 0) {
        if (pPropertyCount) *pPropertyCount = 0u;
        return VK_SUCCESS;
    }
    InstanceSlot* inst = nullptr;
    {
        LockGuard lk(gLock);
        inst = findInstance(physicalDevice);
    }
    if (inst && inst->EnumDevExts) {
        return inst->EnumDevExts(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }
    return VK_ERROR_LAYER_NOT_PRESENT;
}

} // namespace

extern "C" {

__attribute__((visibility("default"))) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
sf_comp_GetDeviceProcAddr(VkDevice device, const char* pName) {
    if (!pName) return nullptr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&sf_comp_GetDeviceProcAddr);
    if (strcmp(pName, "vkDestroyDevice") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&hook_DestroyDevice);

    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    bool active = false;
    if (device == VK_NULL_HANDLE) {
        active = detectTargetCompositorProcess();
    } else {
        LockGuard lk(gLock);
        DeviceSlot* ds = findDevice(device);
        if (ds) {
            gdpa = ds->gdpa;
            active = ds->active;
        }
    }

    // Zero runtime interception on non-compositor processes!
    if (active) {
        if (strcmp(pName, "vkCreateShaderModule") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_CreateShaderModule);
        if (strcmp(pName, "vkDestroyShaderModule") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_DestroyShaderModule);
        if (strcmp(pName, "vkCreateGraphicsPipelines") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_CreateGraphicsPipelines);
        if (strcmp(pName, "vkDestroyPipeline") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_DestroyPipeline);
        if (strcmp(pName, "vkCmdBindPipeline") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_CmdBindPipeline);
    }
    return gdpa ? gdpa(device, pName) : nullptr;
}

__attribute__((visibility("default"))) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
sf_comp_GetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) return nullptr;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&sf_comp_GetInstanceProcAddr);
    if (strcmp(pName, "vkCreateInstance") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&hook_CreateInstance);
    if (strcmp(pName, "vkDestroyInstance") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&hook_DestroyInstance);
    if (strcmp(pName, "vkCreateDevice") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&hook_CreateDevice);
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&hook_EnumerateInstanceLayerProperties);
    if (strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&hook_EnumerateInstanceExtensionProperties);
    if (strcmp(pName, "vkEnumerateDeviceLayerProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&hook_EnumerateDeviceLayerProperties);
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&hook_EnumerateDeviceExtensionProperties);
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&sf_comp_GetDeviceProcAddr);

    PFN_vkGetInstanceProcAddr gipa = nullptr;
    bool active = false;
    {
        LockGuard lk(gLock);
        InstanceSlot* is = findInstance(instance);
        if (is) {
            gipa = is->gipa;
            active = is->active;
        }
    }
    if (active) {
        if (strcmp(pName, "vkDestroyDevice") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_DestroyDevice);
        if (strcmp(pName, "vkCreateShaderModule") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_CreateShaderModule);
        if (strcmp(pName, "vkDestroyShaderModule") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_DestroyShaderModule);
        if (strcmp(pName, "vkCreateGraphicsPipelines") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_CreateGraphicsPipelines);
        if (strcmp(pName, "vkDestroyPipeline") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_DestroyPipeline);
        if (strcmp(pName, "vkCmdBindPipeline") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(&hook_CmdBindPipeline);
    }
    return gipa ? gipa(instance, pName) : nullptr;
}

__attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion > 2u) {
        pVersionStruct->loaderLayerInterfaceVersion = 2u;
    }
    pVersionStruct->pfnGetInstanceProcAddr = &sf_comp_GetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr   = &sf_comp_GetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

} // extern "C"
