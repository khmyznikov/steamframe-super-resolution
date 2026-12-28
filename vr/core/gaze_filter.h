// Shared binocular VOR-safe eye-gaze filter + cross-process gaze broker packet.
// Used identically by:
//   - libsf_vr_openvr_upscale.so  (IVRSystem_026::GetEyeTrackedFoveationCenter slot 35)
//   - libXrApiLayer_SF_vr_upscale.so (XR_META_foveation_eye_tracked + cross-process broker fallback)
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "eye_geometry.h"

static constexpr uint32_t kSfGazeBrokerMagic        = 0x53464742u; // 'SFGB'
static constexpr uint32_t kSfGazeBrokerVersion      = 1u;
static constexpr uint64_t kSfGazeBrokerMaxStaleNs   = 100000000ULL; // 100 ms
static constexpr const char* kSfEnvGazeBrokerFile   = "SF_VR_GAZE_BROKER_FILE";

enum SfGazeBrokerFlags : uint8_t {
    SF_GAZE_BROKER_FLAG_TRUSTED_AUTHORITY = 1u << 0, // Written by SRL TrustedGazeAuthority (do not fall back to Valve runtime gaze when fresh)
    SF_GAZE_BROKER_FLAG_FORCE_NEUTRAL     = 1u << 1, // Confidence/source insufficient -> force full-quality neutral rendering immediately
    SF_GAZE_BROKER_FLAG_INDEPENDENT_RAW   = 1u << 2, // Sourced from Usercal-immune CDSP optical stream + SRL passive calibration
};

// Cross-process gaze broker packet written by sf_vr_hud --service into
// ~/.local/share/Steam/logs/sf-vr-openxr/gaze_broker.bin (/data/steamvr/logs/sf-vr-openxr/gaze_broker.bin in Lepton)
struct SfGazeBrokerPacket {
    uint32_t magic;               //  0: kSfGazeBrokerMagic
    uint32_t version;             //  4: kSfGazeBrokerVersion
    uint64_t seq;                 //  8: Monotonic sequence number (even when coherent)
    uint64_t sampleMonoNs;        // 16: Sensor exposure (or broker) CLOCK_MONOTONIC timestamp in ns
    float    leftNdc[2];          // 24: [-1..1] clip NDC (+X right, +Y up)
    float    rightNdc[2];         // 32: [-1..1] clip NDC (+X right, +Y up)
    uint8_t  hwValid;             // 40: 1 when trusted gaze is valid for foveation
    uint8_t  brokerFlags;         // 41: SfGazeBrokerFlags bitmask
    uint8_t  calibEpochLo;        // 42: Low 8 bits of calibration epoch (resets velocity/filter state on change)
    uint8_t  confidencePct;       // 43: 0..100 confidence estimate
    float    protectionMarginDeg; // 44: Extra foveal protection margin in degrees (>= 0.0f)
};
static_assert(sizeof(SfGazeBrokerPacket) == 48, "SfGazeBrokerPacket ABI mismatch");
static_assert(offsetof(SfGazeBrokerPacket, hwValid) == 40, "offset hwValid");
static_assert(offsetof(SfGazeBrokerPacket, brokerFlags) == 41, "offset brokerFlags");
static_assert(offsetof(SfGazeBrokerPacket, protectionMarginDeg) == 44, "offset protectionMarginDeg");

struct SfStereoGazeFilter {
    bool    hwValid             = false;
    bool    active              = false;
    bool    hasFiltGaze         = false;
    uint8_t lastCalibEpoch      = 0u;
    int32_t blinkHoldFrames     = 0;
    float   gazeNdc[2][2]       = {{0.0f, 0.0f}, {0.0f, 0.0f}};
    float   curHeadTanX[2]      = {0.0f, 0.0f};
    float   curHeadTanY[2]      = {0.0f, 0.0f};
    float   prevHeadTanX[2]     = {0.0f, 0.0f};
    float   prevHeadTanY[2]     = {0.0f, 0.0f};
    float   filtCycHeadTanX     = 0.0f;
    float   filtCycHeadTanY     = 0.0f;

