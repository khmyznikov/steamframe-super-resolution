// Versioned 192-byte lock-free shared-memory session & gaze contract for VK_LAYER_SF_vr_flat_vrs.
// Must remain 100% freestanding / Android Bionic -nostdinc clean (no STL, no libc file I/O).
#pragma once

#include <stddef.h>
#include <stdint.h>

static constexpr uint32_t kSfTheaterGazeMagic        = 0x53465447u; // 'SFTG'
static constexpr uint16_t kSfTheaterGazeVersion      = 1u;
static constexpr uint16_t kSfTheaterGazeSize         = 192u;
static constexpr uint64_t kSfTheaterDefaultStaleNs   = 40000000ULL;  // 40 ms stale gaze cutoff
static constexpr uint64_t kSfTheaterMaxFutureSkewNs  = 250000000ULL; // 250 ms future skew guard

static constexpr const char* kSfEnvEnableFlatVrs     = "SF_VR_ENABLE_FLAT_VRS";
static constexpr const char* kSfEnvDisableFlatVrs    = "SF_VR_DISABLE_FLAT_VRS";
static constexpr const char* kSfEnvFlatAppId         = "SF_VR_FLAT_APPID";
static constexpr const char* kSfEnvFlatDir           = "SF_VR_FLAT_DIR";

enum SfTheaterGazeFlags : uint32_t {
    SF_THEATER_FLAG_ENABLED            = 1u << 0,
    SF_THEATER_FLAG_GAZE_VALID         = 1u << 1,
    SF_THEATER_FLAG_POSE_VALID         = 1u << 2,
    SF_THEATER_FLAG_OVERLAY_VISIBLE    = 1u << 3,
    SF_THEATER_FLAG_MAPPING_VALID      = 1u << 4,
    SF_THEATER_FLAG_SESSION_AUTHORIZED = 1u << 5,
    SF_THEATER_FLAG_SYNTHETIC_TEST     = 1u << 6,
};

static constexpr uint32_t kSfTheaterRequiredActiveFlags =
    SF_THEATER_FLAG_ENABLED |
    SF_THEATER_FLAG_GAZE_VALID |
    SF_THEATER_FLAG_POSE_VALID |
    SF_THEATER_FLAG_OVERLAY_VISIBLE |
    SF_THEATER_FLAG_MAPPING_VALID |
    SF_THEATER_FLAG_SESSION_AUTHORIZED;

struct alignas(8) SfTheaterGazePacket {
    uint32_t magic;                //   0: kSfTheaterGazeMagic
    uint16_t version;              //   4: kSfTheaterGazeVersion
    uint16_t size;                 //   6: sizeof(SfTheaterGazePacket) == 192
    uint64_t sequence;             //   8: odd = write in progress, even = coherent snapshot
    uint64_t sessionNonce;         //  16: matches session_<pid>_<nonce>.json
    uint64_t sampleMonoNs;         //  24: CLOCK_MONOTONIC timestamp of eye sample
    uint32_t appid;                //  32: Steam AppID
    uint32_t flags;                //  36: SfTheaterGazeFlags bitmask
    uint32_t renderWidth;          //  40: validated swapchain/scene width
    uint32_t renderHeight;         //  44: validated swapchain/scene height
    uint64_t swapchainGeneration;  //  48: matches layer's active swapchain generation
    float    gazeUV[2];            //  56: Vulkan game UV [0..1] (top-left origin)
    float    eyeOrigin[3];         //  64: Cyclopean eye origin in standing space (m)
    float    gazeDirection[3];     //  76: Normalized 3D gaze ray in standing space
    float    screenOrigin[3];      //  88: P(0,0) of anchored screen plane in standing space
    float    screenAxisU[3];       // 100: +u physical tangent vector (widthMeters)
    float    screenAxisV[3];       // 112: +v_game physical tangent vector (top->bottom, heightMeters)
    float    cosFovea;             // 124: cos(foveaHalfAngle + margin)
    float    cosMid;               // 128: cos(midHalfAngle + margin)
    float    contentRect[4];       // 132: {u0, v0, u1, v1} active game sub-rect in [0..1]
    uint32_t configGeneration;     // 148: monotonic live.ini generation
    uint32_t mappingGeneration;    // 152: monotonic overlay geometry generation
    uint32_t maxFragmentSize;      // 156: 2 (default 2x2) or 4 (experimental 4x4)
    uint8_t  reserved[32];         // 160..191
};

