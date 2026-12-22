// Lock-free in-process eye-gaze handoff from libsf_vr_openvr_upscale.so -> libVkLayer_SF_vr_msrtss.so.
// Both shared objects live in the same Linux/Proton game process; pointer is exported via SF_VR_GAZE_ADDR.
#pragma once

#include <stdint.h>

static constexpr uint32_t kSfVrSharedGazeMagic     = 0x5346475Au; // 'SFGZ'
static constexpr uint32_t kSfVrSharedGazeVersion   = 2u;
static constexpr uint64_t kSfVrSharedGazeMaxStaleNs = 250000000ULL; // 250 ms

struct SfVrSharedGazeState {
    uint32_t          magic;
    volatile uint32_t seq;            // seqlock: odd during write, even when consistent
    float             srcUvX[2];      // VkImage eye-subrect X [0..1] (accounts for uFlipped)
    float             srcUvY[2];      // VkImage eye-subrect Y [0..1] (accounts for vFlipped)
    float             roiRadiusFrac;  // Foveal outer radius / eyeInW (clamped [0.12..0.75])
    uint8_t           eyeTrackActive; // 1 when live/synthetic gaze is steering ROI, else 0
    uint8_t           eyeTrackHwValid;// 1 when IVRSystem_026::GetEyeTrackedFoveationCenter returned true
    uint8_t           version;        // kSfVrSharedGazeVersion
    uint8_t           pad;
    uint64_t          sampleMonoNs;   // CLOCK_MONOTONIC timestamp in nanoseconds
};