    void resetToCenter() {
        hwValid = false;
        active = false;
        hasFiltGaze = false;
        blinkHoldFrames = 0;
        for (int e = 0; e < 2; e++) {
            gazeNdc[e][0] = gazeNdc[e][1] = 0.0f;
            curHeadTanX[e] = curHeadTanY[e] = 0.0f;
            prevHeadTanX[e] = prevHeadTanY[e] = 0.0f;
        }
        filtCycHeadTanX = filtCycHeadTanY = 0.0f;
    }

    // Immediate non-blink invalidation (e.g. FORCE_NEUTRAL or discontinuous calibration epoch):
    // bypasses the 18-frame blink hold so uncertain calibration never lingers!
    void invalidateImmediate() {
        hwValid = false;
        active = false;
        hasFiltGaze = false;
        blinkHoldFrames = 0;
    }

    void noteBrokerEpoch(uint8_t epochLo, bool forceNeutral = false) {
        if (forceNeutral) {
            invalidateImmediate();
            lastCalibEpoch = epochLo;
            return;
        }
        if (epochLo != lastCalibEpoch) {
            lastCalibEpoch = epochLo;
            hasFiltGaze = false;
            blinkHoldFrames = 0;
        }
    }

    static inline bool isValidNdcPair(float lx, float ly, float rx, float ry) {
        return __builtin_isfinite(lx) && __builtin_isfinite(ly) &&
               __builtin_isfinite(rx) && __builtin_isfinite(ry) &&
               __builtin_fabsf(lx) <= 1.5f && __builtin_fabsf(ly) <= 1.5f &&
               __builtin_fabsf(rx) <= 1.5f && __builtin_fabsf(ry) <= 1.5f;
    }

