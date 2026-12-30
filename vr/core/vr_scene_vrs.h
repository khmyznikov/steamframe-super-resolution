// Freestanding stereo VR scene Variable Rate Shading (`VK_KHR_fragment_shading_rate`) tile generators.
// Supports:
//   1. Independent per-eye passes (`Left` / `Right` eye targets at `eyeW x eyeH`)
//   2. Side-by-Side (`SBS`) single-layer stereo atlases (`2*eyeW x eyeH`)
//   3. `VK_KHR_multiview` (`viewMask = 0x3`) shared single-layer binocular union (`min(rateL, rateR)`)
// Must remain 100% freestanding / Android Bionic -nostdinc clean (no STL, no libm).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "flat_vrs.h"

enum SfVrSceneEyeSlot : uint8_t {
    SF_VR_VRS_EYE_LEFT   = 0u,
    SF_VR_VRS_EYE_RIGHT  = 1u,
    SF_VR_VRS_EYE_SBS    = 2u, // Side-by-Side [0..0.5) = Left, [0.5..1.0] = Right
    SF_VR_VRS_EYE_UNION  = 3u, // Multiview / shared-FB conservative union min(rateL, rateR)
};

static inline uint8_t sfVrSceneClassifyTile(
    float dx2, float dy2, float rFoveaSq, float rMidSq, uint8_t outerByte
) {
    const float d2 = dx2 + dy2;
    if (d2 <= rFoveaSq) {
        return kSfFlatVrsRate1x1;
    }
    if (d2 <= rMidSq) {
        // Balanced (outer 2x2) uses radial 2x1 (left/right) & 1x2 (up/down) parafovea; Perf (outer 4x4) uses 2x2 mid-ring
        if (outerByte == kSfFlatVrsRate4x4) return kSfFlatVrsRate2x2;
        return (dx2 >= dy2) ? kSfFlatVrsRate2x1 : kSfFlatVrsRate1x2;
    }
    return outerByte;
}

static inline uint8_t sfVrSceneFinestRate(uint8_t bL, uint8_t bR) {
    const uint8_t w = ((bL >> 2u) < (bR >> 2u)) ? (bL >> 2u) : (bR >> 2u);
    const uint8_t h = ((bL & 3u)  < (bR & 3u))  ? (bL & 3u)  : (bR & 3u);
    return static_cast<uint8_t>((w << 2u) | h);
}

static inline void sfVrSceneCountTile(uint8_t b, uint32_t& c1, uint32_t& c2, uint32_t& c4) {
    if (b == kSfFlatVrsRate1x1) ++c1;
    else if (b == kSfFlatVrsRate4x4) ++c4;
    else ++c2;
}

static constexpr uint32_t kSfVrScenePrecompCols = 512u; // Covers up to 4096 px wide render targets

#if SF_VRS_HAS_NEON
static inline uint32x4_t sfVrSceneClassifyTile4(
    float32x4_t vdx2, float32x4_t vdy2,
    float32x4_t vr1Sq, float32x4_t vr2Sq, uint8_t outerByte
) {
    const float32x4_t vd2   = vaddq_f32(vdx2, vdy2);
    const uint32x4_t  m1    = vcleq_f32(vd2, vr1Sq);
    const uint32x4_t  mMid  = vcleq_f32(vd2, vr2Sq);
    uint32x4_t midBytes;
    if (outerByte == kSfFlatVrsRate4x4) {
        midBytes = vdupq_n_u32(kSfFlatVrsRate2x2);
    } else {
        midBytes = vbslq_u32(vcgeq_f32(vdx2, vdy2),
                             vdupq_n_u32(kSfFlatVrsRate2x1),
                             vdupq_n_u32(kSfFlatVrsRate1x2));
    }
    return vbslq_u32(m1, vdupq_n_u32(kSfFlatVrsRate1x1),
                     vbslq_u32(mMid, midBytes, vdupq_n_u32(outerByte)));
}

static inline void sfVrSceneStoreAndCount4(
    uint8_t* dst4, uint32x4_t b4, uint8_t outerByte,
    uint32x4_t& vc1, uint32x4_t& vc4
) {
    vc1 = vsubq_u32(vc1, vceqq_u32(b4, vdupq_n_u32(kSfFlatVrsRate1x1)));
    if (outerByte == kSfFlatVrsRate4x4) {
        vc4 = vsubq_u32(vc4, vceqq_u32(b4, vdupq_n_u32(kSfFlatVrsRate4x4)));
    }
    const uint16x4_t b16 = vmovn_u32(b4);
    const uint8x8_t  b8  = vmovn_u16(vcombine_u16(b16, b16));
    const uint32_t   packed = vget_lane_u32(vreinterpret_u32_u8(b8), 0);
    __builtin_memcpy(dst4, &packed, sizeof(packed));
}
#endif

