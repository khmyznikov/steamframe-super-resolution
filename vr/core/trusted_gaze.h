// Freestanding Usercal-immune eye-gaze acquisition, SLERP pose alignment, and Schur-complement
// observability-gated passive calibration engine for Valve Steam Frame.
// Must remain 100% freestanding / Android Bionic -nostdinc clean (no STL, no libc I/O, no libm calls).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "eye_geometry.h"
#include "theater_geometry.h"

static constexpr const char* kSfEyeServerMmapDefaultPath = "/dev/shm/eye-server.mmap";
static constexpr const char* kSfEnvEyeServerMmapPath     = "SF_VR_EYE_SERVER_MMAP";

// Verified ARM64 binary layout of `/dev/shm/eye-server.mmap` (`CEyeTrackingMmapServer` @ 0xf1780 / 0x10bf98):
static constexpr size_t   kSfEyeServerMinMmapBytes   = 0x200u;
static constexpr size_t   kSfEyeServerOffS2CMutexLock = 0x008u; // glibc pthread_mutex_t.__data.__lock (0 when unlocked)
static constexpr size_t   kSfEyeServerOffS2CSeq       = 0x038u; // uint32_t sequence incremented inside S2C mutex
static constexpr size_t   kSfEyeServerOffS2CPayload   = 0x157u; // unaligned start of 0xebc-byte S2C gaze payload
static constexpr size_t   kSfEyeServerReadSliceBytes  = 168u;   // covers +0..+160 (version, tsMono, cal, raw, valid, sigmas)
// SteamVR throttles `/dev/shm/eye-server.mmap` to 15.0 Hz (66.67 ms period, ~83 ms peak age) in 2D Theater mode;
// 180 ms (~2.5 frames at 15 Hz) prevents 15 Hz strobing while still cutting off cleanly within <0.18s of HMD-off!
static constexpr uint64_t kSfEyeServerMaxStaleNs      = 180000000ULL;

// Freestanding math helpers (zero libm PLT dependencies).
static constexpr float kSfPi     = 3.14159265358979323846f;
static constexpr float kSfDeg2Rad = kSfPi / 180.0f;
static constexpr float kSfRad2Deg = 180.0f / kSfPi;

static inline float sfClampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float sfWrapPi(float x) {
    if (!__builtin_isfinite(x)) return 0.0f;
    while (x >  kSfPi) x -= 2.0f * kSfPi;
    while (x < -kSfPi) x += 2.0f * kSfPi;
    return x;
}

static inline float sfSinRad(float x) {
    x = sfWrapPi(x);
    if (x >  0.5f * kSfPi) x =  kSfPi - x;
    if (x < -0.5f * kSfPi) x = -kSfPi - x;
    const float x2 = x * x;
    return x * (1.0f - x2 * (0.16666667f - x2 * (0.0083333338f - x2 * 0.0001984127f)));
}

static inline float sfCosRad(float x) {
    x = sfWrapPi(x);
    float sign = 1.0f;
    if (x >  0.5f * kSfPi) { x = kSfPi - x; sign = -1.0f; }
    if (x < -0.5f * kSfPi) { x = -kSfPi - x; sign = -1.0f; }
    const float x2 = x * x;
    return sign * (1.0f - x2 * (0.5f - x2 * (0.041666667f - x2 * 0.0013888889f)));
}

static inline float sfExpSmall(float x) {
    x = sfClampf(x, -0.5f, 0.5f);
    return 1.0f + x * (1.0f + x * (0.5f + x * (0.16666667f + x * 0.04166667f)));
}

// Accurate minimax acos on [0..1] (< 2e-5 rad max error, Abramowitz & Stegun 4.4.45; zero libm calls).
static inline float sfAcosNonNeg(float x) {
    x = sfClampf(x, 0.0f, 1.0f);
    const float root = __builtin_sqrtf(1.0f - x);
    return root * (1.5707288f - x * (0.2121144f - x * (0.0742610f - x * 0.0187293f)));
}

// Exact Valve `eyetracking` per-eye `Usercal` parameters (`ApplyUsercal` @ 0x11b6f8 / Rodrigues @ 0xf1228):
//   rotDeg = (rx, ry, rz) Rodrigues axis-angle vector in degrees, k = XY tangent gain.
struct SfValveEyeUsercal {
    float rotDeg[3] = {0.0f, 0.0f, 0.0f};
    float k         = 1.0f;
};

struct SfValveStereoUsercal {
    SfValveEyeUsercal eye[2]{};
    float             clickRmsDeg = 0.0f;
    uint32_t          solveCount  = 0u;
};

// Evaluates R * v (or R^T * v when `transpose == true`) for R = exp([omega]_x), omega = rotDeg * pi/180.
static inline void sfApplyRodriguesDeg(const float rotDeg[3], const float v[3], bool transpose, float outV[3]) {
    const float sign = transpose ? -1.0f : +1.0f;
    const float wx = sign * rotDeg[0] * kSfDeg2Rad;
    const float wy = sign * rotDeg[1] * kSfDeg2Rad;
    const float wz = sign * rotDeg[2] * kSfDeg2Rad;
    const float th2 = wx * wx + wy * wy + wz * wz;
    float sOverT = 1.0f - th2 * (1.0f / 6.0f);
    float oneMinusCOverT2 = 0.5f - th2 * (1.0f / 24.0f);
    if (th2 > 1e-6f) {
        const float th = __builtin_sqrtf(th2);
        const float invTh = 1.0f / th;
        sOverT = sfSinRad(th) * invTh;
        oneMinusCOverT2 = (1.0f - sfCosRad(th)) * (invTh * invTh);
    }
    // c1 = w x v
    const float c1x = wy * v[2] - wz * v[1];
    const float c1y = wz * v[0] - wx * v[2];
    const float c1z = wx * v[1] - wy * v[0];
    // c2 = w x (w x v)
    const float c2x = wy * c1z - wz * c1y;
    const float c2y = wz * c1x - wx * c1z;
    const float c2z = wx * c1y - wy * c1x;
    outV[0] = v[0] + sOverT * c1x + oneMinusCOverT2 * c2x;
    outV[1] = v[1] + sOverT * c1y + oneMinusCOverT2 * c2y;
    outV[2] = v[2] + sOverT * c1z + oneMinusCOverT2 * c2z;
}

// Forward Valve `ApplyUsercal`: y = normalize(diag(k, k, 1) * exp([omega]_x) * p).
static inline bool sfApplyValveUsercal(const float preDir[3], const SfValveEyeUsercal& cal, float outPostDir[3]) {
    const float k = (__builtin_isfinite(cal.k) && cal.k >= 0.4f && cal.k <= 2.5f) ? cal.k : 1.0f;
    float r[3]{};
    sfApplyRodriguesDeg(cal.rotDeg, preDir, /*transpose=*/false, r);
    outPostDir[0] = k * r[0];
    outPostDir[1] = k * r[1];
    outPostDir[2] = r[2];
    return sfNormalize3(outPostDir);
}

// Exact inverse `U^{-1}` of Valve `ApplyUsercal` (`0x11b6f8`):
//   1. Undo XY gain FIRST: u = (y.x / k, y.y / k, y.z)
//   2. Apply inverse Rodrigues rotation R^T = exp(-[omega]_x): p = normalize(R^T * u)
// Recovers the true pre-Usercal CDSP head-space ray from `S2C+73/+85` to <0.015 deg!
static inline bool sfUndoValveUsercal(const float postDir[3], const SfValveEyeUsercal& cal, float outPreDir[3]) {
    if (!__builtin_isfinite(postDir[0]) || !__builtin_isfinite(postDir[1]) || !__builtin_isfinite(postDir[2]) ||
        !__builtin_isfinite(cal.rotDeg[0]) || !__builtin_isfinite(cal.rotDeg[1]) || !__builtin_isfinite(cal.rotDeg[2])) {
        return false;
    }
    const float k = (__builtin_isfinite(cal.k) && cal.k >= 0.4f && cal.k <= 2.5f) ? cal.k : 1.0f;
    const float invK = 1.0f / k;
    const float u[3] = {postDir[0] * invK, postDir[1] * invK, postDir[2]};
    sfApplyRodriguesDeg(cal.rotDeg, u, /*transpose=*/true, outPreDir);
    return sfNormalize3(outPreDir) && (outPreDir[2] < -0.15f);
}

// Evaluates the worst-case pointing discrepancy (degrees) between two `SfValveEyeUsercal` transforms across
// optical center and ~23 deg eccentric gaze corners, zeroing unobservable eyeball cyclotorsion (`rotDeg[2]`,
// which wanders +/-6 deg in Valve's periodic solver) while capturing pitch, yaw, and post-rotation gain `k` shifts.
static inline float sfEyeUsercalPointingStepDeg(const SfValveEyeUsercal& a, const SfValveEyeUsercal& b) {
    static constexpr float kProbeDirs[5][3] = {
        { 0.00f,  0.00f, -1.000000f},
        {-0.28f, -0.28f, -0.918259f},
        {+0.28f, -0.28f, -0.918259f},
        {-0.28f, +0.28f, -0.918259f},
        {+0.28f, +0.28f, -0.918259f},
    };
    const SfValveEyeUsercal aNoRoll{{a.rotDeg[0], a.rotDeg[1], 0.0f}, a.k};
    const SfValveEyeUsercal bNoRoll{{b.rotDeg[0], b.rotDeg[1], 0.0f}, b.k};
    float maxDeg = 0.0f;
    for (int i = 0; i < 5; ++i) {
        float qa[3]{}, qb[3]{};
        if (!sfApplyValveUsercal(kProbeDirs[i], aNoRoll, qa) ||
            !sfApplyValveUsercal(kProbeDirs[i], bNoRoll, qb)) {
            return 180.0f;
        }
        const float dot = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2];
        const float deg = (dot < 0.0f) ? 180.0f : (sfAcosNonNeg(dot) * kSfRad2Deg);
        if (deg > maxDeg) maxDeg = deg;
    }
    return maxDeg;
}

