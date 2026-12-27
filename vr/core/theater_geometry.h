// Freestanding 3D eye-ray unprojection & SteamVR Theater surface geometry helpers.
// Must remain 100% freestanding / Android Bionic -nostdinc clean (no STL, no libm function calls).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "eye_geometry.h"

// Accurate minimax cosine on [0..90] degrees (< 2e-6 max abs error, zero libm symbol calls).
static inline float sfCosDegClamped(float deg) {
    if (deg <= 0.0f) return 1.0f;
    if (deg >= 89.0f) return 0.01745241f;
    const float x = deg * (3.14159265358979323846f / 180.0f);
    const float x2 = x * x;
    return 1.0f - x2 * (0.5f - x2 * (0.0416666667f - x2 * (0.0013888889f - x2 * 0.0000248016f)));
}

static inline bool sfNormalize3(float v[3]) {
    float n2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (!__builtin_isfinite(n2) || n2 < 1e-12f) return false;
    float inv = 1.0f / __builtin_sqrtf(n2);
    v[0] *= inv;
    v[1] *= inv;
    v[2] *= inv;
    return true;
}

// Reconstructs normalized eye-space gaze ray (-Z forward) from OpenVR foveation NDC [-1..1]
// and IVRSystem::GetProjectionMatrix(eye) terms (Astra B5).
static inline bool sfUnprojectOpenVrEyeRay(
    float ndcX, float ndcY,
    float p00, float p11, float p02, float p12,
    float outEyeDir[3]
) {
    if (!__builtin_isfinite(ndcX) || !__builtin_isfinite(ndcY) ||
        !__builtin_isfinite(p00) || !__builtin_isfinite(p11) ||
        !__builtin_isfinite(p02) || !__builtin_isfinite(p12)) {
        return false;
    }
    if (__builtin_fabsf(p00) < 1e-4f || __builtin_fabsf(p11) < 1e-4f) return false;
    if (__builtin_fabsf(ndcX) > 1.5f || __builtin_fabsf(ndcY) > 1.5f) return false;

    outEyeDir[0] = (ndcX + p02) / p00;
    outEyeDir[1] = (ndcY + p12) / p11;
    outEyeDir[2] = -1.0f;
    return sfNormalize3(outEyeDir);
}

// Transforms an eye-space ray (0,0,0) + t*eyeDir through eyeToHead (3x4) and hmdToWorld (3x4).
static inline bool sfTransformEyeRayToWorld(
    const float hmdToWorld[3][4],
    const float eyeToHead[3][4],
    const float eyeDir[3],
    float outWorldOrigin[3],
    float outWorldDir[3]
) {
    if (!sfIsRigidMat34(hmdToWorld) || !sfIsRigidMat34(eyeToHead, 0.5f)) {
        return false;
    }
    // Head-space eye origin = eyeToHead[:, 3]
    const float hx = eyeToHead[0][3];
    const float hy = eyeToHead[1][3];
    const float hz = eyeToHead[2][3];

    outWorldOrigin[0] = hmdToWorld[0][0] * hx + hmdToWorld[0][1] * hy + hmdToWorld[0][2] * hz + hmdToWorld[0][3];
    outWorldOrigin[1] = hmdToWorld[1][0] * hx + hmdToWorld[1][1] * hy + hmdToWorld[1][2] * hz + hmdToWorld[1][3];
    outWorldOrigin[2] = hmdToWorld[2][0] * hx + hmdToWorld[2][1] * hy + hmdToWorld[2][2] * hz + hmdToWorld[2][3];

    // Head-space ray direction = R_eyeToHead * eyeDir
    const float dhx = eyeToHead[0][0] * eyeDir[0] + eyeToHead[0][1] * eyeDir[1] + eyeToHead[0][2] * eyeDir[2];
    const float dhy = eyeToHead[1][0] * eyeDir[0] + eyeToHead[1][1] * eyeDir[1] + eyeToHead[1][2] * eyeDir[2];
    const float dhz = eyeToHead[2][0] * eyeDir[0] + eyeToHead[2][1] * eyeDir[1] + eyeToHead[2][2] * eyeDir[2];

    outWorldDir[0] = hmdToWorld[0][0] * dhx + hmdToWorld[0][1] * dhy + hmdToWorld[0][2] * dhz;
    outWorldDir[1] = hmdToWorld[1][0] * dhx + hmdToWorld[1][1] * dhy + hmdToWorld[1][2] * dhz;
    outWorldDir[2] = hmdToWorld[2][0] * dhx + hmdToWorld[2][1] * dhy + hmdToWorld[2][2] * dhz;
    return sfNormalize3(outWorldDir);
}

// Phase 0 hardware-verified OpenVR ComputeOverlayIntersection -> Vulkan top-left [0..1] UV mapping.
// OpenVR overlay UVs have (0,0) at bottom-left and (1,1) at top-right; Vulkan VkImage row 0 is top.
static inline void sfOverlayUvToVulkanUv(float uOverlay, float vOverlay, float& outUGame, float& outVGame) {
    outUGame = uOverlay;
    outVGame = 1.0f - vOverlay;
}