// Generates a single-eye `R8_UINT` shading-rate map (`8x8` tiles) centered at `VkImage` UV `(uGaze, vGaze)`.
static inline void sfVrSceneVrsGenerateEyeMap(
    uint8_t* dst, uint32_t renderW, uint32_t renderH,
    float uGaze, float vGaze,
    float foveaRadiusNormH, float midRadiusNormH,
    uint32_t maxFragmentSize, bool allow4x4,
    SfFlatVrsMapStats* outStats = nullptr
) {
    uint32_t rateW = 0u, rateH = 0u;
    sfFlatVrsRateExtent(renderW, renderH, rateW, rateH);
    const uint32_t total = rateW * rateH;
    if (!dst || total == 0u || renderW == 0u || renderH == 0u) {
        if (outStats) *outStats = {0u, 0u, 0u, 0u};
        return;
    }
    if (maxFragmentSize < 2u) {
        sfFlatVrsFillNeutral(dst, total, outStats);
        return;
    }

    const uint8_t outerByte = (maxFragmentSize >= 4u && allow4x4) ? kSfFlatVrsRate4x4 : kSfFlatVrsRate2x2;
    const float invW = 1.0f / static_cast<float>(renderW);
    const float invH = 1.0f / static_cast<float>(renderH);
    const float aspect = static_cast<float>(renderW) * invH;
    const float r1 = (foveaRadiusNormH < 0.10f) ? 0.10f : foveaRadiusNormH;
    const float r2 = (midRadiusNormH < r1 + 0.08f) ? (r1 + 0.08f) : midRadiusNormH;
    const float r1Sq = r1 * r1;
    const float r2Sq = r2 * r2;

    float dx2Pre[kSfVrScenePrecompCols];
    const uint32_t preCols = (rateW <= kSfVrScenePrecompCols) ? rateW : 0u;
    for (uint32_t tx = 0u; tx < preCols; ++tx) {
        uint32_t x0 = tx * 8u;
        uint32_t x1 = (x0 + 8u <= renderW) ? (x0 + 8u) : renderW;
        const float u = (0.5f * static_cast<float>(x0 + x1)) * invW;
        const float dx = (u - uGaze) * aspect;
        dx2Pre[tx] = dx * dx;
    }

    uint32_t c1 = 0u, c2 = 0u, c4 = 0u;
#if SF_VRS_HAS_NEON
    const float32x4_t vr1Sq = vdupq_n_f32(r1Sq);
    const float32x4_t vr2Sq = vdupq_n_f32(r2Sq);
#endif
    for (uint32_t ty = 0u; ty < rateH; ++ty) {
        uint32_t y0 = ty * 8u;
        uint32_t y1 = (y0 + 8u <= renderH) ? (y0 + 8u) : renderH;
        const float v = (0.5f * static_cast<float>(y0 + y1)) * invH;
        const float dy = v - vGaze;
        const float dy2 = dy * dy;
        uint8_t* row = dst + ty * rateW;
        uint32_t tx = 0u;
#if SF_VRS_HAS_NEON
        if (preCols > 0u) {
            const float32x4_t vdy2 = vdupq_n_f32(dy2);
            uint32x4_t vc1 = vdupq_n_u32(0u);
            uint32x4_t vc4 = vdupq_n_u32(0u);
            for (; tx + 4u <= preCols; tx += 4u) {
                const float32x4_t vdx2 = vld1q_f32(dx2Pre + tx);
                const uint32x4_t b4 = sfVrSceneClassifyTile4(vdx2, vdy2, vr1Sq, vr2Sq, outerByte);
                sfVrSceneStoreAndCount4(row + tx, b4, outerByte, vc1, vc4);
            }
            const uint32_t rc1 = vaddvq_u32(vc1);
            const uint32_t rc4 = (outerByte == kSfFlatVrsRate4x4) ? vaddvq_u32(vc4) : 0u;
            c1 += rc1;
            c4 += rc4;
            c2 += (tx - rc1 - rc4);
        }
#endif
        for (; tx < rateW; ++tx) {
            float dx2;
            if (tx < preCols) {
                dx2 = dx2Pre[tx];
            } else {
                uint32_t x0 = tx * 8u;
                uint32_t x1 = (x0 + 8u <= renderW) ? (x0 + 8u) : renderW;
                const float u = (0.5f * static_cast<float>(x0 + x1)) * invW;
                const float dx = (u - uGaze) * aspect;
                dx2 = dx * dx;
            }
            const uint8_t b = sfVrSceneClassifyTile(dx2, dy2, r1Sq, r2Sq, outerByte);
            row[tx] = b;
            sfVrSceneCountTile(b, c1, c2, c4);
        }
    }
    if (outStats) *outStats = {total, c1, c2, c4};
}

