// Lock-free in-process eye-gaze & eye-target handoff from libsf_vr_openvr_upscale.so /
// libXrApiLayer_SF_vr_upscale.so -> libVkLayer_SF_vr_msrtss.so & VK_LAYER_SF_vr_scene_vrs.
// Shared objects live in the same Linux/Proton game process; pointer is exported via SF_VR_GAZE_ADDR.
#pragma once

#include <stdint.h>

static constexpr uint32_t kSfVrSharedGazeMagic      = 0x5346475Au; // 'SFGZ'
static constexpr uint32_t kSfVrSharedGazeVersion    = 3u;
static constexpr uint64_t kSfVrSharedGazeMaxStaleNs = 250000000ULL; // 250 ms

enum SfVrSharedGazeFlags : uint8_t {
    SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL    = 1u << 0, // Calibration uncertain -> force 1x1 neutral VRS
    SF_VR_SHARED_GAZE_FLAG_SBS_ATLAS        = 1u << 1, // Game submits a single Side-by-Side 2*W x H stereo texture
    SF_VR_SHARED_GAZE_FLAG_SUBMIT_BOTTOM_UP = 1u << 2, // Submitted swapchain VkImage has row 0 at bottom (vFlipped)
};

static constexpr uint32_t kSfVrSharedGazeRingSlots  = 8u;

struct SfVrSharedGazeState {
    uint32_t          magic;
    volatile uint32_t seq;            // seqlock: odd during write, even when consistent
    float             srcUvX[2];      // VkImage eye-subrect X [0..1] (accounts for uFlipped)
    float             srcUvY[2];      // VkImage eye-subrect Y [0..1] (accounts for vFlipped)
    float             roiRadiusFrac;  // Foveal outer radius / eyeInW (clamped [0.12..0.75])
    uint8_t           eyeTrackActive; // 1 when live/synthetic gaze is steering ROI, else 0
    uint8_t           eyeTrackHwValid;// 1 when trusted/hw eye-tracking returned valid gaze
    uint8_t           version;        // kSfVrSharedGazeVersion (2 or 3)
    uint8_t           flags;          // SfVrSharedGazeFlags (v3; 0 in v2)
    uint64_t          sampleMonoNs;   // CLOCK_MONOTONIC timestamp in nanoseconds
    // v3 fields (valid when version >= 3):
    uint16_t          eyeRenderW;     // Recommended/submitted per-eye render width (px)
    uint16_t          eyeRenderH;     // Recommended/submitted per-eye render height (px)
    uint32_t          frameIndex;     // Monotonic VR frame counter (WaitGetPoses / xrEndFrame)
    uint64_t          submitImg[2];   // Last submitted VkImage handle for Left (0) and Right (1) eye
    uint64_t          submitRingImgs[kSfVrSharedGazeRingSlots]; // Active swapchain ring VkImage handles (all ring buffers!)
};

// Formats `<pid>:0x<hex_addr>` into `outBuf` (freestanding, zero libc printf/strtoull needed).
static inline void sfFormatVrSharedGazeEnv(char outBuf[48], int currentPid, const SfVrSharedGazeState* ptr) {
    if (!outBuf) return;
    if (currentPid <= 0 || !ptr) {
        outBuf[0] = '\0';
        return;
    }
    unsigned int p = static_cast<unsigned int>(currentPid);
    char dec[16] = {};
    int dn = 0;
    while (p > 0u && dn < 15) {
        dec[dn++] = static_cast<char>('0' + (p % 10u));
        p /= 10u;
    }
    int pos = 0;
    while (dn > 0) outBuf[pos++] = dec[--dn];
    outBuf[pos++] = ':';
    outBuf[pos++] = '0';
    outBuf[pos++] = 'x';
    uintptr_t u = reinterpret_cast<uintptr_t>(ptr);
    char hex[20] = {};
    int hn = 0;
    if (u == 0u) {
        hex[hn++] = '0';
    } else {
        while (u > 0u && hn < 18) {
            unsigned int nib = static_cast<unsigned int>(u & 0xFu);
            hex[hn++] = static_cast<char>(nib < 10u ? ('0' + nib) : ('a' + (nib - 10u)));
            u >>= 4u;
        }
    }
    while (hn > 0) outBuf[pos++] = hex[--hn];
    outBuf[pos] = '\0';
}

