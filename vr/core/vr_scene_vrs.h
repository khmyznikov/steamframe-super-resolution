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

    uint32_t c1 = 0u, c2 = 0u, c4 = 0u;
    for (uint32_t ty = 0u; ty < rateH; ++ty) {
        uint32_t y0 = ty * 8u;
        uint32_t y1 = (y0 + 8u <= renderH) ? (y0 + 8u) : renderH;
        const float v = (0.5f * static_cast<float>(y0 + y1)) * invH;
        const float dy = v - vGaze;
        const float dy2 = dy * dy;
        uint8_t* row = dst + ty * rateW;
        for (uint32_t tx = 0u; tx < rateW; ++tx) {
            uint32_t x0 = tx * 8u;
            uint32_t x1 = (x0 + 8u <= renderW) ? (x0 + 8u) : renderW;
            const float u = (0.5f * static_cast<float>(x0 + x1)) * invW;
            const float dx = (u - uGaze) * aspect;
            const uint8_t b = sfVrSceneClassifyTile(dx * dx, dy2, r1Sq, r2Sq, outerByte);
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

    uint32_t c1 = 0u, c2 = 0u, c4 = 0u;
    for (uint32_t ty = 0u; ty < rateH; ++ty) {
        uint32_t y0 = ty * 8u;
        uint32_t y1 = (y0 + 8u <= renderH) ? (y0 + 8u) : renderH;
        const float v = (0.5f * static_cast<float>(y0 + y1)) * invH;
        const float dyL = v - vLeft;
        const float dyR = v - vRight;
        uint8_t* row = dst + ty * rateW;
        for (uint32_t tx = 0u; tx < rateW; ++tx) {
            uint32_t x0 = tx * 8u;
            uint32_t x1 = (x0 + 8u <= renderW) ? (x0 + 8u) : renderW;
            const float uAtlas = (0.5f * static_cast<float>(x0 + x1)) * invW;
            float dx2 = 0.0f, dy2 = 0.0f;
            if (uAtlas < 0.5f) {
                const float dx = (uAtlas * 2.0f - uLeft) * eyeAspect;
                dx2 = dx * dx;
                dy2 = dyL * dyL;
            } else {
                const float dx = ((uAtlas - 0.5f) * 2.0f - uRight) * eyeAspect;
                dx2 = dx * dx;
                dy2 = dyR * dyR;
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

    uint32_t c1 = 0u, c2 = 0u, c4 = 0u;
    for (uint32_t ty = 0u; ty < rateH; ++ty) {
        uint32_t y0 = ty * 8u;
        uint32_t y1 = (y0 + 8u <= renderH) ? (y0 + 8u) : renderH;
        const float v = (0.5f * static_cast<float>(y0 + y1)) * invH;
        const float dyL2 = (v - vLeft) * (v - vLeft);
        const float dyR2 = (v - vRight) * (v - vRight);
        uint8_t* row = dst + ty * rateW;
        for (uint32_t tx = 0u; tx < rateW; ++tx) {
            uint32_t x0 = tx * 8u;
            uint32_t x1 = (x0 + 8u <= renderW) ? (x0 + 8u) : renderW;
            const float u = (0.5f * static_cast<float>(x0 + x1)) * invW;
            const float dxL = (u - uLeft) * aspect;
            const float dxR = (u - uRight) * aspect;
            const uint8_t bL = sfVrSceneClassifyTile(dxL * dxL, dyL2, r1Sq, r2Sq, outerByte);
            const uint8_t bR = sfVrSceneClassifyTile(dxR * dxR, dyR2, r1Sq, r2Sq, outerByte);
            const uint8_t b = sfVrSceneFinestRate(bL, bR);
            row[tx] = b;
            sfVrSceneCountTile(b, c1, c2, c4);
        }
    }
    if (outStats) *outStats = {total, c1, c2, c4};
}