static inline void sfMemcpyRaw(void* dst, const void* src, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
}

static inline uint32_t sfLoadU32Unaligned(const uint8_t* p) {
    uint32_t v = 0u;
    sfMemcpyRaw(&v, p, sizeof(v));
    return v;
}

static inline float sfLoadF32Unaligned(const uint8_t* p) {
    float v = 0.0f;
    sfMemcpyRaw(&v, p, sizeof(v));
    return v;
}

static inline double sfLoadF64Unaligned(const uint8_t* p) {
    double v = 0.0;
    sfMemcpyRaw(&v, p, sizeof(v));
    return v;
}

struct SfRawEyeServerSample {
    uint32_t seq;               // S2C monotonic frame sequence
    uint64_t sampleMonoNs;      // Exact CDSP camera exposure timestamp (CLOCK_MONOTONIC_RAW -> translated to MONOTONIC)
    float    rawDir[2][3];      // Head-space optical rays (unfiltered post-Usercal in S2C+73/+85; inverted to pre-Usercal via sfUndoValveUsercal!)
    float    dirVar[2][3];      // Head-space 3D direction covariance diagonal (vx, vy, vz) at S2C+97/+109
    float    valveCalDir[2][3]; // Filtered post-Usercal directions at S2C+13/+25 (diagnostic comparison only; NEVER primary!)
    float    validWeight[2];    // Per-eye tracker confidence in [0..1]
    float    sigmaRad[2];       // Per-eye angular measurement noise std (rad) from sqrt(0.5 * trace(dirVar))
};

// Tear-free PROT_READ snapshot acquisition from `/dev/shm/eye-server.mmap`.
// NEVER locks, try-locks, or writes to Valve's robust pthread_mutex_t (`mmap + 0x008`).
// Guarantees coherence via:
//   lock1 == 0 && seq1 != 0 -> copy slice -> fence -> lock2 == 0 -> fence -> seq2 == seq1 && stable re-read.
// Checking `seq2 == seq1` AFTER observing `lock2 == 0` closes the `memcpy -> seq++ -> unlock` interleaving!
static inline bool sfReadEyeServerMmapSnapshot(
    const uint8_t* mmapBase, size_t mmapLen, SfRawEyeServerSample& out
) {
    if (!mmapBase || mmapLen < kSfEyeServerMinMmapBytes) return false;
    const auto* lockPtr = reinterpret_cast<const int32_t*>(mmapBase + kSfEyeServerOffS2CMutexLock);
    const auto* seqPtr  = reinterpret_cast<const uint32_t*>(mmapBase + kSfEyeServerOffS2CSeq);

    uint8_t slice[kSfEyeServerReadSliceBytes]{};
    uint8_t confirmSlice[kSfEyeServerReadSliceBytes]{};
    uint32_t goodSeq = 0u;
    bool coherent = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        int32_t lock1 = __atomic_load_n(lockPtr, __ATOMIC_ACQUIRE);
        if (lock1 != 0) continue;
        uint32_t seq1 = __atomic_load_n(seqPtr, __ATOMIC_ACQUIRE);
        if (seq1 == 0u) return false;

        sfMemcpyRaw(slice, mmapBase + kSfEyeServerOffS2CPayload, kSfEyeServerReadSliceBytes);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);

        int32_t lock2 = __atomic_load_n(lockPtr, __ATOMIC_ACQUIRE);
        if (lock2 != 0) continue;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t seq2 = __atomic_load_n(seqPtr, __ATOMIC_ACQUIRE);
        if (seq2 != seq1) continue;

        sfMemcpyRaw(confirmSlice, mmapBase + kSfEyeServerOffS2CPayload, kSfEyeServerReadSliceBytes);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        int32_t lock3 = __atomic_load_n(lockPtr, __ATOMIC_ACQUIRE);
        uint32_t seq3 = __atomic_load_n(seqPtr, __ATOMIC_ACQUIRE);
        if (lock3 != 0 || seq3 != seq1) continue;

        bool identical = true;
        for (size_t i = 0u; i < kSfEyeServerReadSliceBytes; ++i) {
            if (slice[i] != confirmSlice[i]) {
                identical = false;
                break;
            }
        }
        if (identical) {
            goodSeq = seq1;
            coherent = true;
            break;
        }
    }
    if (!coherent) return false;

    const uint32_t ver = sfLoadU32Unaligned(slice + 0u);
    if (ver != 1u) return false;

    const double tsSec = sfLoadF64Unaligned(slice + 5u);
    if (!__builtin_isfinite(tsSec) || tsSec <= 0.0 || tsSec > 1e9) return false;

    SfRawEyeServerSample s{};
    s.seq = goodSeq;
    s.sampleMonoNs = static_cast<uint64_t>(tsSec * 1000000000.0);

    for (int e = 0; e < 2; ++e) {
        const size_t calDirOff = 13u + static_cast<size_t>(e) * 12u;
        const size_t rawDirOff = 73u + static_cast<size_t>(e) * 12u;
        const size_t dirVarOff = 97u + static_cast<size_t>(e) * 12u;
        for (int k = 0; k < 3; ++k) {
            s.valveCalDir[e][k] = sfLoadF32Unaligned(slice + calDirOff + static_cast<size_t>(k) * 4u);
            s.rawDir[e][k]      = sfLoadF32Unaligned(slice + rawDirOff + static_cast<size_t>(k) * 4u);
            s.dirVar[e][k]      = sfLoadF32Unaligned(slice + dirVarOff + static_cast<size_t>(k) * 4u);
        }
        s.validWeight[e] = sfLoadF32Unaligned(slice + 121u + static_cast<size_t>(e) * 4u);

        // Extract true 1-sigma angular noise from S2C+97/+109 3D direction covariance diagonal:
        //   sigma = sqrt(0.5 * (vx + vy + vz))  (matches `eyetracking` UKF unscented trace `1 - ||q||^2`)
        float vSum = 0.0f;
        if (__builtin_isfinite(s.dirVar[e][0]) && __builtin_isfinite(s.dirVar[e][1]) &&
            __builtin_isfinite(s.dirVar[e][2]) &&
            s.dirVar[e][0] >= 0.0f && s.dirVar[e][1] >= 0.0f && s.dirVar[e][2] >= 0.0f &&
            s.dirVar[e][0] < 0.25f && s.dirVar[e][1] < 0.25f && s.dirVar[e][2] < 0.25f) {
            vSum = s.dirVar[e][0] + s.dirVar[e][1] + s.dirVar[e][2];
        } else {
            s.dirVar[e][0] = s.dirVar[e][1] = s.dirVar[e][2] = 0.0f;
        }
        if (vSum < 1e-6f) vSum = 0.00065f; // ~1.03 deg nominal default when test zeroes +97/+109
        s.sigmaRad[e] = sfClampf(__builtin_sqrtf(0.5f * vSum), 0.010f, 0.075f);
    }

    for (int e = 0; e < 2; ++e) {
        if (!__builtin_isfinite(s.validWeight[e])) s.validWeight[e] = 0.0f;
        if (s.validWeight[e] >= 0.5f) {
            if (!sfNormalize3(s.rawDir[e]) || s.rawDir[e][2] > -0.15f) {
                s.validWeight[e] = 0.0f;
            }
        }
        (void)sfNormalize3(s.valveCalDir[e]);
    }

    out = s;
    return true;
}

static inline bool sfReadEyeServerMmapSnapshot(
    const void* mmapBase, size_t mmapLen, uint64_t nowMonoNs, SfRawEyeServerSample& out
) {
    if (!sfReadEyeServerMmapSnapshot(static_cast<const uint8_t*>(mmapBase), mmapLen, out)) {
        return false;
    }
    if (out.sampleMonoNs > nowMonoNs + 20000000ULL) return false;
    if (nowMonoNs > out.sampleMonoNs && (nowMonoNs - out.sampleMonoNs) > kSfEyeServerMaxStaleNs) {
        return false;
    }
    return true;
}

// Converts a rigid 3x4 row-major rotation matrix into a normalized unit quaternion.
static inline void sfMat34ToQuat(const float m[3][4], SfQuat4f& q) {
    const float tr = m[0][0] + m[1][1] + m[2][2];
    if (tr > 0.0f) {
        float s = __builtin_sqrtf(tr + 1.0f) * 2.0f;
        q.w = 0.25f * s;
        q.x = (m[2][1] - m[1][2]) / s;
        q.y = (m[0][2] - m[2][0]) / s;
        q.z = (m[1][0] - m[0][1]) / s;
    } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
        float s = __builtin_sqrtf(1.0f + m[0][0] - m[1][1] - m[2][2]) * 2.0f;
        q.w = (m[2][1] - m[1][2]) / s;
        q.x = 0.25f * s;
        q.y = (m[0][1] + m[1][0]) / s;
        q.z = (m[0][2] + m[2][0]) / s;
    } else if (m[1][1] > m[2][2]) {
        float s = __builtin_sqrtf(1.0f + m[1][1] - m[0][0] - m[2][2]) * 2.0f;
        q.w = (m[0][2] - m[2][0]) / s;
        q.x = (m[0][1] + m[1][0]) / s;
        q.y = 0.25f * s;
        q.z = (m[1][2] + m[2][1]) / s;
    } else {
        float s = __builtin_sqrtf(1.0f + m[2][2] - m[0][0] - m[1][1]) * 2.0f;
        q.w = (m[1][0] - m[0][1]) / s;
        q.x = (m[0][2] + m[2][0]) / s;
        q.y = (m[1][2] + m[2][1]) / s;
        q.z = 0.25f * s;
    }
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (n2 > 1e-12f) {
        float inv = 1.0f / __builtin_sqrtf(n2);
        q.x *= inv; q.y *= inv; q.z *= inv; q.w *= inv;
    } else {
        q = {0.0f, 0.0f, 0.0f, 1.0f};
    }
}