static_assert(sizeof(SfTheaterGazePacket) == 192, "SfTheaterGazePacket must be 192 bytes");
static_assert(offsetof(SfTheaterGazePacket, magic) == 0, "offset magic");
static_assert(offsetof(SfTheaterGazePacket, version) == 4, "offset version");
static_assert(offsetof(SfTheaterGazePacket, size) == 6, "offset size");
static_assert(offsetof(SfTheaterGazePacket, sequence) == 8, "offset sequence");
static_assert(offsetof(SfTheaterGazePacket, sessionNonce) == 16, "offset sessionNonce");
static_assert(offsetof(SfTheaterGazePacket, sampleMonoNs) == 24, "offset sampleMonoNs");
static_assert(offsetof(SfTheaterGazePacket, appid) == 32, "offset appid");
static_assert(offsetof(SfTheaterGazePacket, flags) == 36, "offset flags");
static_assert(offsetof(SfTheaterGazePacket, renderWidth) == 40, "offset renderWidth");
static_assert(offsetof(SfTheaterGazePacket, renderHeight) == 44, "offset renderHeight");
static_assert(offsetof(SfTheaterGazePacket, swapchainGeneration) == 48, "offset swapchainGeneration");
static_assert(offsetof(SfTheaterGazePacket, gazeUV) == 56, "offset gazeUV");
static_assert(offsetof(SfTheaterGazePacket, eyeOrigin) == 64, "offset eyeOrigin");
static_assert(offsetof(SfTheaterGazePacket, gazeDirection) == 76, "offset gazeDirection");
static_assert(offsetof(SfTheaterGazePacket, screenOrigin) == 88, "offset screenOrigin");
static_assert(offsetof(SfTheaterGazePacket, screenAxisU) == 100, "offset screenAxisU");
static_assert(offsetof(SfTheaterGazePacket, screenAxisV) == 112, "offset screenAxisV");
static_assert(offsetof(SfTheaterGazePacket, cosFovea) == 124, "offset cosFovea");
static_assert(offsetof(SfTheaterGazePacket, cosMid) == 128, "offset cosMid");
static_assert(offsetof(SfTheaterGazePacket, contentRect) == 132, "offset contentRect");
static_assert(offsetof(SfTheaterGazePacket, configGeneration) == 148, "offset configGeneration");
static_assert(offsetof(SfTheaterGazePacket, mappingGeneration) == 152, "offset mappingGeneration");
static_assert(offsetof(SfTheaterGazePacket, maxFragmentSize) == 156, "offset maxFragmentSize");
static_assert(offsetof(SfTheaterGazePacket, reserved) == 160, "offset reserved");

// Single-writer lock-free ARM64 seqlock write using 64-bit relaxed atomic payload words.
static inline void sfWriteTheaterGazePacket(SfTheaterGazePacket* shm, const SfTheaterGazePacket& src) {
    if (!shm) return;
    uint64_t prevSeq = __atomic_load_n(&shm->sequence, __ATOMIC_RELAXED);
    uint64_t oddSeq = (prevSeq & ~1ULL) + 1ULL;
    __atomic_store_n(&shm->sequence, oddSeq, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);

    // Copy header word 0 (magic/version/size) and words 2..23 (bytes 16..191) via 64-bit relaxed atomics.
    auto* dstWords = reinterpret_cast<uint64_t*>(shm);
    const auto* srcWords = reinterpret_cast<const uint64_t*>(&src);
    __atomic_store_n(&dstWords[0], srcWords[0], __ATOMIC_RELAXED);
    for (size_t w = 2u; w < sizeof(SfTheaterGazePacket) / sizeof(uint64_t); ++w) {
        __atomic_store_n(&dstWords[w], srcWords[w], __ATOMIC_RELAXED);
    }

    __atomic_store_n(&shm->sequence, oddSeq + 1ULL, __ATOMIC_RELEASE);
}

