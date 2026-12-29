// Fail-closed, active-scene-scoped lease contract for VK_LAYER_SF_vr_compositor.
//
// Because SteamVR's vrcompositor is a single long-lived process serving SteamVR Home AND every game,
// VK_LAYER_SF_vr_compositor MUST NEVER read a static global INI file that stays active across games!
// Instead, sf_vr_hud --service publishes an atomic 64-byte lease packet every ~500 ms ONLY while the
// currently active SteamVR scene AppID has both enabled=true and compfuse=1.
// If the active scene exits, switches to an unconfigured game, disables the mod, or sf_vr_hud crashes
// (heartbeat older than ttlNs), VK_LAYER_SF_vr_compositor fails closed to Valve's stock fsharp_vr_ps.spv.
#pragma once

#include <stddef.h>
#include <stdint.h>

static constexpr uint32_t kSfCompositorLeaseMagic        = 0x5346434Cu; // 'SFCL'
static constexpr uint32_t kSfCompositorLeaseVersion      = 1u;
static constexpr uint64_t kSfCompositorLeaseDefaultTtlNs = 2500000000ULL; // 2.5 s
static constexpr const char* kSfEnvCompositorLeaseFile   = "SF_VR_COMP_LEASE_FILE";

enum SfCompAlgo : uint8_t {
    SF_COMP_ALGO_CALM  = 0u, // Default Calm silhouette-damped SGSR v1 (+ optional Ridge FXAA) for HL2VR / realistic titles
    SF_COMP_ALGO_CRISP = 1u, // Full-RGB Crisp vector edge reconstruction (FXAA off) for geometric / stylized VR titles
};

struct SfCompositorLeasePacket {
    uint32_t magic;            // kSfCompositorLeaseMagic
    uint32_t version;          // kSfCompositorLeaseVersion
    uint64_t seq;              // Monotonic sequence number
    uint64_t heartbeatMonoNs;  // CLOCK_MONOTONIC timestamp in nanoseconds
    uint64_t ttlNs;            // Validity window in nanoseconds (clamped <= 10 s)
    uint32_t activeAppId;      // Active SteamVR scene AppID (must be != 0 when active)
    uint32_t scenePid;         // Active scene process ID (0 if unknown / synthetic test)
    uint8_t  compFuse;         // 1 = enable fsharp replacement, 0 = stock Valve fsharp
    uint8_t  fxaa;             // 1 = enable luma FXAA pre-filter (Calm mode only)
    uint8_t  hud;              // 1 = show foveal mesh contour indicator
    uint8_t  sharpTier;        // 0 = 0.35, 1 = 0.45, 2 = 0.60, 3 = 0.00 (passthru)
    uint8_t  isPassthru;       // 1 = passthru input (low-res buffer directly submitted)
    uint8_t  compAlgo;         // SfCompAlgo: 0 = Calm (default), 1 = Crisp
    uint8_t  reserved[18];
};

static_assert(sizeof(SfCompositorLeasePacket) == 64, "SfCompositorLeasePacket ABI mismatch");
static_assert(offsetof(SfCompositorLeasePacket, heartbeatMonoNs) == 16, "heartbeatMonoNs offset mismatch");
static_assert(offsetof(SfCompositorLeasePacket, activeAppId) == 32, "activeAppId offset mismatch");
static_assert(offsetof(SfCompositorLeasePacket, compFuse) == 40, "compFuse offset mismatch");
static_assert(offsetof(SfCompositorLeasePacket, compAlgo) == 45, "compAlgo offset mismatch");

// Packed atomic state word published by the background poller thread and read lock-free in vkCmdBindPipeline:
//   bit 0:    active (1 = replace Valve fsharp_vr_ps, 0 = stock passthrough)
//   bits 1-2: sharpTier (0..3)
//   bit 3:    fxaa
//   bit 4:    hud
//   bit 5:    isPassthru
//   bit 6:    compAlgo (0 = Calm, 1 = Crisp)
static inline uint32_t sfPackCompositorState(
    bool active, uint32_t sharpTier, bool fxaa, bool hud, bool isPassthru, uint32_t compAlgo = 0u
) {
    if (!active) return 0u;
    uint32_t tier = (sharpTier <= 3u) ? sharpTier : 1u;
    uint32_t effFxaa = (compAlgo == SF_COMP_ALGO_CRISP) ? 0u : (fxaa ? 1u : 0u);
    uint32_t variantIdx = tier | (effFxaa << 2u) | ((hud ? 1u : 0u) << 3u);
    return 1u |
           ((variantIdx & 0xFu) << 1u) |
           ((isPassthru ? 1u : 0u) << 5u) |
           (((compAlgo == SF_COMP_ALGO_CRISP) ? 1u : 0u) << 6u);
}