static inline void sfSlerpPose34(
    const SfQuat4f& q0, const float p0[3],
    const SfQuat4f& q1In, const float p1[3],
    float alpha, float outM[3][4]
) {
    alpha = sfClampf(alpha, 0.0f, 1.0f);
    SfQuat4f q1 = q1In;
    float dot = q0.x * q1.x + q0.y * q1.y + q0.z * q1.z + q0.w * q1.w;
    if (dot < 0.0f) {
        dot = -dot;
        q1.x = -q1.x; q1.y = -q1.y; q1.z = -q1.z; q1.w = -q1.w;
    }
    // Exact constant-angular-velocity SLERP using freestanding minimax acos + sin (zero libm calls)
    float w0 = 1.0f - alpha;
    float w1 = alpha;
    if (dot < 0.9995f) {
        const float theta = sfAcosNonNeg(dot);
        const float sinTheta = sfSinRad(theta);
        if (sinTheta > 1e-4f) {
            const float invSin = 1.0f / sinTheta;
            w0 = sfSinRad((1.0f - alpha) * theta) * invSin;
            w1 = sfSinRad(alpha * theta) * invSin;
        }
    }
    SfQuat4f qt{
        w0 * q0.x + w1 * q1.x,
        w0 * q0.y + w1 * q1.y,
        w0 * q0.z + w1 * q1.z,
        w0 * q0.w + w1 * q1.w,
    };
    float n2 = qt.x * qt.x + qt.y * qt.y + qt.z * qt.z + qt.w * qt.w;
    if (n2 > 1e-12f) {
        float inv = 1.0f / __builtin_sqrtf(n2);
        qt.x *= inv; qt.y *= inv; qt.z *= inv; qt.w *= inv;
    } else {
        qt = {0.0f, 0.0f, 0.0f, 1.0f};
    }
    float r3[9]{};
    sfQuatToMat3(qt, r3);
    for (int r = 0; r < 3; ++r) {
        outM[r][0] = r3[r * 3 + 0];
        outM[r][1] = r3[r * 3 + 1];
        outM[r][2] = r3[r * 3 + 2];
        outM[r][3] = p0[r] + alpha * (p1[r] - p0[r]);
    }
}

// Timestamped HMD standing-pose history ring for aligning poses to exact eye exposure timestamps.
struct SfPoseHistoryRing {
    static constexpr uint32_t kCap = 64u;
    struct Entry {
        uint64_t monoNs;
        SfQuat4f q;
        float    p[3];
        float    m[3][4];
    };
    Entry    buf[kCap]{};
    uint32_t count = 0u;
    uint32_t head  = 0u; // index of next write

    void clear() {
        count = 0u;
        head = 0u;
    }

    void push(uint64_t monoNs, const float m[3][4]) {
        if (!sfIsRigidMat34(m)) return;
        if (count > 0u) {
            uint32_t lastIdx = (head + kCap - 1u) % kCap;
            if (monoNs <= buf[lastIdx].monoNs) {
                if (buf[lastIdx].monoNs - monoNs > 500000000ULL) {
                    clear();
                } else {
                    return;
                }
            }
        }
        Entry& e = buf[head];
        e.monoNs = monoNs;
        sfMat34ToQuat(m, e.q);
        e.p[0] = m[0][3]; e.p[1] = m[1][3]; e.p[2] = m[2][3];
        sfMemcpyRaw(e.m, m, sizeof(e.m));
        head = (head + 1u) % kCap;
        if (count < kCap) ++count;
    }

    bool lookupAt(uint64_t targetMonoNs, float outM[3][4], float& outTimingSkewSec) const {
        if (count == 0u) return false;
        uint32_t oldestIdx = (count < kCap) ? 0u : head;
        uint32_t newestIdx = (head + kCap - 1u) % kCap;

        if (targetMonoNs <= buf[oldestIdx].monoNs) {
            double skew = static_cast<double>(buf[oldestIdx].monoNs - targetMonoNs) * 1e-9;
            if (skew > 0.035) return false;
            sfMemcpyRaw(outM, buf[oldestIdx].m, sizeof(buf[oldestIdx].m));
            outTimingSkewSec = static_cast<float>(skew);
            return true;
        }
        if (targetMonoNs >= buf[newestIdx].monoNs) {
            double skew = static_cast<double>(targetMonoNs - buf[newestIdx].monoNs) * 1e-9;
            if (skew > 0.035) return false;
            sfMemcpyRaw(outM, buf[newestIdx].m, sizeof(buf[newestIdx].m));
            outTimingSkewSec = static_cast<float>(skew);
            return true;
        }

        for (uint32_t i = 0u; i + 1u < count; ++i) {
            uint32_t idx0 = (oldestIdx + i) % kCap;
            uint32_t idx1 = (oldestIdx + i + 1u) % kCap;
            if (targetMonoNs >= buf[idx0].monoNs && targetMonoNs <= buf[idx1].monoNs) {
                uint64_t span = buf[idx1].monoNs - buf[idx0].monoNs;
                if (span > 120000000ULL) return false; // Reject interpolation across missing-history gaps (>120 ms)
                float alpha = (span > 0ULL)
                    ? static_cast<float>(static_cast<double>(targetMonoNs - buf[idx0].monoNs) / static_cast<double>(span))
                    : 0.0f;
                sfSlerpPose34(buf[idx0].q, buf[idx0].p, buf[idx1].q, buf[idx1].p, alpha, outM);
                outTimingSkewSec = (span > 20000000ULL) ? static_cast<float>(span) * 0.25e-9f : 0.0005f;
                return true;
            }
        }
        return false;
    }
};

// Closed-form 3x3 symmetric / general matrix inverse; returns false if singular.
static inline bool sfInvertMat3(const double A[3][3], double invOut[3][3]) {
    const double c00 =  (A[1][1] * A[2][2] - A[1][2] * A[2][1]);
    const double c01 = -(A[1][0] * A[2][2] - A[1][2] * A[2][0]);
    const double c02 =  (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    const double c10 = -(A[0][1] * A[2][2] - A[0][2] * A[2][1]);
    const double c11 =  (A[0][0] * A[2][2] - A[0][2] * A[2][0]);
    const double c12 = -(A[0][0] * A[2][1] - A[0][1] * A[2][0]);
    const double c20 =  (A[0][1] * A[1][2] - A[0][2] * A[1][1]);
    const double c21 = -(A[0][0] * A[1][2] - A[0][2] * A[1][0]);
    const double c22 =  (A[0][0] * A[1][1] - A[0][1] * A[1][0]);
    const double det = A[0][0] * c00 + A[0][1] * c01 + A[0][2] * c02;
    if (!__builtin_isfinite(det) || __builtin_fabs(det) < 1e-12) return false;
    const double invDet = 1.0 / det;
    invOut[0][0] = c00 * invDet; invOut[0][1] = c10 * invDet; invOut[0][2] = c20 * invDet;
    invOut[1][0] = c01 * invDet; invOut[1][1] = c11 * invDet; invOut[1][2] = c21 * invDet;
    invOut[2][0] = c02 * invDet; invOut[2][1] = c12 * invDet; invOut[2][2] = c22 * invDet;
    return true;
}

// Gauss-Jordan 4x4 solver & inverse for small SPD information matrices.
static inline bool sfInvertMat4(const double A[4][4], double invOut[4][4]) {
    double aug[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) aug[r][c] = A[r][c];
        aug[r][4 + r] = 1.0;
    }
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        double best = __builtin_fabs(aug[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            double v = __builtin_fabs(aug[r][col]);
            if (v > best) { best = v; piv = r; }
        }
        if (!__builtin_isfinite(best) || best < 1e-12) return false;
        if (piv != col) {
            for (int c = 0; c < 8; ++c) {
                double tmp = aug[col][c];
                aug[col][c] = aug[piv][c];
                aug[piv][c] = tmp;
            }
        }
        const double invPiv = 1.0 / aug[col][col];
        for (int c = 0; c < 8; ++c) aug[col][c] *= invPiv;
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            const double f = aug[r][col];
            for (int c = 0; c < 8; ++c) aug[r][c] -= f * aug[col][c];
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) invOut[r][c] = aug[r][4 + c];
    }
    return true;
}

// Click-free, observability-gated passive eye calibrator (Astra Sections 7-10).
// Operates strictly on pre-Usercal CDSP optical rays (immune to controller-click poisoning).
struct SfPassiveEyeCalibrator {
    static constexpr uint32_t kMaxFixSamples = 24u;
    // Marginal Fisher information threshold (rad^-2): requires genuine <= ~4.5 deg data std before updating mode!
    static constexpr double   kMinMarginalInfo = 160.0;