// Bounded lock-free seqlock snapshot reader (zero syscalls, <= 4 retries).
static inline bool sfReadTheaterGazePacket(const SfTheaterGazePacket* shm, SfTheaterGazePacket& out) {
    if (!shm) return false;
    const auto* srcWords = reinterpret_cast<const uint64_t*>(shm);
    auto* dstWords = reinterpret_cast<uint64_t*>(&out);
    for (int attempt = 0; attempt < 4; ++attempt) {
        uint64_t s1 = __atomic_load_n(&shm->sequence, __ATOMIC_ACQUIRE);
        if ((s1 & 1ULL) != 0ULL || s1 == 0ULL) continue;
        dstWords[0] = __atomic_load_n(&srcWords[0], __ATOMIC_RELAXED);
        dstWords[1] = s1;
        for (size_t w = 2u; w < sizeof(SfTheaterGazePacket) / sizeof(uint64_t); ++w) {
            dstWords[w] = __atomic_load_n(&srcWords[w], __ATOMIC_RELAXED);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint64_t s2 = __atomic_load_n(&shm->sequence, __ATOMIC_ACQUIRE);
        if (s1 == s2) return true;
    }
    return false;
}

static inline bool sfFiniteVec(const float* v, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (!__builtin_isfinite(v[i])) return false;
    }
    return true;
}

// Strict fail-closed validation before any VRS map is allowed to emit non-1x1 shading rates.
static inline bool sfValidateTheaterGazePacket(
    const SfTheaterGazePacket& pkt,
    uint64_t expectedNonce,
    uint32_t expectedAppId,
    uint32_t expectedW,
    uint32_t expectedH,
    uint64_t expectedSwapchainGen,
    uint64_t nowMonoNs,
    uint64_t maxStaleNs = kSfTheaterDefaultStaleNs
) {
    if (pkt.magic != kSfTheaterGazeMagic ||
        pkt.version != kSfTheaterGazeVersion ||
        pkt.size != kSfTheaterGazeSize) {
        return false;
    }
    if (expectedNonce != 0ULL && pkt.sessionNonce != expectedNonce) return false;
    if (expectedAppId != 0u && pkt.appid != expectedAppId) return false;
    if ((pkt.flags & kSfTheaterRequiredActiveFlags) != kSfTheaterRequiredActiveFlags) return false;
    if (expectedW != 0u && pkt.renderWidth != expectedW) return false;
    if (expectedH != 0u && pkt.renderHeight != expectedH) return false;
    if (expectedSwapchainGen != 0ULL && pkt.swapchainGeneration != expectedSwapchainGen) return false;

    if (pkt.sampleMonoNs == 0ULL || pkt.sampleMonoNs > nowMonoNs + kSfTheaterMaxFutureSkewNs) {
        return false;
    }
    if (nowMonoNs > pkt.sampleMonoNs && (nowMonoNs - pkt.sampleMonoNs) > maxStaleNs) {
        return false;
    }
    if (!sfFiniteVec(pkt.gazeUV, 2) ||
        !sfFiniteVec(pkt.eyeOrigin, 3) ||
        !sfFiniteVec(pkt.gazeDirection, 3) ||
        !sfFiniteVec(pkt.screenOrigin, 3) ||
        !sfFiniteVec(pkt.screenAxisU, 3) ||
        !sfFiniteVec(pkt.screenAxisV, 3) ||
        !sfFiniteVec(pkt.contentRect, 4) ||
        !__builtin_isfinite(pkt.cosFovea) ||
        !__builtin_isfinite(pkt.cosMid)) {
        return false;
    }
    // Allow off-screen gaze UVs up to [-6, +7] so glancing past the Theater TV bezel smoothly tapers
    // foveal coverage down to 0% 1x1 instead of snapping to a 100%-1x1 GPU spike!
    if (pkt.gazeUV[0] < -6.0f || pkt.gazeUV[0] > 7.0f ||
        pkt.gazeUV[1] < -6.0f || pkt.gazeUV[1] > 7.0f) {
        return false;
    }
    float dirLen2 = pkt.gazeDirection[0] * pkt.gazeDirection[0] +
                    pkt.gazeDirection[1] * pkt.gazeDirection[1] +
                    pkt.gazeDirection[2] * pkt.gazeDirection[2];
    if (dirLen2 < 0.90f || dirLen2 > 1.10f) return false;

    float uLen2 = pkt.screenAxisU[0] * pkt.screenAxisU[0] +
                  pkt.screenAxisU[1] * pkt.screenAxisU[1] +
                  pkt.screenAxisU[2] * pkt.screenAxisU[2];
    float vLen2 = pkt.screenAxisV[0] * pkt.screenAxisV[0] +
                  pkt.screenAxisV[1] * pkt.screenAxisV[1] +
                  pkt.screenAxisV[2] * pkt.screenAxisV[2];
    if (uLen2 < 0.0025f || vLen2 < 0.0025f) return false;
    if (pkt.cosFovea <= 0.1f || pkt.cosFovea > 1.0f) return false;
    return true;
}