// Anchors the 3D screen basis P(u,v) = screenOrigin + u*axisU + v*axisV directly at the exact
// ComputeOverlayIntersection hitPoint so P(gazeU, gazeV) == hitPoint even on curved DashboardTab overlays.
// `rightUnit` points left->right (+u); `upUnit` points bottom->top (+v_overlay, so axisV = -upUnit * heightMeters).
static inline bool sfBuildAnchoredScreenBasis(
    const float hitPoint[3],
    float gazeGameU, float gazeGameV,
    const float rightUnit[3], float widthMeters,
    const float upUnit[3], float heightMeters,
    float outScreenOrigin[3],
    float outAxisU[3],
    float outAxisV[3]
) {
    if (widthMeters < 0.05f || widthMeters > 300.0f || heightMeters < 0.05f || heightMeters > 300.0f) {
        return false;
    }
    float ru[3] = {rightUnit[0], rightUnit[1], rightUnit[2]};
    float uu[3] = {upUnit[0], upUnit[1], upUnit[2]};
    if (!sfNormalize3(ru) || !sfNormalize3(uu)) return false;

    outAxisU[0] = ru[0] * widthMeters;
    outAxisU[1] = ru[1] * widthMeters;
    outAxisU[2] = ru[2] * widthMeters;

    // Vulkan v=0 is TOP (+up), v=1 is BOTTOM (-up): dP/dv_game = -upUnit * heightMeters
    outAxisV[0] = -uu[0] * heightMeters;
    outAxisV[1] = -uu[1] * heightMeters;
    outAxisV[2] = -uu[2] * heightMeters;

    outScreenOrigin[0] = hitPoint[0] - gazeGameU * outAxisU[0] - gazeGameV * outAxisV[0];
    outScreenOrigin[1] = hitPoint[1] - gazeGameU * outAxisU[1] - gazeGameV * outAxisV[1];
    outScreenOrigin[2] = hitPoint[2] - gazeGameU * outAxisU[2] - gazeGameV * outAxisV[2];
    return __builtin_isfinite(outScreenOrigin[0]) &&
           __builtin_isfinite(outScreenOrigin[1]) &&
           __builtin_isfinite(outScreenOrigin[2]);
}

// Reconstructs the exact world-space tangent basis (screenOrigin, axisU, axisV) directly from three
// IVROverlay::ComputeOverlayIntersection hits (primary gaze hit0 + two small angular offset probes hit1, hit2).
// Unlike GetOverlayWidthInMeters / GetTransformForOverlayCoordinates (which ignore SteamVR's DashboardScale /
// Theater window zoom), the 2x2 UV->world Jacobian of ComputeOverlayIntersection captures the true physical
// screen scale, distance, tilt, and local cylinder tangent at any window resize setting.
static inline bool sfBuildJacobianScreenBasis(
    const float hit0[3], float u0, float v0,
    const float hit1[3], float u1, float v1,
    const float hit2[3], float u2, float v2,
    float outScreenOrigin[3],
    float outAxisU[3],
    float outAxisV[3]
) {
    const float du1 = u1 - u0;
    const float dv1 = v1 - v0;
    const float du2 = u2 - u0;
    const float dv2 = v2 - v0;
    const float det = du1 * dv2 - du2 * dv1;
    if (!__builtin_isfinite(det) || __builtin_fabsf(det) < 1e-6f) {
        return false;
    }
    const float invDet = 1.0f / det;
    const float dp1x = hit1[0] - hit0[0], dp1y = hit1[1] - hit0[1], dp1z = hit1[2] - hit0[2];
    const float dp2x = hit2[0] - hit0[0], dp2y = hit2[1] - hit0[1], dp2z = hit2[2] - hit0[2];

    outAxisU[0] = ( dv2 * dp1x - dv1 * dp2x) * invDet;
    outAxisU[1] = ( dv2 * dp1y - dv1 * dp2y) * invDet;
    outAxisU[2] = ( dv2 * dp1z - dv1 * dp2z) * invDet;

    outAxisV[0] = (-du2 * dp1x + du1 * dp2x) * invDet;
    outAxisV[1] = (-du2 * dp1y + du1 * dp2y) * invDet;
    outAxisV[2] = (-du2 * dp1z + du1 * dp2z) * invDet;

    const float uLen2 = outAxisU[0] * outAxisU[0] + outAxisU[1] * outAxisU[1] + outAxisU[2] * outAxisU[2];
    const float vLen2 = outAxisV[0] * outAxisV[0] + outAxisV[1] * outAxisV[1] + outAxisV[2] * outAxisV[2];
    if (!__builtin_isfinite(uLen2) || !__builtin_isfinite(vLen2) ||
        uLen2 < (0.05f * 0.05f) || uLen2 > (300.0f * 300.0f) ||
        vLen2 < (0.05f * 0.05f) || vLen2 > (300.0f * 300.0f)) {
        return false;
    }

    const float uvDot = outAxisU[0] * outAxisV[0] + outAxisU[1] * outAxisV[1] + outAxisU[2] * outAxisV[2];
    if ((uvDot * uvDot) > 0.15f * uLen2 * vLen2) {
        return false;  // Reject degenerate grazing/edge hits where U and V are non-orthogonal
    }

    outScreenOrigin[0] = hit0[0] - u0 * outAxisU[0] - v0 * outAxisV[0];
    outScreenOrigin[1] = hit0[1] - u0 * outAxisU[1] - v0 * outAxisV[1];
    outScreenOrigin[2] = hit0[2] - u0 * outAxisU[2] - v0 * outAxisV[2];
    return __builtin_isfinite(outScreenOrigin[0]) &&
           __builtin_isfinite(outScreenOrigin[1]) &&
           __builtin_isfinite(outScreenOrigin[2]);
}