    struct FixSample {
        float R[3][3];       // HMD rotation at exact eye exposure time
        float cWorld[3];     // Measured eye (or cyclopean) world position at exposure time
        float zCyc[2];       // Optical tangent (zx, zy) of the measured eye(s)
        float sEye;          // 0.0 = binocular cyclopean, +1.0 = Left-only, -1.0 = Right-only
        float refDistM;      // Slant distance along ray to screen / fixation target
        float sigmaRad;      // Combined measurement + timing angular std (rad)
    };

    bool     diffInitialized  = false;
    uint32_t calibEpoch       = 1u;
    uint32_t lastSeq          = 0u;
    uint32_t lastLearnedSeq   = 0u;
    uint64_t lastSampleNs     = 0ULL;
    bool     skipNextGapReset = false;

    // Differential binocular kappa alignment (observable every binocular sample via stereo epipolar + vergence):
    float alphaDiff    = 0.0f;   // +s_e * alphaDiff horizontal nasalward kappa (rad)
    float betaDiff     = 0.0f;   // +s_e * betaDiff vertical differential kappa (rad)
    float varAlphaDiff = 0.04f;
    float varBetaDiff  = 0.04f;

    // Common-mode spherical & tangent calibration x = [alphaCommon, betaCommon, logGain, roll]:
    //   +alphaCommon = rightward yaw (rad), +betaCommon = upward pitch (rad)
    float  x[4]             = {0.0f, 0.0f, 0.0f, 0.0f};
    float  personalPrior[2] = {0.0f, 0.0f}; // Clean low-RMS personal visual-axis offset prior (alpha, beta)
    bool   hasPersonalPrior = false;
    double cov[4][4]        = {};

    // Epipolar fit-slip monitoring state:
    uint32_t epiResidualStreak = 0u;

    // Active fixation window accumulator:
    FixSample fixBuf[kMaxFixSamples]{};
    uint32_t  fixCount         = 0u;
    uint8_t   activeFixEyeMask = 0u;
    uint64_t  lastFixSampleNs  = 0ULL;
    float     fixAnchorWorld[3]= {0.0f, 0.0f, 0.0f};
    uint32_t  vorWindowsSolved = 0u;
    float     lastMeasSigmaRad = 0.018f;
    float     lastTimingSkewS  = 0.0f;

    SfPassiveEyeCalibrator() {
        resetAll();
        calibEpoch = 1u;
    }