static inline bool sfUnpackCompositorState(
    uint32_t packed, uint32_t& outVariantIdx, bool& outIsPassthru, uint32_t* outCompAlgo = nullptr
) {
    if ((packed & 1u) == 0u) {
        outVariantIdx = 0u;
        outIsPassthru = false;
        if (outCompAlgo) *outCompAlgo = 0u;
        return false;
    }
    outVariantIdx = (packed >> 1u) & 0xFu;
    outIsPassthru = ((packed >> 5u) & 1u) != 0u;
    if (outCompAlgo) *outCompAlgo = (packed >> 6u) & 1u;
    return true;
}

static inline uint32_t sfSharpnessToTier(float sharpness, bool isPassthru) {
    if (isPassthru || sharpness < 0.05f) return 3u;
    if (sharpness < 0.40f) return 0u;
    if (sharpness < 0.525f) return 1u;
    return 2u;
}

static inline uint32_t sfEvaluateCompositorLease(const SfCompositorLeasePacket& pkt, uint64_t nowMonoNs) {
    if (pkt.magic != kSfCompositorLeaseMagic || pkt.version != kSfCompositorLeaseVersion) {
        return 0u;
    }
    if (pkt.compFuse == 0u || pkt.activeAppId == 0u) {
        return 0u;
    }
    uint64_t ttl = pkt.ttlNs;
    if (ttl == 0u) ttl = kSfCompositorLeaseDefaultTtlNs;
    if (ttl > 10000000000ULL) ttl = 10000000000ULL;
    // Reject future-skewed (>250 ms) or expired leases fail-closed.
    if (pkt.heartbeatMonoNs > nowMonoNs + 250000000ULL) {
        return 0u;
    }
    if (nowMonoNs > pkt.heartbeatMonoNs && (nowMonoNs - pkt.heartbeatMonoNs) > ttl) {
        return 0u;
    }
    bool isPt = (pkt.isPassthru != 0u) || (pkt.sharpTier == 3u);
    uint32_t tier = isPt ? 3u : ((pkt.sharpTier <= 3u) ? pkt.sharpTier : 1u);
    uint32_t algo = (pkt.compAlgo == SF_COMP_ALGO_CRISP) ? SF_COMP_ALGO_CRISP : SF_COMP_ALGO_CALM;
    return sfPackCompositorState(true, tier, pkt.fxaa != 0u, pkt.hud != 0u, isPt, algo);
}

// ---------------------------------------------------------------------------------------------
// Independent Fail-Closed Theater 2D Overlay Lease (`fsharp_2d_*.spv` in DrawOverlays)
// Published ONLY while a Flat/Theater game with `upscale != Stock` is actively running AND
// its `valve.steam.desktopgame.<appid>` overlay is visible (automatically revoked when the
// SteamVR Dashboard opens, Theater closes, the game exits, or TTL expires).

static constexpr uint32_t kSfTheaterCompLeaseMagic         = 0x5346544Cu; // 'SFTL'
static constexpr uint32_t kSfTheaterCompLeaseVersion       = 1u;
static constexpr const char* kSfEnvTheaterCompLeaseFile    = "SF_VR_THEATER_COMP_LEASE_FILE";

enum SfTheaterUpscaleMode : uint8_t {
    SF_THEATER_UPSCALE_STOCK = 0u, // Untouched Valve stock fsharp_2d_*.spv
    SF_THEATER_UPSCALE_CALM  = 1u, // Calm SGSR v1 (+ Ridge FXAA for <= 1440p)
    SF_THEATER_UPSCALE_CRISP = 2u, // Crisp RGB vector edge reconstruction
};

