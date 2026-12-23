// Freestanding stereo eye-to-head geometry helpers shared by OpenXR and OpenVR layers.
#pragma once

#include <stdint.h>

struct SfQuat4f {
    float x;
    float y;
    float z;
    float w;
};

struct SfEyeGeometry {
    bool  valid = false;
    float tanL  = -1.0f;
    float tanR  =  1.0f;
    float tanU  =  1.0f;
    float tanD  = -1.0f;
    float R[9]  = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f}; // Row-major eye-to-head 3x3
};

static inline void sfQuatToMat3(const SfQuat4f& q, float m[9]) {
    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    m[0] = 1.0f - 2.0f * (yy + zz); m[1] = 2.0f * (xy - wz);        m[2] = 2.0f * (xz + wy);
    m[3] = 2.0f * (xy + wz);        m[4] = 1.0f - 2.0f * (xx + zz); m[5] = 2.0f * (yz - wx);
    m[6] = 2.0f * (xz - wy);        m[7] = 2.0f * (yz + wx);        m[8] = 1.0f - 2.0f * (xx + yy);
}

static inline SfQuat4f sfComputeCyclopeanQuat(const SfQuat4f& q0, const SfQuat4f& q1In) {
    SfQuat4f q1 = q1In;
    float dot = q0.x * q1.x + q0.y * q1.y + q0.z * q1.z + q0.w * q1.w;
    if (dot < 0.0f) {
        q1.x = -q1.x; q1.y = -q1.y; q1.z = -q1.z; q1.w = -q1.w;
    }
    SfQuat4f s = {q0.x + q1.x, q0.y + q1.y, q0.z + q1.z, q0.w + q1.w};
    float len2 = s.x * s.x + s.y * s.y + s.z * s.z + s.w * s.w;
    if (len2 < 1e-8f) return {0.0f, 0.0f, 0.0f, 1.0f};
    float inv = 1.0f / __builtin_sqrtf(len2);
    return {s.x * inv, s.y * inv, s.z * inv, s.w * inv};
}

// R_eye_to_head = R_head^T * R_eye (row-major 3x3)
static inline void sfComputeEyeToHeadMat(const SfQuat4f& qHead, const SfQuat4f& qEye, float out[9]) {
    float rH[9], rE[9];
    sfQuatToMat3(qHead, rH);
    sfQuatToMat3(qEye, rE);
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            out[r * 3 + c] = rH[0 * 3 + r] * rE[0 * 3 + c] +
                             rH[1 * 3 + r] * rE[1 * 3 + c] +
                             rH[2 * 3 + r] * rE[2 * 3 + c];
        }
    }
}

// SE(3) rigidity check for 3x4 row-major poses (guards against Proton struct-return ABI corruption)
static inline bool sfIsRigidMat34(const float m[3][4], float maxPosMeters = 1000.0f) {
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 4; c++) {
            if (!__builtin_isfinite(m[r][c])) return false;
        }
        if (__builtin_fabsf(m[r][3]) > maxPosMeters) return false;
    }
    for (int r = 0; r < 3; r++) {
        float n2 = m[r][0] * m[r][0] + m[r][1] * m[r][1] + m[r][2] * m[r][2];
        if (n2 < 0.90f || n2 > 1.10f) return false;
    }
    float d01 = m[0][0] * m[1][0] + m[0][1] * m[1][1] + m[0][2] * m[1][2];
    float d02 = m[0][0] * m[2][0] + m[0][1] * m[2][1] + m[0][2] * m[2][2];
    float d12 = m[1][0] * m[2][0] + m[1][1] * m[2][1] + m[1][2] * m[2][2];
    if (__builtin_fabsf(d01) > 0.05f || __builtin_fabsf(d02) > 0.05f || __builtin_fabsf(d12) > 0.05f) {
        return false;
    }
    float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    return det > 0.85f && det < 1.15f;
}

struct SfScissorRect2D {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
};

// Computes a conservative 32x32 GMEM-tile-aligned bounding scissor rect in destination framebuffer coordinates
// strictly enclosing the projected circular foveal ROI (`length(headTan - gaze) <= roiHalfTan * 1.18`).
static inline SfScissorRect2D sfComputeFovealScissorRect(
    int32_t dstOffX, int32_t dstOffY, int32_t dstW, int32_t dstH,
    float gazeHeadTanX, float gazeHeadTanY, float roiHalfTan,
    float tanL, float tanR, float tanY0, float tanY1,
    const float R[9]
) {
    SfScissorRect2D full = {dstOffX, dstOffY, dstW, dstH};
    if (dstW <= 0 || dstH <= 0 || roiHalfTan <= 0.0f) {
        return {dstOffX, dstOffY, 0, 0};
    }
    float spanX = tanR - tanL;
    float spanY = tanY1 - tanY0;
    if (__builtin_fabsf(spanX) < 1e-4f || __builtin_fabsf(spanY) < 1e-4f) {
        return full;
    }

    const float rBound = roiHalfTan * 1.18f * 1.04f + 0.006f;
    float uMin = 1e9f, uMax = -1e9f, vMin = 1e9f, vMax = -1e9f;
    for (int corner = 0; corner < 4; ++corner) {
        float hx = gazeHeadTanX + ((corner & 1) ? rBound : -rBound);
        float hy = gazeHeadTanY + ((corner & 2) ? rBound : -rBound);
        // dEye = R^T * (hx, hy, -1)
        float ex = R[0] * hx + R[3] * hy - R[6];
        float ey = R[1] * hx + R[4] * hy - R[7];
        float ez = R[2] * hx + R[5] * hy - R[8];
        if (-ez <= 0.05f) {
            return full;
        }
        float invNegZ = 1.0f / (-ez);
        float u = ((ex * invNegZ) - tanL) / spanX;
        float v = ((ey * invNegZ) - tanY0) / spanY;
        if (u < uMin) uMin = u;
        if (u > uMax) uMax = u;
        if (v < vMin) vMin = v;
        if (v > vMax) vMax = v;
    }

    int32_t lx0 = static_cast<int32_t>(__builtin_floorf(uMin * static_cast<float>(dstW))) - 8;
    int32_t ly0 = static_cast<int32_t>(__builtin_floorf(vMin * static_cast<float>(dstH))) - 8;
    int32_t lx1 = static_cast<int32_t>(__builtin_ceilf(uMax * static_cast<float>(dstW))) + 8;
    int32_t ly1 = static_cast<int32_t>(__builtin_ceilf(vMax * static_cast<float>(dstH))) + 8;

    if (lx0 < 0) lx0 = 0;
    if (ly0 < 0) ly0 = 0;
    if (lx1 > dstW) lx1 = dstW;
    if (ly1 > dstH) ly1 = dstH;

    // Snap outward to 32x32 Adreno GMEM tile boundaries
    lx0 = lx0 & ~31;
    ly0 = ly0 & ~31;
    lx1 = (lx1 + 31) & ~31;
    ly1 = (ly1 + 31) & ~31;
    if (lx1 > dstW) lx1 = dstW;
    if (ly1 > dstH) ly1 = dstH;
    if (lx1 <= lx0 || ly1 <= ly0) {
        return {dstOffX, dstOffY, 0, 0};
    }
    return {dstOffX + lx0, dstOffY + ly0, lx1 - lx0, ly1 - ly0};
}