    void initPriorCovariance(double sigmaAlphaDeg, double sigmaBetaDeg) {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) cov[r][c] = 0.0;
        const double sa = sigmaAlphaDeg * static_cast<double>(kSfDeg2Rad);
        const double sb = sigmaBetaDeg  * static_cast<double>(kSfDeg2Rad);
        const double sg = 0.020; // ~2.0% log-gain prior std
        const double sr = 1.2 * static_cast<double>(kSfDeg2Rad);
        cov[0][0] = sa * sa;
        cov[1][1] = sb * sb;
        cov[2][2] = sg * sg;
        cov[3][3] = sr * sr;
    }

    void resetAll() {
        diffInitialized = true;
        calibEpoch++;
        lastSeq = 0u;
        lastLearnedSeq = 0u;
        lastSampleNs = 0ULL;
        skipNextGapReset = false;
        alphaDiff = 0.0f;
        betaDiff = 0.0f;
        varAlphaDiff = 0.0004f; // ~1.1 deg factory-calibrated differential prior
        varBetaDiff = 0.0004f;
        x[0] = hasPersonalPrior ? personalPrior[0] : 0.0f;
        x[1] = hasPersonalPrior ? personalPrior[1] : 0.0f;
        x[2] = x[3] = 0.0f;
        initPriorCovariance(hasPersonalPrior ? 0.85 : 1.1, hasPersonalPrior ? 0.90 : 1.2);
        epiResidualStreak = 0u;
        fixCount = 0u;
        activeFixEyeMask = 0u;
        lastFixSampleNs = 0ULL;
        vorWindowsSolved = 0u;
        lastMeasSigmaRad = 0.018f;
        lastTimingSkewS = 0.0f;
    }

    void clearFixationWindow() {
        fixCount = 0u;
        activeFixEyeMask = 0u;
        lastFixSampleNs = 0ULL;
    }

    // Updates the clean personal visual-axis offset prior (derived strictly from unpoisoned low-RMS solves).
    void setPersonalVisualPrior(float alphaRad, float betaRad) {
        const float kMaxPrior = 13.5f * kSfDeg2Rad;
        if (!__builtin_isfinite(alphaRad) || !__builtin_isfinite(betaRad)) return;
        const float clampedA = sfClampf(alphaRad, -kMaxPrior, +kMaxPrior);
        const float clampedB = sfClampf(betaRad,  -kMaxPrior, +kMaxPrior);
        const bool changed = !hasPersonalPrior ||
                             __builtin_fabsf(clampedA - personalPrior[0]) > 1e-5f ||
                             __builtin_fabsf(clampedB - personalPrior[1]) > 1e-5f;
        personalPrior[0] = clampedA;
        personalPrior[1] = clampedB;
        hasPersonalPrior = true;
        if (vorWindowsSolved == 0u && changed) {
            x[0] = personalPrior[0];
            x[1] = personalPrior[1];
            initPriorCovariance(0.85, 0.90);
        }
    }

    // Rebases passive residual state to identity once `preDir -> baseDir` incorporates an accepted per-eye Usercal baseline.
    void onBaselineRebased() {
        hasPersonalPrior = false;
        personalPrior[0] = personalPrior[1] = 0.0f;
        alphaDiff = 0.0f;
        betaDiff = 0.0f;
        varAlphaDiff = 0.0003f;
        varBetaDiff = 0.0003f;
        x[0] = x[1] = x[2] = x[3] = 0.0f;
        initPriorCovariance(0.35, 0.35);
        vorWindowsSolved = 0u;
        fixCount = 0u;
        activeFixEyeMask = 0u;
        lastFixSampleNs = 0ULL;
        epiResidualStreak = 0u;
    }

    // Triggered ONLY on genuine HMD off->on physical re-wear or sustained epipolar slip (NEVER Dashboard visits!):
    void onFitChanged(bool fromExplicitEvent = false) {
        calibEpoch++;
        alphaDiff = 0.0f;
        betaDiff = 0.0f;
        varAlphaDiff = 0.0004f;
        varBetaDiff  = 0.0004f;
        x[0] = hasPersonalPrior ? personalPrior[0] : 0.0f;
        x[1] = hasPersonalPrior ? personalPrior[1] : 0.0f;
        x[2] = x[3] = 0.0f;
        initPriorCovariance(hasPersonalPrior ? 0.85 : 1.2, hasPersonalPrior ? 0.90 : 1.4);
        vorWindowsSolved = 0u;
        lastMeasSigmaRad = 0.018f;
        lastTimingSkewS  = 0.0f;
        fixCount = 0u;
        activeFixEyeMask = 0u;
        lastFixSampleNs = 0ULL;
        epiResidualStreak = 0u;
        if (fromExplicitEvent) skipNextGapReset = true;
    }

    // Evaluates calibrated head-space unit gaze ray `outQ` for eye `e` (0=Left, 1=Right) or cyclopean (`s_e = 0`).
    static void evalForwardRay(
        const float params4[4], float aDiff, float bDiff, float sEye,
        float zx, float zy, float outQ[3]
    ) {
        const float g  = sfExpSmall(params4[2]);
        const float cr = sfCosRad(params4[3]);
        const float sr = sfSinRad(params4[3]);
        const float tx = g * (cr * zx - sr * zy) + sEye * aDiff;
        const float ty = g * (sr * zx + cr * zy) + sEye * bDiff;
        float u[3] = {tx, ty, -1.0f};
        if (!sfNormalize3(u)) {
            outQ[0] = 0.0f; outQ[1] = 0.0f; outQ[2] = -1.0f;
            return;
        }
        // Apply spherical common rotation R_y(-alphaCommon) * R_x(+betaCommon) * u:
        const float ca = sfCosRad(params4[0]), sa = sfSinRad(params4[0]);
        const float cb = sfCosRad(params4[1]), sb = sfSinRad(params4[1]);
        // v = R_x(+betaCommon) * u
        const float vx = u[0];
        const float vy = cb * u[1] - sb * u[2];
        const float vz = sb * u[1] + cb * u[2];
        // q = R_y(-alphaCommon) * v
        outQ[0] = ca * vx - sa * vz;
        outQ[1] = vy;
        outQ[2] = sa * vx + ca * vz;
        (void)sfNormalize3(outQ);
    }

    void transformEyeRay(int eye, const float rawDir[3], float outHeadDir[3]) const {
        const float invNegZ = (-rawDir[2] > 0.10f) ? (1.0f / (-rawDir[2])) : 1.0f;
        const float zx = rawDir[0] * invNegZ;
        const float zy = rawDir[1] * invNegZ;
        const float sEye = (eye == 0) ? +1.0f : -1.0f;
        evalForwardRay(x, alphaDiff, betaDiff, sEye, zx, zy, outHeadDir);
    }

    // Attempts an observability-gated Schur-complement calibration update from the accumulated fixation window.
    void solveFixationWindow() {
        const uint32_t N = fixCount;
        fixCount = 0u;
        if (N < 6u) return;

        // Verify genuine 3D head excitation (either angular rotation >= 3.2 deg or translational parallax >= 0.010 rad)
        float maxRotAngle = 0.0f;
        float maxTransRad = 0.0f;
        const FixSample& s0 = fixBuf[0];
        for (uint32_t k = 1u; k < N; ++k) {
            const FixSample& sk = fixBuf[k];
            // Trace(R_0^T R_k) = sum_{i,j} R_0[i][j] * R_k[i][j]
            float tr = 0.0f;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) tr += s0.R[r][c] * sk.R[r][c];
            float cosA = sfClampf(0.5f * (tr - 1.0f), -1.0f, 1.0f);
            float approxAng = __builtin_sqrtf(2.0f * (1.0f - cosA));
            if (approxAng > maxRotAngle) maxRotAngle = approxAng;

            float dx = sk.cWorld[0] - s0.cWorld[0];
            float dy = sk.cWorld[1] - s0.cWorld[1];
            float dz = sk.cWorld[2] - s0.cWorld[2];
            float dTrans = __builtin_sqrtf(dx * dx + dy * dy + dz * dz) / sfClampf(sk.refDistM, 0.5f, 15.0f);
            if (dTrans > maxTransRad) maxTransRad = dTrans;
        }
        if (maxRotAngle < (3.2f * kSfDeg2Rad) && maxTransRad < 0.010f) {
            return; // Zero / negligible head excitation -> preserve state, zero drift!
        }

        // Initialize latent 3D fixation target P_j by averaging finite-distance ray endpoints
        double P[3] = {0.0, 0.0, 0.0};
        for (uint32_t k = 0u; k < N; ++k) {
            float qc[3]{};
            evalForwardRay(x, alphaDiff, betaDiff, fixBuf[k].sEye, fixBuf[k].zCyc[0], fixBuf[k].zCyc[1], qc);
            float w[3] = {
                fixBuf[k].R[0][0] * qc[0] + fixBuf[k].R[0][1] * qc[1] + fixBuf[k].R[0][2] * qc[2],
                fixBuf[k].R[1][0] * qc[0] + fixBuf[k].R[1][1] * qc[1] + fixBuf[k].R[1][2] * qc[2],
                fixBuf[k].R[2][0] * qc[0] + fixBuf[k].R[2][1] * qc[1] + fixBuf[k].R[2][2] * qc[2],
            };
            P[0] += static_cast<double>(fixBuf[k].cWorld[0] + fixBuf[k].refDistM * w[0]);
            P[1] += static_cast<double>(fixBuf[k].cWorld[1] + fixBuf[k].refDistM * w[1]);
            P[2] += static_cast<double>(fixBuf[k].cWorld[2] + fixBuf[k].refDistM * w[2]);
        }
        const double invN = 1.0 / static_cast<double>(N);
        P[0] *= invN; P[1] *= invN; P[2] *= invN;

        // Optimize latent target P_j first with current calibration `x` fixed (2 Gauss-Newton steps)
        for (int pIter = 0; pIter < 2; ++pIter) {
            double Hpp[3][3]{}, gp[3]{};
            for (uint32_t k = 0u; k < N; ++k) {
                const FixSample& sk = fixBuf[k];
                float qc[3]{};
                evalForwardRay(x, alphaDiff, betaDiff, sk.sEye, sk.zCyc[0], sk.zCyc[1], qc);
                double vx = P[0] - sk.cWorld[0], vy = P[1] - sk.cWorld[1], vz = P[2] - sk.cWorld[2];
                // Transform v into head space: v_h = R_k^T * v
                double vhx = sk.R[0][0] * vx + sk.R[1][0] * vy + sk.R[2][0] * vz;
                double vhy = sk.R[0][1] * vx + sk.R[1][1] * vy + sk.R[2][1] * vz;
                double vhz = sk.R[0][2] * vx + sk.R[1][2] * vy + sk.R[2][2] * vz;
                double dist = __builtin_sqrt(vhx * vhx + vhy * vhy + vhz * vhz);
                if (dist < 0.25) continue;
                double invD = 1.0 / dist;
                double qhat[3] = {vhx * invD, vhy * invD, vhz * invD};
                // 3D residual r = qc - qhat; dr/dP = -1/dist * (I - qhat qhat^T) * R_k^T
                double r3[3] = {qc[0] - qhat[0], qc[1] - qhat[1], qc[2] - qhat[2]};
                double r2 = r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2];
                const double cHuber2 = (0.030 * 0.030);
                double wgt = 1.0 / ((1.0 + r2 / cHuber2) * static_cast<double>(sk.sigmaRad * sk.sigmaRad) * 3.0);
                double Jp[3][3]{};
                for (int i = 0; i < 3; ++i) {
                    for (int j = 0; j < 3; ++j) {
                        // d(vh_m)/dP_j = R_k[j][m]
                        double proj = 0.0;
                        for (int m = 0; m < 3; ++m) {
                            double im = (i == m ? 1.0 : 0.0) - qhat[i] * qhat[m];
                            proj += im * static_cast<double>(sk.R[j][m]);
                        }
                        Jp[i][j] = -invD * proj;
                    }
                }
                for (int a = 0; a < 3; ++a) {
                    for (int b = 0; b < 3; ++b) {
                        Hpp[a][b] += wgt * (Jp[0][a] * Jp[0][b] + Jp[1][a] * Jp[1][b] + Jp[2][a] * Jp[2][b]);
                    }
                    gp[a] += wgt * (Jp[0][a] * r3[0] + Jp[1][a] * r3[1] + Jp[2][a] * r3[2]);
                }
            }
            // Weak depth anchor along initial distance so pure rotational VOR never goes singular in Hpp
            Hpp[0][0] += 1e-2; Hpp[1][1] += 1e-2; Hpp[2][2] += 1e-2;
            double HppInv[3][3]{};
            if (!sfInvertMat3(Hpp, HppInv)) return;
            for (int a = 0; a < 3; ++a) {
                P[a] -= (HppInv[a][0] * gp[0] + HppInv[a][1] * gp[1] + HppInv[a][2] * gp[2]);
            }
        }

        // Build full coupled normal equations [Hxx  Hxp; Hpx  Hpp] at (x, P)
        // using smooth Geman-McClure robust loss:
        //   rho(r^2) = 0.5 * c^2 * r^2 / (c^2 + r^2),   w(r^2) = d(rho)/d(0.5*r^2) = c^4 / (c^2 + r^2)^2
        // Exact analytical gradient/weight match + zero discontinuous outlier cutoffs!
        double Hxx[4][4]{}, Hxp[4][3]{}, Hpp[3][3]{};
        double gx[4]{}, gp[3]{};
        double costBefore = 0.0;
        uint32_t validUsed = 0u;
        bool inlierMask[kMaxFixSamples]{};
        const float eps = 1e-4f;
        const double cGm2 = (0.095 * 0.095); // ~5.4 deg Geman-McClure scale (handles up to ~8 deg initial offset)

        for (uint32_t k = 0u; k < N; ++k) {
            const FixSample& sk = fixBuf[k];
            float qc[3]{};
            evalForwardRay(x, alphaDiff, betaDiff, sk.sEye, sk.zCyc[0], sk.zCyc[1], qc);
            double vx = P[0] - sk.cWorld[0], vy = P[1] - sk.cWorld[1], vz = P[2] - sk.cWorld[2];
            double vhx = sk.R[0][0] * vx + sk.R[1][0] * vy + sk.R[2][0] * vz;
            double vhy = sk.R[0][1] * vx + sk.R[1][1] * vy + sk.R[2][1] * vz;
            double vhz = sk.R[0][2] * vx + sk.R[1][2] * vy + sk.R[2][2] * vz;
            double dist = __builtin_sqrt(vhx * vhx + vhy * vhy + vhz * vhz);
            if (dist < 0.25) continue;
            double invD = 1.0 / dist;
            double qhat[3] = {vhx * invD, vhy * invD, vhz * invD};

            double r3[3] = {qc[0] - qhat[0], qc[1] - qhat[1], qc[2] - qhat[2]};
            double r2 = r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2];
            if (r2 > (0.22 * 0.22)) continue; // Reject >12.6 deg gross tracking corruption

            // Account for temporal correlation within a single fixation (~2.5x effective sample correlation)
            const double invMeasVar = 1.0 / (static_cast<double>(sk.sigmaRad * sk.sigmaRad) * 2.5);
            const double denom = cGm2 + r2;
            const double wgt = invMeasVar * (cGm2 * cGm2) / (denom * denom);
            costBefore += 0.5 * invMeasVar * (cGm2 * r2) / denom;
            inlierMask[k] = true;
            ++validUsed;

            // Numerical 3x4 Jacobian Jx = d(qc)/dx (central differences on exact spherical forward model)
            double Jx[3][4]{};
            for (int m = 0; m < 4; ++m) {
                float xp[4] = {x[0], x[1], x[2], x[3]};
                float xm[4] = {x[0], x[1], x[2], x[3]};
                xp[m] += eps;
                xm[m] -= eps;
                float qp[3]{}, qm[3]{};
                evalForwardRay(xp, alphaDiff, betaDiff, sk.sEye, sk.zCyc[0], sk.zCyc[1], qp);
                evalForwardRay(xm, alphaDiff, betaDiff, sk.sEye, sk.zCyc[0], sk.zCyc[1], qm);
                const double inv2Eps = 0.5 / static_cast<double>(eps);
                Jx[0][m] = static_cast<double>(qp[0] - qm[0]) * inv2Eps;
                Jx[1][m] = static_cast<double>(qp[1] - qm[1]) * inv2Eps;
                Jx[2][m] = static_cast<double>(qp[2] - qm[2]) * inv2Eps;
            }

            double Jp[3][3]{};
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 3; ++j) {
                    double proj = 0.0;
                    for (int m = 0; m < 3; ++m) {
                        double im = (i == m ? 1.0 : 0.0) - qhat[i] * qhat[m];
                        proj += im * static_cast<double>(sk.R[j][m]);
                    }
                    Jp[i][j] = -invD * proj;
                }
            }

            for (int a = 0; a < 4; ++a) {
                for (int b = 0; b < 4; ++b) {
                    Hxx[a][b] += wgt * (Jx[0][a] * Jx[0][b] + Jx[1][a] * Jx[1][b] + Jx[2][a] * Jx[2][b]);
                }
                for (int b = 0; b < 3; ++b) {
                    Hxp[a][b] += wgt * (Jx[0][a] * Jp[0][b] + Jx[1][a] * Jp[1][b] + Jx[2][a] * Jp[2][b]);
                }
                gx[a] += wgt * (Jx[0][a] * r3[0] + Jx[1][a] * r3[1] + Jx[2][a] * r3[2]);
            }
            for (int a = 0; a < 3; ++a) {
                for (int b = 0; b < 3; ++b) {
                    Hpp[a][b] += wgt * (Jp[0][a] * Jp[0][b] + Jp[1][a] * Jp[1][b] + Jp[2][a] * Jp[2][b]);
                }
                gp[a] += wgt * (Jp[0][a] * r3[0] + Jp[1][a] * r3[1] + Jp[2][a] * r3[2]);
            }
        }
        if (validUsed < 6u) return;

        // Small depth-direction regularization keeps Hpp well-conditioned (cond < 2e5) under pure rotational VOR
        // without constraining transverse target angles (where Hpp eigenvalues are ~1e3..1e4).
        Hpp[0][0] += 1e-2; Hpp[1][1] += 1e-2; Hpp[2][2] += 1e-2;
        double HppInv[3][3]{};
        if (!sfInvertMat3(Hpp, HppInv)) return;

        // Exact Schur complement: H_obs = H_xx - H_xp * H_pp^{-1} * H_px
        double Hobs[4][4]{}, gobs[4]{};
        for (int a = 0; a < 4; ++a) {
            double tmp[3] = {
                Hxp[a][0] * HppInv[0][0] + Hxp[a][1] * HppInv[1][0] + Hxp[a][2] * HppInv[2][0],
                Hxp[a][0] * HppInv[0][1] + Hxp[a][1] * HppInv[1][1] + Hxp[a][2] * HppInv[2][1],
                Hxp[a][0] * HppInv[0][2] + Hxp[a][1] * HppInv[1][2] + Hxp[a][2] * HppInv[2][2],
            };
            for (int b = 0; b < 4; ++b) {
                Hobs[a][b] = Hxx[a][b] - (tmp[0] * Hxp[b][0] + tmp[1] * Hxp[b][1] + tmp[2] * Hxp[b][2]);
            }
            gobs[a] = gx[a] - (tmp[0] * gp[0] + tmp[1] * gp[1] + tmp[2] * gp[2]);
        }
        for (int a = 0; a < 4; ++a) {
            for (int b = a + 1; b < 4; ++b) {
                double sym = 0.5 * (Hobs[a][b] + Hobs[b][a]);
                Hobs[a][b] = Hobs[b][a] = sym;
            }
            if (Hobs[a][a] < 0.0) Hobs[a][a] = 0.0;
        }

        // Per-parameter marginal Fisher information gate (Astra Section 8.3):
        //   I_m = Hobs[m][m] - Hobs[m, -m] * (Hobs[-m, -m] + reg*I)^{-1} * Hobs[-m, m]
        bool observable[4] = {false, false, false, false};
        bool anyObservable = false;
        for (int m = 0; m < 4; ++m) {
            if (Hobs[m][m] < kMinMarginalInfo) continue;
            double sub[3][3]{}, rhs[3]{};
            int si = 0;
            for (int r = 0; r < 4; ++r) {
                if (r == m) continue;
                rhs[si] = Hobs[m][r];
                int sj = 0;
                for (int c = 0; c < 4; ++c) {
                    if (c == m) continue;
                    sub[si][sj] = Hobs[r][c] + ((si == sj) ? 1.0 : 0.0);
                    ++sj;
                }
                ++si;
            }
            double subInv[3][3]{};
            double margInfo = Hobs[m][m];
            if (sfInvertMat3(sub, subInv)) {
                for (int a = 0; a < 3; ++a)
                    for (int b = 0; b < 3; ++b)
                        margInfo -= rhs[a] * subInv[a][b] * rhs[b];
            }
            if (margInfo >= kMinMarginalInfo) {
                observable[m] = true;
                anyObservable = true;
            }
        }
        if (!anyObservable) return;

        // Zero unobservable rows/columns so poorly excited parameters receive strictly Δx_m == 0!
        for (int a = 0; a < 4; ++a) {
            if (!observable[a]) {
                gobs[a] = 0.0;
                for (int b = 0; b < 4; ++b) Hobs[a][b] = Hobs[b][a] = 0.0;
            }
        }

        double priorInfo[4][4]{};
        if (!sfInvertMat4(cov, priorInfo)) {
            initPriorCovariance(1.8, 2.0);
            if (!sfInvertMat4(cov, priorInfo)) return;
        }

        // Soft personal/factory anchor & gentle process noise floor so covariance never collapses to 0
        const double anchorX[4] = {
            hasPersonalPrior ? static_cast<double>(personalPrior[0]) : 0.0,
            hasPersonalPrior ? static_cast<double>(personalPrior[1]) : 0.0,
            0.0,
            0.0,
        };
        const double kRegDiag[4] = {10.0, 10.0, 1200.0, 800.0};
        double postInfo[4][4]{};
        double rhsTotal[4]{};
        for (int a = 0; a < 4; ++a) {
            for (int b = 0; b < 4; ++b) {
                postInfo[a][b] = 0.96 * priorInfo[a][b] + Hobs[a][b];
            }
            postInfo[a][a] += (observable[a] ? kRegDiag[a] : 1e6);
            rhsTotal[a] = observable[a] ? (gobs[a] + kRegDiag[a] * (static_cast<double>(x[a]) - anchorX[a])) : 0.0;
        }

        double postCov[4][4]{};
        if (!sfInvertMat4(postInfo, postCov)) return;

        float candX[4] = {x[0], x[1], x[2], x[3]};
        const float kMaxStep[4] = {1.15f * kSfDeg2Rad, 1.15f * kSfDeg2Rad, 0.012f, 0.75f * kSfDeg2Rad};
        const float kMaxAbs[4]  = {8.0f  * kSfDeg2Rad, 8.0f  * kSfDeg2Rad, 0.080f, 4.5f  * kSfDeg2Rad};
        for (int a = 0; a < 4; ++a) {
            if (!observable[a]) continue;
            double step = -(postCov[a][0] * rhsTotal[0] + postCov[a][1] * rhsTotal[1] +
                            postCov[a][2] * rhsTotal[2] + postCov[a][3] * rhsTotal[3]);
            float clampedStep = sfClampf(static_cast<float>(step), -kMaxStep[a], +kMaxStep[a]);
            candX[a] = sfClampf(x[a] + clampedStep, -kMaxAbs[a], +kMaxAbs[a]);
        }

        // Verify candidate strictly reduces (or maintains) re-projected target residual on this window!
        double Pcand[3] = {P[0], P[1], P[2]};
        for (int pIter = 0; pIter < 2; ++pIter) {
            double Hpp2[3][3]{}, gp2[3]{};
            for (uint32_t k = 0u; k < N; ++k) {
                const FixSample& sk = fixBuf[k];
                float qc[3]{};
                evalForwardRay(candX, alphaDiff, betaDiff, sk.sEye, sk.zCyc[0], sk.zCyc[1], qc);
                double vx = Pcand[0] - sk.cWorld[0], vy = Pcand[1] - sk.cWorld[1], vz = Pcand[2] - sk.cWorld[2];
                double vhx = sk.R[0][0] * vx + sk.R[1][0] * vy + sk.R[2][0] * vz;
                double vhy = sk.R[0][1] * vx + sk.R[1][1] * vy + sk.R[2][1] * vz;
                double vhz = sk.R[0][2] * vx + sk.R[1][2] * vy + sk.R[2][2] * vz;
                double dist = __builtin_sqrt(vhx * vhx + vhy * vhy + vhz * vhz);
                if (dist < 0.25) continue;
                double invD = 1.0 / dist;
                double qhat[3] = {vhx * invD, vhy * invD, vhz * invD};
                double r3[3] = {qc[0] - qhat[0], qc[1] - qhat[1], qc[2] - qhat[2]};
                double r2 = r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2];
                const double denom = cGm2 + r2;
                double wgt = (cGm2 * cGm2) / ((denom * denom) * static_cast<double>(sk.sigmaRad * sk.sigmaRad) * 2.5);
                double Jp[3][3]{};
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j) {
                        double proj = 0.0;
                        for (int m = 0; m < 3; ++m)
                            proj += ((i == m ? 1.0 : 0.0) - qhat[i] * qhat[m]) * static_cast<double>(sk.R[j][m]);
                        Jp[i][j] = -invD * proj;
                    }
                for (int a = 0; a < 3; ++a) {
                    for (int b = 0; b < 3; ++b)
                        Hpp2[a][b] += wgt * (Jp[0][a] * Jp[0][b] + Jp[1][a] * Jp[1][b] + Jp[2][a] * Jp[2][b]);
                    gp2[a] += wgt * (Jp[0][a] * r3[0] + Jp[1][a] * r3[1] + Jp[2][a] * r3[2]);
                }
            }
            Hpp2[0][0] += 1e-2; Hpp2[1][1] += 1e-2; Hpp2[2][2] += 1e-2;
            double Hpp2Inv[3][3]{};
            if (sfInvertMat3(Hpp2, Hpp2Inv)) {
                for (int a = 0; a < 3; ++a)
                    Pcand[a] -= (Hpp2Inv[a][0] * gp2[0] + Hpp2Inv[a][1] * gp2[1] + Hpp2Inv[a][2] * gp2[2]);
            }
        }

        // Evaluate `costAfter` on the exact same `inlierMask` set so candidate steps cannot game outlier cutoffs!
        double costAfter = 0.0;
        for (uint32_t k = 0u; k < N; ++k) {
            if (!inlierMask[k]) continue;
            const FixSample& sk = fixBuf[k];
            float qc[3]{};
            evalForwardRay(candX, alphaDiff, betaDiff, sk.sEye, sk.zCyc[0], sk.zCyc[1], qc);
            double vx = Pcand[0] - sk.cWorld[0], vy = Pcand[1] - sk.cWorld[1], vz = Pcand[2] - sk.cWorld[2];
            double vhx = sk.R[0][0] * vx + sk.R[1][0] * vy + sk.R[2][0] * vz;
            double vhy = sk.R[0][1] * vx + sk.R[1][1] * vy + sk.R[2][1] * vz;
            double vhz = sk.R[0][2] * vx + sk.R[1][2] * vy + sk.R[2][2] * vz;
            double dist = __builtin_sqrt(vhx * vhx + vhy * vhy + vhz * vhz);
            if (dist < 0.25) continue;
            double invD = 1.0 / dist;
            double qhat[3] = {vhx * invD, vhy * invD, vhz * invD};
            double r3[3] = {qc[0] - qhat[0], qc[1] - qhat[1], qc[2] - qhat[2]};
            double r2 = r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2];
            const double invMeasVar = 1.0 / (static_cast<double>(sk.sigmaRad * sk.sigmaRad) * 2.5);
            costAfter += 0.5 * invMeasVar * (cGm2 * r2) / (cGm2 + r2);
        }

        if (costAfter <= costBefore * 1.002) {
            for (int a = 0; a < 4; ++a) {
                if (observable[a]) x[a] = candX[a];
            }
            // Update covariance only on observable blocks while enforcing minimum variance floor (~0.35 deg)
            const double minVar[4] = {
                (0.35 * kSfDeg2Rad) * (0.35 * kSfDeg2Rad),
                (0.35 * kSfDeg2Rad) * (0.35 * kSfDeg2Rad),
                0.004 * 0.004,
                (0.30 * kSfDeg2Rad) * (0.30 * kSfDeg2Rad),
            };
            for (int a = 0; a < 4; ++a) {
                if (!observable[a]) continue;
                cov[a][a] = postCov[a][a] < minVar[a] ? minVar[a] : postCov[a][a];
                for (int b = 0; b < 4; ++b) {
                    if (a != b && observable[b]) cov[a][b] = cov[b][a] = postCov[a][b];
                }
            }
            ++vorWindowsSolved;
        }
    }

    // Ingests one fresh pre-Usercal (or clean-baseline-anchored) eye-server sample aligned to HMD pose `hmdM`.
    // `knownDepthM > 0` provides optical-axis screen depth (`-headHit.z`) when Theater overlay is active; otherwise 0.
    // `allowLearning == false` (e.g. while Dashboard/HUD tab is open) keeps `lastSeq`/`lastSampleNs` warm
    // without consuming `lastLearnedSeq` or polluting Theater calibration!
    void ingestSample(
        const SfRawEyeServerSample& sample,
        const float hmdM[3][4],
        float ipdMeters,
        float knownDepthM,
        float timingSkewSec,
        bool allowLearning = true,
        const float headEyeOrig[2][3] = nullptr
    ) {
        if (sample.seq != lastSeq) {
            // Detect eye-server restart (`seq` regression) vs genuine HMD off->on physical re-wear:
            // Only treat a >1.5s timestamp gap as HMD removal when `seq` ALSO stalled (>350 ms/frame average),
            // NEVER when `eyetracking` streamed continuously at 15-100 Hz during a Dashboard visit!
            if (lastSeq != 0u && sample.seq < lastSeq) {
                resetAll();
            } else if (lastSampleNs != 0ULL && sample.sampleMonoNs > lastSampleNs) {
                const uint64_t dtNs = sample.sampleMonoNs - lastSampleNs;
                const uint32_t dSeq = sample.seq - lastSeq;
                if (dtNs > 1500000000ULL && (dtNs / static_cast<uint64_t>(dSeq > 0u ? dSeq : 1u)) > 350000000ULL) {
                    if (!skipNextGapReset) {
                        onFitChanged();
                    }
                }
            }
            skipNextGapReset = false;
            lastSeq = sample.seq;
            lastSampleNs = sample.sampleMonoNs;
        }

        if (!allowLearning) {
            fixCount = 0u;
            activeFixEyeMask = 0u;
            return;
        }
        if (sample.seq == lastLearnedSeq) return; // Deduplicate repeated polls of the same sensor exposure!
        lastLearnedSeq = sample.seq;
        lastTimingSkewS = timingSkewSec;

        const bool leftOk  = (sample.validWeight[0] >= 0.55f);
        const bool rightOk = (sample.validWeight[1] >= 0.55f);
        const uint8_t eyeMask = (leftOk ? 1u : 0u) | (rightOk ? 2u : 0u);
        if (eyeMask == 0u) {
            if (fixCount >= 6u) solveFixationWindow();
            fixCount = 0u;
            activeFixEyeMask = 0u;
            return;
        }

        const bool bothValid = (eyeMask == 3u);
        lastMeasSigmaRad = bothValid
                               ? (0.5f * (sample.sigmaRad[0] + sample.sigmaRad[1]))
                               : (leftOk ? sample.sigmaRad[0] : sample.sigmaRad[1]);

        const float B = sfClampf(ipdMeters, 0.050f, 0.078f);
        const float refD = (knownDepthM >= 0.45f && knownDepthM <= 20.0f) ? knownDepthM : 2.5f;

        // 1. Differential binocular refinement (strictly gated on `bothValid`):
        //    Only update differential offsets on mid/far fixations (`dRotX < 0.085 rad`, Z > ~0.75 m) so glancing
        //    at a close controller (~0.35-0.50 m) is never mistaken for horizontal kappa drift!
        float zLx = 0.0f, zLy = 0.0f, zRx = 0.0f, zRy = 0.0f;
        if (leftOk) {
            zLx = sample.rawDir[0][0] / (-sample.rawDir[0][2]);
            zLy = sample.rawDir[0][1] / (-sample.rawDir[0][2]);
        }
        if (rightOk) {
            zRx = sample.rawDir[1][0] / (-sample.rawDir[1][2]);
            zRy = sample.rawDir[1][1] / (-sample.rawDir[1][2]);
        }

        if (bothValid) {
            const float g  = sfExpSmall(x[2]);
            const float cr = sfCosRad(x[3]);
            const float sr = sfSinRad(x[3]);
            const float dRotX = g * (cr * (zLx - zRx) - sr * (zLy - zRy));
            const float dRotY = g * (sr * (zLx - zRx) + cr * (zLy - zRy));

            const float targetDispX   = B / refD; // Left eye nasal (+X) minus Right eye nasal (-X)
            const float measBetaDiff  = -0.5f * dRotY;
            const float measAlphaDiff =  0.5f * (targetDispX - dRotX);
            const float kMaxDiffRad   =  3.0f * kSfDeg2Rad;

            if (dRotX > -0.025f && dRotX < 0.085f && __builtin_fabsf(measBetaDiff) < 0.08f) {
                const float errB = measBetaDiff - betaDiff;
                if (__builtin_fabsf(errB) > 0.065f) {
                    if (++epiResidualStreak >= 16u) onFitChanged();
                } else {
                    epiResidualStreak = 0u;
                }
                const float rVarB = (sample.sigmaRad[0] * sample.sigmaRad[0] + sample.sigmaRad[1] * sample.sigmaRad[1]) + 0.0004f;
                const float wHuberB = 1.0f / (1.0f + (errB * errB) / (0.020f * 0.020f));
                const float kB = sfClampf((varBetaDiff / (varBetaDiff + rVarB)) * wHuberB, 0.002f, 0.04f);
                betaDiff = sfClampf(betaDiff + kB * errB, -kMaxDiffRad, +kMaxDiffRad);
                varBetaDiff = (1.0f - kB) * varBetaDiff + 1e-6f;

                if (knownDepthM >= 0.65f && knownDepthM <= 15.0f && __builtin_fabsf(measAlphaDiff) < 0.045f) {
                    const float errA = measAlphaDiff - alphaDiff;
                    const float rVarA = rVarB + 0.0004f;
                    const float wHuberA = 1.0f / (1.0f + (errA * errA) / (0.020f * 0.020f));
                    const float kA = sfClampf((varAlphaDiff / (varAlphaDiff + rVarA)) * wHuberA, 0.002f, 0.03f);
                    alphaDiff = sfClampf(alphaDiff + kA * errA, -kMaxDiffRad, +kMaxDiffRad);
                    varAlphaDiff = (1.0f - kA) * varAlphaDiff + 1e-6f;
                }
            }
        }

        // 2. Fixation segmentation & accumulation for Schur-complement 3D VOR / parallax calibration
        //    (supports both binocular cyclopean and monocular single-eye windows; splits cleanly on eye-mask change!)
        if (!sfIsRigidMat34(hmdM) || timingSkewSec > 0.015f) return;

        if (fixCount > 0u && activeFixEyeMask != eyeMask) {
            if (fixCount >= 6u) solveFixationWindow();
            fixCount = 0u;
        }
        activeFixEyeMask = eyeMask;

        float zObsX = 0.0f, zObsY = 0.0f, sEye = 0.0f;
        float headOff[3] = {0.0f, 0.0f, 0.0f};
        if (bothValid) {
            zObsX = 0.5f * (zLx + zRx);
            zObsY = 0.5f * (zLy + zRy);
            sEye  = 0.0f;
            if (headEyeOrig != nullptr) {
                headOff[0] = 0.5f * (headEyeOrig[0][0] + headEyeOrig[1][0]);
                headOff[1] = 0.5f * (headEyeOrig[0][1] + headEyeOrig[1][1]);
                headOff[2] = 0.5f * (headEyeOrig[0][2] + headEyeOrig[1][2]);
            }
        } else {
            const int ei = leftOk ? 0 : 1;
            zObsX = leftOk ? zLx : zRx;
            zObsY = leftOk ? zLy : zRy;
            sEye  = leftOk ? +1.0f : -1.0f;
            if (headEyeOrig != nullptr) {
                sfMemcpyRaw(headOff, headEyeOrig[ei], sizeof(headOff));
            } else {
                headOff[0] = (leftOk ? -0.5f : +0.5f) * B;
            }
        }

        float qc[3]{};
        evalForwardRay(x, alphaDiff, betaDiff, sEye, zObsX, zObsY, qc);

        const float wDir[3] = {
            hmdM[0][0] * qc[0] + hmdM[0][1] * qc[1] + hmdM[0][2] * qc[2],
            hmdM[1][0] * qc[0] + hmdM[1][1] * qc[1] + hmdM[1][2] * qc[2],
            hmdM[2][0] * qc[0] + hmdM[2][1] * qc[1] + hmdM[2][2] * qc[2],
        };
        const float cWorld[3] = {
            hmdM[0][3] + hmdM[0][0] * headOff[0] + hmdM[0][1] * headOff[1] + hmdM[0][2] * headOff[2],
            hmdM[1][3] + hmdM[1][0] * headOff[0] + hmdM[1][1] * headOff[1] + hmdM[1][2] * headOff[2],
            hmdM[2][3] + hmdM[2][0] * headOff[0] + hmdM[2][1] * headOff[1] + hmdM[2][2] * headOff[2],
        };
        // Convert optical-axis plane depth `knownDepthM` (`-headHit.z`) into true ray slant distance `refD / (-qc.z)`!
        const float slantD = (knownDepthM >= 0.45f && knownDepthM <= 20.0f)
                                 ? (refD / sfClampf(-qc[2], 0.35f, 1.0f))
                                 : refD;
        const float X[3] = {
            cWorld[0] + slantD * wDir[0],
            cWorld[1] + slantD * wDir[1],
            cWorld[2] + slantD * wDir[2],
        };

        if (fixCount > 0u) {
            float dx = X[0] - fixAnchorWorld[0];
            float dy = X[1] - fixAnchorWorld[1];
            float dz = X[2] - fixAnchorWorld[2];
            float angDisp = __builtin_sqrtf(dx * dx + dy * dy + dz * dz) / slantD;
            // Allow up to ~6.5 deg apparent anchor excursion so an uncalibrated ~5 deg offset rotating during
            // a wide VOR head turn stays inside one coherent fixation window while real saccades split cleanly!
            if (angDisp > (6.5f * kSfDeg2Rad)) {
                if (fixCount >= 6u) solveFixationWindow();
                fixCount = 0u;
            }
        }

        // Subsample fixation samples to >= 13 ms spacing (~75 Hz max) to limit temporal correlation
        if (fixCount > 0u && sample.sampleMonoNs > lastFixSampleNs &&
            (sample.sampleMonoNs - lastFixSampleNs) < 13000000ULL) {
            return;
        }

        if (fixCount == 0u) {
            sfMemcpyRaw(fixAnchorWorld, X, sizeof(fixAnchorWorld));
        }
        FixSample& fs = fixBuf[fixCount++];
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) fs.R[r][c] = hmdM[r][c];
        sfMemcpyRaw(fs.cWorld, cWorld, sizeof(fs.cWorld));
        fs.zCyc[0] = zObsX;
        fs.zCyc[1] = zObsY;
        fs.sEye = sEye;
        fs.refDistM = slantD;
        // Inflate per-sample solver sigma (capped to realistic <=0.92 deg CDSP optical jitter so 15 Hz pre-UKF
        // `dirVar` saturation `0.075 rad` never starves Fisher information `kMinMarginalInfo`) with timing skew!
        const float effRaySigma = sfClampf(lastMeasSigmaRad, 0.010f, 0.016f);
        const float sigT = 1.5f * timingSkewSec;
        fs.sigmaRad = __builtin_sqrtf(effRaySigma * effRaySigma + sigT * sigT);
        lastFixSampleNs = sample.sampleMonoNs;

        if (fixCount >= 20u) {
            solveFixationWindow();
        }
    }

    // Computes conservative 99% circular protection margin in degrees: sqrt(9.2103 * lambda_max(Sigma_gaze)).
    float protectionMarginDeg() const {
        const double a = cov[0][0];
        const double b = cov[0][1];
        const double d = cov[1][1];
        const double tr = a + d;
        const double disc = __builtin_sqrt((a - d) * (a - d) + 4.0 * b * b);
        const double lamMax = 0.5 * (tr + disc);
        const double measVar = static_cast<double>(lastMeasSigmaRad * lastMeasSigmaRad);
        const double timeVar = static_cast<double>((1.5f * lastTimingSkewS) * (1.5f * lastTimingSkewS));
        const double eps99Rad = __builtin_sqrt(9.2103 * (lamMax + 0.25 * measVar + timeVar));
        return sfClampf(static_cast<float>(eps99Rad * static_cast<double>(kSfRad2Deg)), 1.0f, 7.5f);
    }

    // Calibration + pose-timing uncertainty margin (degrees) decoupled from raw pre-UKF CDSP single-frame `dirVar`
    // saturation (`0.075 rad == 4.30 deg` at 15 Hz), suitable for bounded rendering cone sizing.
    float calibAndTimingMarginDeg() const {
        const double a = cov[0][0];
        const double b = cov[0][1];
        const double d = cov[1][1];
        const double tr = a + d;
        const double disc = __builtin_sqrt((a - d) * (a - d) + 4.0 * b * b);
        const double lamMax = 0.5 * (tr + disc);
        const double timeVar = static_cast<double>((1.5f * lastTimingSkewS) * (1.5f * lastTimingSkewS));
        const double eps99Rad = __builtin_sqrt(9.2103 * (lamMax + timeVar));
        return sfClampf(static_cast<float>(eps99Rad * static_cast<double>(kSfRad2Deg)), 1.0f, 3.5f);
    }

    uint8_t confidencePercent() const {
        float m = calibAndTimingMarginDeg();
        float pct = 98.0f - (m - 1.0f) * (58.0f / 2.5f);
        int ip = static_cast<int>(sfClampf(pct, 25.0f, 99.0f));
        return static_cast<uint8_t>(ip);
    }
};