struct SfTheaterCompositorLeasePacket {
    uint32_t magic;            // kSfTheaterCompLeaseMagic ('SFTL')
    uint32_t version;          // kSfTheaterCompLeaseVersion (1)
    uint64_t seq;              // Monotonic sequence number
    uint64_t heartbeatMonoNs;  // CLOCK_MONOTONIC timestamp in nanoseconds
    uint64_t ttlNs;            // Validity window in nanoseconds (clamped <= 10 s)
    uint64_t sessionNonce;     // Active flat session nonce
    uint32_t activeAppId;      // Active Flat/Theater Steam AppID (must be != 0)
    uint32_t gamePid;          // Active game process ID (0 if synthetic test)
    uint16_t expectedTexW;     // Observed client/plane width (e.g. 1280, 1920, 2560)
    uint16_t expectedTexH;     // Observed client/plane height (e.g. 720, 1080, 1440)
    uint8_t  upscaleMode;      // SfTheaterUpscaleMode: 0=Stock, 1=Calm, 2=Crisp
    uint8_t  sharpTier;        // 0=Low (0.65x), 1=Med (1.00x), 2=High (1.40x)
    uint8_t  overlayVisible;   // 1 = Theater game overlay visible (Dashboard closed), 0 = hidden
    uint8_t  fxaa;             // 1 = enable Ridge FXAA pre-filter in Calm mode
    uint8_t  hud;              // 1 = draw foveal contour indicator when flat debug=1
    uint8_t  reserved[7];
};

static_assert(sizeof(SfTheaterCompositorLeasePacket) == 64, "SfTheaterCompositorLeasePacket ABI mismatch");
static_assert(offsetof(SfTheaterCompositorLeasePacket, sessionNonce) == 32, "sessionNonce offset mismatch");
static_assert(offsetof(SfTheaterCompositorLeasePacket, activeAppId) == 40, "activeAppId offset mismatch");
static_assert(offsetof(SfTheaterCompositorLeasePacket, upscaleMode) == 52, "upscaleMode offset mismatch");

// Packed Theater compositor state word:
//   bit 0:    active (1 = replace fsharp_2d_*.spv, 0 = stock Valve)
//   bits 1-2: sharpTier (0..2)
//   bit 3:    fxaa (Calm mode)
//   bit 4:    hud
//   bit 5:    algo (0 = Calm SGSR 1, 1 = Crisp)
static inline uint32_t sfPackTheaterCompositorState(
    bool active, uint32_t sharpTier, bool fxaa, bool hud, uint32_t compAlgo
) {
    if (!active) return 0u;
    uint32_t tier = (sharpTier <= 2u) ? sharpTier : 1u;
    uint32_t effFxaa = (compAlgo == SF_COMP_ALGO_CRISP) ? 0u : (fxaa ? 1u : 0u);
    return 1u |
           (tier << 1u) |
           (effFxaa << 3u) |
           ((hud ? 1u : 0u) << 4u) |
           (((compAlgo == SF_COMP_ALGO_CRISP) ? 1u : 0u) << 5u);
}

static inline bool sfUnpackTheaterCompositorState(
    uint32_t packed, uint32_t& outSharpTier, bool& outFxaa, bool& outHud, uint32_t& outCompAlgo
) {
    if ((packed & 1u) == 0u) {
        outSharpTier = 1u;
        outFxaa = false;
        outHud = false;
        outCompAlgo = 0u;
        return false;
    }
    outSharpTier = (packed >> 1u) & 3u;
    if (outSharpTier > 2u) outSharpTier = 1u;
    outFxaa = ((packed >> 3u) & 1u) != 0u;
    outHud = ((packed >> 4u) & 1u) != 0u;
    outCompAlgo = (packed >> 5u) & 1u;
    return true;
}

static inline uint32_t sfEvaluateTheaterCompositorLease(
    const SfTheaterCompositorLeasePacket& pkt, uint64_t nowMonoNs
) {
    if (pkt.magic != kSfTheaterCompLeaseMagic || pkt.version != kSfTheaterCompLeaseVersion) {
        return 0u;
    }
    if (pkt.activeAppId == 0u || pkt.overlayVisible == 0u ||
        (pkt.upscaleMode != SF_THEATER_UPSCALE_CALM && pkt.upscaleMode != SF_THEATER_UPSCALE_CRISP)) {
        return 0u;
    }
    uint64_t ttl = pkt.ttlNs;
    if (ttl == 0u) ttl = kSfCompositorLeaseDefaultTtlNs;
    if (ttl > 10000000000ULL) ttl = 10000000000ULL;
    if (pkt.heartbeatMonoNs > nowMonoNs + 250000000ULL) {
        return 0u;
    }
    if (nowMonoNs > pkt.heartbeatMonoNs && (nowMonoNs - pkt.heartbeatMonoNs) > ttl) {
        return 0u;
    }
    uint32_t algo = (pkt.upscaleMode == SF_THEATER_UPSCALE_CRISP) ? SF_COMP_ALGO_CRISP : SF_COMP_ALGO_CALM;
    uint32_t tier = (pkt.sharpTier <= 2u) ? pkt.sharpTier : 1u;
    return sfPackTheaterCompositorState(true, tier, pkt.fxaa != 0u, pkt.hud != 0u, algo);
}
