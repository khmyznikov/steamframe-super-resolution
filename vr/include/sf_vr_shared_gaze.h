// Lock-free in-process eye-gaze & eye-target handoff from libsf_vr_openvr_upscale.so /
// libXrApiLayer_SF_vr_upscale.so -> libVkLayer_SF_vr_msrtss.so & VK_LAYER_SF_vr_scene_vrs.
// Shared objects live in the same Linux/Proton game process; pointer is exported via SF_VR_GAZE_ADDR.
#pragma once

#include <stdint.h>

static constexpr uint32_t kSfVrSharedGazeMagic      = 0x5346475Au; // 'SFGZ'
static constexpr uint32_t kSfVrSharedGazeVersion    = 3u;
static constexpr uint64_t kSfVrSharedGazeMaxStaleNs = 250000000ULL; // 250 ms

enum SfVrSharedGazeFlags : uint8_t {
    SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL = 1u << 0, // Calibration uncertain -> force 1x1 neutral VRS
    SF_VR_SHARED_GAZE_FLAG_SBS_ATLAS     = 1u << 1, // Game submits a single Side-by-Side 2*W x H stereo texture
};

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
};