// Generates a Side-by-Side (`2*eyeW x eyeH`) single-layer stereo atlas map (`[0..0.5)` = Left, `[0.5..1.0]` = Right).
static inline void sfVrSceneVrsGenerateSbsMap(
    uint8_t* dst, uint32_t renderW, uint32_t renderH,
    float uLeft, float vLeft, float uRight, float vRight,
    float foveaRadiusNormH, float midRadiusNormH,
    uint32_t maxFragmentSize, bool allow4x4,
    SfFlatVrsMapStats* outStats = nullptr
) {
    uint32_t rateW = 0u, rateH = 0u;
    sfFlatVrsRateExtent(renderW, renderH, rateW, rateH);
    const uint32_t total = rateW * rateH;
    if (!dst || total == 0u || renderW == 0u || renderH == 0u) {
        if (outStats) *outStats = {0u, 0u, 0u, 0u};
        return;
    }
    if (maxFragmentSize < 2u) {
        sfFlatVrsFillNeutral(dst, total, outStats);
        return;
    }

    const uint8_t outerByte = (maxFragmentSize >= 4u && allow4x4) ? kSfFlatVrsRate4x4 : kSfFlatVrsRate2x2;
    const float invW = 1.0f / static_cast<float>(renderW);
    const float invH = 1.0f / static_cast<float>(renderH);
    const float eyeAspect = (0.5f * static_cast<float>(renderW)) * invH;
    const float r1 = (foveaRadiusNormH < 0.10f) ? 0.10f : foveaRadiusNormH;
    const float r2 = (midRadiusNormH < r1 + 0.08f) ? (r1 + 0.08f) : midRadiusNormH;
    const float r1Sq = r1 * r1;
    const float r2Sq = r2 * r2;

    float dx2Pre[kSfVrScenePrecompCols];
    const uint32_t preCols = (rateW <= kSfVrScenePrecompCols) ? rateW : 0u;
    uint32_t splitTx = preCols;
    for (uint32_t tx = 0u; tx < preCols; ++tx) {
        uint32_t x0 = tx * 8u;
        uint32_t x1 = (x0 + 8u <= renderW) ? (x0 + 8u) : renderW;
        const float uAtlas = (0.5f * static_cast<float>(x0 + x1)) * invW;
        if (uAtlas < 0.5f) {
            const float dx = (uAtlas * 2.0f - uLeft) * eyeAspect;
            dx2Pre[tx] = dx * dx;
        } else {
            if (splitTx == preCols) splitTx = tx;
            const float dx = ((uAtlas - 0.5f) * 2.0f - uRight) * eyeAspect;
            dx2Pre[tx] = dx * dx;
        }
    }

    uint32_t c1 = 0u, c2 = 0u, c4 = 0u;
#if SF_VRS_HAS_NEON
    const float32x4_t vr1Sq = vdupq_n_f32(r1Sq);
    const float32x4_t vr2Sq = vdupq_n_f32(r2Sq);
#endif
    for (uint32_t ty = 0u; ty < rateH; ++ty) {
        uint32_t y0 = ty * 8u;
        uint32_t y1 = (y0 + 8u <= renderH) ? (y0 + 8u) : renderH;
        const float v = (0.5f * static_cast<float>(y0 + y1)) * invH;
        const float dyL = v - vLeft;
        const float dyR = v - vRight;
        const float dyL2 = dyL * dyL;
        const float dyR2 = dyR * dyR;
        uint8_t* row = dst + ty * rateW;

        if (preCols > 0u) {
            uint32_t tx = 0u;
#if SF_VRS_HAS_NEON
            const float32x4_t vdyL2 = vdupq_n_f32(dyL2);
            const float32x4_t vdyR2 = vdupq_n_f32(dyR2);
            uint32x4_t vc1 = vdupq_n_u32(0u);
            uint32x4_t vc4 = vdupq_n_u32(0u);
            uint32_t vecCount = 0u;
            for (; tx + 4u <= splitTx; tx += 4u) {
                const uint32x4_t b4 = sfVrSceneClassifyTile4(vld1q_f32(dx2Pre + tx), vdyL2, vr1Sq, vr2Sq, outerByte);
                sfVrSceneStoreAndCount4(row + tx, b4, outerByte, vc1, vc4);
                vecCount += 4u;
            }
            for (; tx < splitTx; ++tx) {
                const uint8_t b = sfVrSceneClassifyTile(dx2Pre[tx], dyL2, r1Sq, r2Sq, outerByte);
                row[tx] = b;
                sfVrSceneCountTile(b, c1, c2, c4);
            }
            for (; tx + 4u <= preCols; tx += 4u) {
                const uint32x4_t b4 = sfVrSceneClassifyTile4(vld1q_f32(dx2Pre + tx), vdyR2, vr1Sq, vr2Sq, outerByte);
                sfVrSceneStoreAndCount4(row + tx, b4, outerByte, vc1, vc4);
                vecCount += 4u;
            }
            const uint32_t rc1 = vaddvq_u32(vc1);
            const uint32_t rc4 = (outerByte == kSfFlatVrsRate4x4) ? vaddvq_u32(vc4) : 0u;
            c1 += rc1;
            c4 += rc4;
            c2 += (vecCount - rc1 - rc4);
#else
            for (; tx < splitTx; ++tx) {
                const uint8_t b = sfVrSceneClassifyTile(dx2Pre[tx], dyL2, r1Sq, r2Sq, outerByte);
                row[tx] = b;
                sfVrSceneCountTile(b, c1, c2, c4);
            }
#endif
            for (; tx < preCols; ++tx) {
                const uint8_t b = sfVrSceneClassifyTile(dx2Pre[tx], dyR2, r1Sq, r2Sq, outerByte);
                row[tx] = b;
                sfVrSceneCountTile(b, c1, c2, c4);
            }
            continue;
        }

        for (uint32_t tx = 0u; tx < rateW; ++tx) {
            uint32_t x0 = tx * 8u;
            uint32_t x1 = (x0 + 8u <= renderW) ? (x0 + 8u) : renderW;
            const float uAtlas = (0.5f * static_cast<float>(x0 + x1)) * invW;
            float dx2 = 0.0f, dy2 = 0.0f;
            if (uAtlas < 0.5f) {
                const float dx = (uAtlas * 2.0f - uLeft) * eyeAspect;
                dx2 = dx * dx;
                dy2 = dyL2;
            } else {
                const float dx = ((uAtlas - 0.5f) * 2.0f - uRight) * eyeAspect;
                dx2 = dx * dx;
                dy2 = dyR2;
            }
            const uint8_t b = sfVrSceneClassifyTile(dx2, dy2, r1Sq, r2Sq, outerByte);
            row[tx] = b;
            sfVrSceneCountTile(b, c1, c2, c4);
        }
    }
    if (outStats) *outStats = {total, c1, c2, c4};
}