    // Updates stereo gaze state for the current frame.
    // eyeTrackMode: 0 = disabled (locked center), 1 = live hardware/broker, 2 = synthetic override
    void updateFrame(
        int32_t eyeTrackMode,
        bool rawHwOk, const float rawLeftNdc[2], const float rawRightNdc[2],
        float synthX, float synthY,
        const SfEyeGeometry eyeGeom[2]
    ) {
        for (int e = 0; e < 2; e++) {
            prevHeadTanX[e] = curHeadTanX[e];
            prevHeadTanY[e] = curHeadTanY[e];
        }

        if (eyeTrackMode <= 0) {
            hwValid = false;
            active = false;
            hasFiltGaze = false;
            blinkHoldFrames = 0;
            curHeadTanX[0] = curHeadTanX[1] = 0.0f;
            curHeadTanY[0] = curHeadTanY[1] = 0.0f;
            filtCycHeadTanX = filtCycHeadTanY = 0.0f;
            return;
        }

        if (eyeTrackMode == 2) {
            float sx = __builtin_fmaxf(-1.0f, __builtin_fminf(1.0f, synthX));
            float sy = __builtin_fmaxf(-1.0f, __builtin_fminf(1.0f, synthY));
            gazeNdc[0][0] = sx; gazeNdc[0][1] = sy;
            gazeNdc[1][0] = sx; gazeNdc[1][1] = sy;
            hwValid = true;
            active = true;
            blinkHoldFrames = 18;
        } else {
            bool ok = rawHwOk && rawLeftNdc && rawRightNdc &&
                      isValidNdcPair(rawLeftNdc[0], rawLeftNdc[1], rawRightNdc[0], rawRightNdc[1]);
            hwValid = ok;
            if (ok) {
                gazeNdc[0][0] = rawLeftNdc[0];  gazeNdc[0][1] = rawLeftNdc[1];
                gazeNdc[1][0] = rawRightNdc[0]; gazeNdc[1][1] = rawRightNdc[1];
                active = true;
                blinkHoldFrames = 18;
            } else if (blinkHoldFrames > 0) {
                blinkHoldFrames--;
                active = true;
            } else {
                // Intentionally freeze curHeadTanX/Y in place on extended blink/dropout rather than
                // decaying toward (0,0), avoiding involuntary foveal ROI drift-and-snap!
                active = false;
                return;
            }
        }

        float rawHx[2] = {0.0f, 0.0f};
        float rawHy[2] = {0.0f, 0.0f};
        for (int e = 0; e < 2; e++) {
            const SfEyeGeometry& eg = eyeGeom[e];
            float spanX = (eg.tanR - eg.tanL > 1e-3f) ? (eg.tanR - eg.tanL) : 2.0f;
            float spanY = (eg.tanU - eg.tanD > 1e-3f) ? (eg.tanU - eg.tanD) : 2.0f;
            float nx = __builtin_fmaxf(-1.0f, __builtin_fminf(1.0f, gazeNdc[e][0]));
            float ny = __builtin_fmaxf(-1.0f, __builtin_fminf(1.0f, gazeNdc[e][1]));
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
        // Dampens sub-pixel CDSP sensor noise (alpha=0.55 near 0) while reaching 1.0 by ~0.35 deg (0.006 rad).
        float cycX = 0.5f * (rawHx[0] + rawHx[1]);
        float cycY = 0.5f * (rawHy[0] + rawHy[1]);
        float dx0 = rawHx[0] - curHeadTanX[0], dy0 = rawHy[0] - curHeadTanY[0];
        float dx1 = rawHx[1] - curHeadTanX[1], dy1 = rawHy[1] - curHeadTanY[1];
        float dxc = cycX - filtCycHeadTanX,    dyc = cycY - filtCycHeadTanY;
        float d0 = __builtin_sqrtf(dx0 * dx0 + dy0 * dy0);
        float d1 = __builtin_sqrtf(dx1 * dx1 + dy1 * dy1);
        float dc = __builtin_sqrtf(dxc * dxc + dyc * dyc);
        float maxDist = __builtin_fmaxf(dc, __builtin_fmaxf(d0, d1));

        float alphaGaze = 1.0f;
        if (hasFiltGaze && eyeTrackMode != 2 && maxDist < 0.0060f) {
            float t = maxDist / 0.0060f;
            float s = t * t * (3.0f - 2.0f * t);
            alphaGaze = 0.55f + 0.45f * s;
        }

        for (int e = 0; e < 2; e++) {
            curHeadTanX[e] += alphaGaze * (rawHx[e] - curHeadTanX[e]);
            curHeadTanY[e] += alphaGaze * (rawHy[e] - curHeadTanY[e]);
        }
        filtCycHeadTanX = 0.5f * (curHeadTanX[0] + curHeadTanX[1]);
        filtCycHeadTanY = 0.5f * (curHeadTanY[0] + curHeadTanY[1]);
        hasFiltGaze = true;
    }
};

static inline void sfProjectHeadGazeToEyeUv(
    const SfEyeGeometry& eg, float gazeHeadTanX, float gazeHeadTanY,
    bool uFlip, bool vFlip, float& outUvX, float& outUvY
) {
    float spanX = (eg.tanR - eg.tanL > 1e-3f) ? (eg.tanR - eg.tanL) : 2.0f;
    float spanY = (eg.tanU - eg.tanD > 1e-3f) ? (eg.tanU - eg.tanD) : 2.0f;
    float nx = 0.0f, ny = 0.0f;
    if (eg.valid) {
        float hx = gazeHeadTanX;
        float hy = gazeHeadTanY;
        float hz = -1.0f;
        // R^T * headVec -> eyeVec
        float ex = eg.R[0] * hx + eg.R[3] * hy + eg.R[6] * hz;
        float ey = eg.R[1] * hx + eg.R[4] * hy + eg.R[7] * hz;
        float ez = eg.R[2] * hx + eg.R[5] * hy + eg.R[8] * hz;
        float invZ = (-ez > 1e-4f) ? (1.0f / (-ez)) : 1.0f;
        nx = ((ex * invZ) - 0.5f * (eg.tanL + eg.tanR)) / (0.5f * spanX);
        ny = ((ey * invZ) - 0.5f * (eg.tanD + eg.tanU)) / (0.5f * spanY);
    } else {
        nx = gazeHeadTanX;
        ny = gazeHeadTanY;
    }
    nx = __builtin_fmaxf(-1.0f, __builtin_fminf(1.0f, nx));
    ny = __builtin_fmaxf(-1.0f, __builtin_fminf(1.0f, ny));
    outUvX = uFlip ? (0.5f - 0.5f * nx) : (0.5f + 0.5f * nx);
    outUvY = vFlip ? (0.5f + 0.5f * ny) : (0.5f - 0.5f * ny);
    outUvX = __builtin_fmaxf(0.0f, __builtin_fminf(1.0f, outUvX));
    outUvY = __builtin_fmaxf(0.0f, __builtin_fminf(1.0f, outUvY));
}