// Parses `<pid>:0x<hex_addr>` and strictly rejects any empty, unprefixed, or foreign-PID string BEFORE
// dereferencing the candidate pointer (prevents child processes from reading inherited parent addresses).
static inline const SfVrSharedGazeState* sfParseVrSharedGazeEnv(const char* s, int currentPid) {
    if (!s || !s[0] || currentPid <= 0) return nullptr;
    unsigned long long pidAcc = 0ULL;
    int pidDigits = 0;
    while (*s >= '0' && *s <= '9') {
        pidAcc = pidAcc * 10ULL + static_cast<unsigned long long>(*s - '0');
        if (pidAcc > 0x7fffffffULL) return nullptr;
        ++pidDigits;
        ++s;
    }
    if (pidDigits == 0 || *s != ':' || static_cast<int>(pidAcc) != currentPid) return nullptr;
    ++s;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    else return nullptr;
    uintptr_t addr = 0u;
    int hexDigits = 0;
    while (*s) {
        unsigned int d = 0u;
        if (*s >= '0' && *s <= '9') d = static_cast<unsigned int>(*s - '0');
        else if (*s >= 'a' && *s <= 'f') d = static_cast<unsigned int>(10 + (*s - 'a'));
        else if (*s >= 'A' && *s <= 'F') d = static_cast<unsigned int>(10 + (*s - 'A'));
        else return nullptr;
        addr = (addr << 4u) | static_cast<uintptr_t>(d);
        ++hexDigits;
        if (hexDigits > static_cast<int>(sizeof(uintptr_t) * 2u)) return nullptr;
        ++s;
    }
    if (hexDigits == 0 || addr == 0u || (addr & (alignof(SfVrSharedGazeState) - 1u)) != 0u) return nullptr;
    const auto* cand = reinterpret_cast<const SfVrSharedGazeState*>(addr);
    return (cand->magic == kSfVrSharedGazeMagic) ? cand : nullptr;
}

// Begins a single-writer seqlock update (caller must already serialize concurrent writers).
// Pairing `fetch_add(ACQ_REL)` with an explicit `RELEASE` fence establishes a portable C++11
// fence-to-fence happens-before edge whenever a reader's `ACQUIRE` fence observes any new relaxed store.
static inline void sfBeginVrSharedGazeWrite(SfVrSharedGazeState& s) {
    __atomic_fetch_add(&s.seq, 1u, __ATOMIC_ACQ_REL);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void sfEndVrSharedGazeWrite(SfVrSharedGazeState& s) {
    __atomic_fetch_add(&s.seq, 1u, __ATOMIC_RELEASE);
}

struct SfVrSharedGazeMetaSnapshot {
    uint16_t eyeRenderW   = 0u;
    uint16_t eyeRenderH   = 0u;
    uint32_t frameIndex   = 0u;
    uint8_t  flags        = 0u;
    uint64_t submitImg[2] = {0ULL, 0ULL};
    uint64_t submitRingImgs[kSfVrSharedGazeRingSlots] = {};
};

static inline bool sfIsImgInVrSubmitRing(const SfVrSharedGazeMetaSnapshot& m, uint64_t imgKey) {
    if (imgKey == 0ULL) return false;
    if (imgKey == m.submitImg[0] || imgKey == m.submitImg[1]) return true;
    for (uint32_t i = 0u; i < kSfVrSharedGazeRingSlots; ++i) {
        if (m.submitRingImgs[i] == imgKey) return true;
    }
    return false;
}

// Reads a coherent v3 `(eyeRenderW, eyeRenderH, frameIndex, flags, submitImg[0..1], submitRingImgs[0..7])` snapshot under the seqlock.
static inline bool sfReadVrSharedGazeMeta(const SfVrSharedGazeState* sh, SfVrSharedGazeMetaSnapshot& out) {
    if (!sh) return false;
    for (int spin = 0; spin < 4; ++spin) {
        uint32_t s0 = __atomic_load_n(&sh->seq, __ATOMIC_ACQUIRE);
        if ((s0 & 1u) != 0u) continue;
        uint8_t  ver = __atomic_load_n(&sh->version, __ATOMIC_RELAXED);
        uint8_t  flg = __atomic_load_n(&sh->flags, __ATOMIC_RELAXED);
        uint16_t ew  = 0u, eh = 0u;
        uint32_t fi  = 0u;
        uint64_t im0 = 0ULL, im1 = 0ULL;
        uint64_t ring[kSfVrSharedGazeRingSlots] = {};
        if (ver >= 3u) {
            ew  = __atomic_load_n(&sh->eyeRenderW, __ATOMIC_RELAXED);
            eh  = __atomic_load_n(&sh->eyeRenderH, __ATOMIC_RELAXED);
            fi  = __atomic_load_n(&sh->frameIndex, __ATOMIC_RELAXED);
            im0 = __atomic_load_n(&sh->submitImg[0], __ATOMIC_RELAXED);
            im1 = __atomic_load_n(&sh->submitImg[1], __ATOMIC_RELAXED);
            for (uint32_t i = 0u; i < kSfVrSharedGazeRingSlots; ++i) {
                ring[i] = __atomic_load_n(&sh->submitRingImgs[i], __ATOMIC_RELAXED);
            }
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s1 = __atomic_load_n(&sh->seq, __ATOMIC_RELAXED);
        if (s0 == s1 && s0 != 0u) {
            if (ver < 3u) return false;
            out.eyeRenderW   = ew;
            out.eyeRenderH   = eh;
            out.frameIndex   = fi;
            out.flags        = flg;
            out.submitImg[0] = im0;
            out.submitImg[1] = im1;
            for (uint32_t i = 0u; i < kSfVrSharedGazeRingSlots; ++i) {
                out.submitRingImgs[i] = ring[i];
            }
            return true;
        }
    }
    return false;
}