// Projects a calibrated head-space 3D fixation point into OpenVR rendering-eye clip NDC [-1..1] (+X right, +Y up),
// accounting for rendering `eyeToHead` offset/rotation (exact inverse of `sfUnprojectOpenVrEyeRay`).
static inline bool sfProjectHeadPointToOpenVrNdc(
    const float headPoint[3],
    const float eyeToHead[3][4],
    float p00, float p11, float p02, float p12,
    float outNdc[2]
) {
    if (__builtin_fabsf(p00) < 1e-4f || __builtin_fabsf(p11) < 1e-4f) return false;
    // Vector from rendering eye origin `eyeToHead[:, 3]` to `headPoint` in head space:
    const float vx = headPoint[0] - eyeToHead[0][3];
    const float vy = headPoint[1] - eyeToHead[1][3];
    const float vz = headPoint[2] - eyeToHead[2][3];
    // Rotate into rendering-eye space via R_eyeToHead^T:
    const float ex = eyeToHead[0][0] * vx + eyeToHead[1][0] * vy + eyeToHead[2][0] * vz;
    const float ey = eyeToHead[0][1] * vx + eyeToHead[1][1] * vy + eyeToHead[2][1] * vz;
    const float ez = eyeToHead[0][2] * vx + eyeToHead[1][2] * vy + eyeToHead[2][2] * vz;
    if (-ez <= 0.05f) return false;
    const float invNegZ = 1.0f / (-ez);
    outNdc[0] = p00 * (ex * invNegZ) - p02;
    outNdc[1] = p11 * (ey * invNegZ) - p12;
    return __builtin_isfinite(outNdc[0]) && __builtin_isfinite(outNdc[1]) &&
           __builtin_fabsf(outNdc[0]) <= 1.5f && __builtin_fabsf(outNdc[1]) <= 1.5f;
}
