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