// Generates a conservative single-layer binocular union map (`finest(rateL, rateR)`) for `VK_KHR_multiview`
// (`viewMask = 0x3`) on GPUs where `layeredShadingRateAttachments == VK_FALSE` (Adreno 750 Turnip).
static inline void sfVrSceneVrsGenerateStereoUnionMap(
    uint8_t* dst, uint32_t renderW, uint32_t renderH,
    float uLeft, float vLeft, float uRight, float vRight,
    float foveaRadiusNormH, float midRadiusNormH,
    uint32_t maxFragmentSize, bool allow4x4,
    SfFlatVrsMapStats* outStats = nullptr
) {
    uint32_t rateW = 0u, rateH = 0u;
    sfFlatVrsRateExtent(renderW, renderH, rateW, rateH);
    const uint32_t total = rateW * rateH;
    if (!dst || total == 0u || renderW == 0u || renderH == 0u) {
        if (outStats) *outStats = {0u, 0u, 0u, 0u};
        return;
    }
    if (maxFragmentSize < 2u) {
        sfFlatVrsFillNeutral(dst, total, outStats);
        return;
    }

    const uint8_t outerByte = (maxFragmentSize >= 4u && allow4x4) ? kSfFlatVrsRate4x4 : kSfFlatVrsRate2x2;
    const float invW = 1.0f / static_cast<float>(renderW);
    const float invH = 1.0f / static_cast<float>(renderH);
    const float aspect = static_cast<float>(renderW) * invH;
    const float r1 = (foveaRadiusNormH < 0.10f) ? 0.10f : foveaRadiusNormH;
    const float r2 = (midRadiusNormH < r1 + 0.08f) ? (r1 + 0.08f) : midRadiusNormH;
    const float r1Sq = r1 * r1;
    const float r2Sq = r2 * r2;

    float dxL2Pre[kSfVrScenePrecompCols];
    float dxR2Pre[kSfVrScenePrecompCols];
    const uint32_t preCols = (rateW <= kSfVrScenePrecompCols) ? rateW : 0u;
    for (uint32_t tx = 0u; tx < preCols; ++tx) {
        uint32_t x0 = tx * 8u;
        uint32_t x1 = (x0 + 8u <= renderW) ? (x0 + 8u) : renderW;
        const float u = (0.5f * static_cast<float>(x0 + x1)) * invW;
        const float dxL = (u - uLeft) * aspect;
        const float dxR = (u - uRight) * aspect;
        dxL2Pre[tx] = dxL * dxL;
        dxR2Pre[tx] = dxR * dxR;
    }

    uint32_t c1 = 0u, c2 = 0u, c4 = 0u;
#if SF_VRS_HAS_NEON
    const float32x4_t vr1Sq = vdupq_n_f32(r1Sq);
    const float32x4_t vr2Sq = vdupq_n_f32(r2Sq);
    const uint32x4_t  vMask3 = vdupq_n_u32(3u);
#endif
    for (uint32_t ty = 0u; ty < rateH; ++ty) {
        uint32_t y0 = ty * 8u;
        uint32_t y1 = (y0 + 8u <= renderH) ? (y0 + 8u) : renderH;
        const float v = (0.5f * static_cast<float>(y0 + y1)) * invH;
        const float dyL2 = (v - vLeft) * (v - vLeft);
        const float dyR2 = (v - vRight) * (v - vRight);
        uint8_t* row = dst + ty * rateW;
        uint32_t tx = 0u;
#if SF_VRS_HAS_NEON
        if (preCols > 0u) {
            const float32x4_t vdyL2 = vdupq_n_f32(dyL2);
            const float32x4_t vdyR2 = vdupq_n_f32(dyR2);
            uint32x4_t vc1 = vdupq_n_u32(0u);
            uint32x4_t vc4 = vdupq_n_u32(0u);
            for (; tx + 4u <= preCols; tx += 4u) {
                const uint32x4_t bL = sfVrSceneClassifyTile4(vld1q_f32(dxL2Pre + tx), vdyL2, vr1Sq, vr2Sq, outerByte);
                const uint32x4_t bR = sfVrSceneClassifyTile4(vld1q_f32(dxR2Pre + tx), vdyR2, vr1Sq, vr2Sq, outerByte);
                const uint32x4_t wMin = vminq_u32(vshrq_n_u32(bL, 2), vshrq_n_u32(bR, 2));
                const uint32x4_t hMin = vminq_u32(vandq_u32(bL, vMask3), vandq_u32(bR, vMask3));
                const uint32x4_t b4   = vorrq_u32(vshlq_n_u32(wMin, 2), hMin);
                sfVrSceneStoreAndCount4(row + tx, b4, outerByte, vc1, vc4);
            }
            const uint32_t rc1 = vaddvq_u32(vc1);
            const uint32_t rc4 = (outerByte == kSfFlatVrsRate4x4) ? vaddvq_u32(vc4) : 0u;
            c1 += rc1;
            c4 += rc4;
            c2 += (tx - rc1 - rc4);
        }
#endif
        for (; tx < rateW; ++tx) {
            float dxL2, dxR2;
            if (tx < preCols) {
                dxL2 = dxL2Pre[tx];
                dxR2 = dxR2Pre[tx];
            } else {
                uint32_t x0 = tx * 8u;
                uint32_t x1 = (x0 + 8u <= renderW) ? (x0 + 8u) : renderW;
                const float u = (0.5f * static_cast<float>(x0 + x1)) * invW;
                const float dxL = (u - uLeft) * aspect;
                const float dxR = (u - uRight) * aspect;
                dxL2 = dxL * dxL;
                dxR2 = dxR * dxR;
            }
            const uint8_t bL = sfVrSceneClassifyTile(dxL2, dyL2, r1Sq, r2Sq, outerByte);
            const uint8_t bR = sfVrSceneClassifyTile(dxR2, dyR2, r1Sq, r2Sq, outerByte);
            const uint8_t b = sfVrSceneFinestRate(bL, bR);
            row[tx] = b;
            sfVrSceneCountTile(b, c1, c2, c4);
        }
    }
    if (outStats) *outStats = {total, c1, c2, c4};
}
