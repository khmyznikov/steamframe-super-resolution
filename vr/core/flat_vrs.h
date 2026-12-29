// Freestanding eye-tracked attachment VRS tile encoding & map generation for SteamVR Theater flat games.
// Must remain 100% freestanding / Android Bionic -nostdinc clean (no STL, no libc I/O, no libm calls).
#pragma once

#include <stddef.h>
#include <stdint.h>

static constexpr uint32_t kSfFlatVrsTileSize = 8u;

// VK_KHR_fragment_shading_rate attachment byte encoding: (log2(width) << 2) | log2(height)
static constexpr uint8_t kSfFlatVrsRate1x1 = 0x00u;
static constexpr uint8_t kSfFlatVrsRate1x2 = 0x01u;
static constexpr uint8_t kSfFlatVrsRate2x1 = 0x04u;
static constexpr uint8_t kSfFlatVrsRate2x2 = 0x05u;
static constexpr uint8_t kSfFlatVrsRate4x4 = 0x0Au;

struct SfFlatVrsMapStats {
    uint32_t totalTiles;
    uint32_t tiles1x1;
    uint32_t tiles2x2;
    uint32_t tiles4x4;
};

static inline uint32_t sfFlatLog2Dim(uint32_t d) {
    if (d >= 4u) return 2u;
    if (d >= 2u) return 1u;
    return 0u;
}

static inline uint8_t sfFlatVrsEncodeRate(uint32_t fragW, uint32_t fragH) {
    return static_cast<uint8_t>((sfFlatLog2Dim(fragW) << 2u) | sfFlatLog2Dim(fragH));
}

static inline void sfFlatVrsRateExtent(
    uint32_t renderW, uint32_t renderH, uint32_t& outRateW, uint32_t& outRateH
) {
    outRateW = (renderW + kSfFlatVrsTileSize - 1u) / kSfFlatVrsTileSize;
    outRateH = (renderH + kSfFlatVrsTileSize - 1u) / kSfFlatVrsTileSize;
}

static inline void sfFlatVrsFillNeutral(uint8_t* dst, uint32_t totalTiles, SfFlatVrsMapStats* outStats = nullptr) {
    if (!dst) return;
    for (uint32_t i = 0u; i < totalTiles; ++i) {
        dst[i] = kSfFlatVrsRate1x1;
    }
    if (outStats) {
        outStats->totalTiles = totalTiles;
        outStats->tiles1x1   = totalTiles;
        outStats->tiles2x2   = 0u;
        outStats->tiles4x4   = 0u;
    }
}

// Fills all tiles at peripheral coarse shading rate (`0% 1x1`) when eye tracking is unavailable (`NO EYE`)
// in active Theater VRS mode so off-axis / eyes-closed / HMD-off states never cause 100%-1x1 FPS dips.
static inline void sfFlatVrsFillCoarse(
    uint8_t* dst, uint32_t totalTiles,
    uint32_t maxFragmentSize, bool allow4x4,
    SfFlatVrsMapStats* outStats = nullptr
) {
    if (!dst) return;
    const bool use4x4 = (maxFragmentSize >= 4u && allow4x4);
    const uint8_t b = use4x4 ? kSfFlatVrsRate4x4 : kSfFlatVrsRate2x2;
    for (uint32_t i = 0u; i < totalTiles; ++i) {
        dst[i] = b;
    }
    if (outStats) {
        outStats->totalTiles = totalTiles;
        outStats->tiles1x1   = 0u;
        outStats->tiles2x2   = use4x4 ? 0u : totalTiles;
        outStats->tiles4x4   = use4x4 ? totalTiles : 0u;
    }
}

// Generates a screen-centered radially symmetric test map (for `mode=fixed` diagnostics).
static inline void sfFlatVrsGenerateFixedCenterMap(
    uint8_t* dst, uint32_t renderW, uint32_t renderH,
    float foveaRadiusNormH, float midRadiusNormH,
    uint32_t maxFragmentSize, bool allow4x4,
    SfFlatVrsMapStats* outStats = nullptr
) {
    uint32_t rateW = 0u, rateH = 0u;
    sfFlatVrsRateExtent(renderW, renderH, rateW, rateH);
    uint32_t total = rateW * rateH;
    if (!dst || total == 0u || renderW == 0u || renderH == 0u) {
        if (outStats) *outStats = {0u, 0u, 0u, 0u};
        return;
    }
    const uint8_t outerByte = (maxFragmentSize >= 4u && allow4x4) ? kSfFlatVrsRate4x4 : kSfFlatVrsRate2x2;
    const float aspect = static_cast<float>(renderW) / static_cast<float>(renderH);
    const float r1Sq = foveaRadiusNormH * foveaRadiusNormH;
    const float r2Sq = midRadiusNormH * midRadiusNormH;
    uint32_t c1 = 0u, c2 = 0u, c4 = 0u;

    for (uint32_t ty = 0u; ty < rateH; ++ty) {
        float py = ((static_cast<float>(ty) * 8.0f + 4.0f) / static_cast<float>(renderH)) - 0.5f;
        float py2 = py * py;
        for (uint32_t tx = 0u; tx < rateW; ++tx) {
            float px = (((static_cast<float>(tx) * 8.0f + 4.0f) / static_cast<float>(renderW)) - 0.5f) * aspect;
            float d2 = px * px + py2;
            uint8_t b = kSfFlatVrsRate1x1;
            if (d2 <= r1Sq) {
                b = kSfFlatVrsRate1x1;
                ++c1;
            } else if (d2 <= r2Sq) {
                b = (outerByte == kSfFlatVrsRate4x4) ? kSfFlatVrsRate2x2 : kSfFlatVrsRate2x1;
                ++c2;
            } else if (outerByte == kSfFlatVrsRate2x2) {
                b = kSfFlatVrsRate2x2;
                ++c2;
            } else {
                b = kSfFlatVrsRate4x4;
                ++c4;
            }
            dst[ty * rateW + tx] = b;
        }
    }
    if (outStats) *outStats = {total, c1, c2, c4};
}

// Fast 3D angular tile classifier:
//   P(u, v) = screenOrigin + u * screenAxisU + v * screenAxisV
//   q       = P(u, v) - eyeOrigin
//   Tile is 1x1 when q.d > 0 and (q.d)^2 >= cosFovea^2 * ||q||^2 (zero sqrt/acos per tile!).
static inline void sfFlatVrsGenerateAngularMap(
    uint8_t* dst, uint32_t renderW, uint32_t renderH,
    const float eyeOrigin[3], const float gazeDir[3],
    const float screenOrigin[3], const float screenAxisU[3], const float screenAxisV[3],
    float cosFovea, float cosMid,
    const float contentRect[4],
    uint32_t maxFragmentSize, bool allow4x4,
    SfFlatVrsMapStats* outStats = nullptr
) {
    uint32_t rateW = 0u, rateH = 0u;
    sfFlatVrsRateExtent(renderW, renderH, rateW, rateH);
    uint32_t total = rateW * rateH;
    if (!dst || total == 0u || renderW == 0u || renderH == 0u) {
        if (outStats) *outStats = {0u, 0u, 0u, 0u};
        return;
    }

    const float u0 = contentRect ? contentRect[0] : 0.0f;
    const float v0 = contentRect ? contentRect[1] : 0.0f;
    const float u1 = contentRect ? contentRect[2] : 1.0f;
    const float v1 = contentRect ? contentRect[3] : 1.0f;
    const float spanU = u1 - u0;
    const float spanV = v1 - v0;
    if (spanU <= 1e-4f || spanV <= 1e-4f || cosFovea <= 0.0f || cosFovea > 1.0f) {
        sfFlatVrsFillNeutral(dst, total, outStats);
        return;
    }

    const uint8_t outerByte = (maxFragmentSize >= 4u && allow4x4) ? kSfFlatVrsRate4x4 : kSfFlatVrsRate2x2;
    const float cosFovSq = cosFovea * cosFovea;
    const float effCosMid = (cosMid > 0.0f && cosMid < cosFovea) ? cosMid : cosFovea;
    const float cosMidSq = effCosMid * effCosMid;

    const float baseX = screenOrigin[0] - eyeOrigin[0];
    const float baseY = screenOrigin[1] - eyeOrigin[1];
    const float baseZ = screenOrigin[2] - eyeOrigin[2];

    const float invW = 1.0f / static_cast<float>(renderW);
    const float invH = 1.0f / static_cast<float>(renderH);
    const float duScreen = (8.0f * invW) / spanU;
    const float stepUx = screenAxisU[0] * duScreen;
    const float stepUy = screenAxisU[1] * duScreen;
    const float stepUz = screenAxisU[2] * duScreen;

    const float gx = gazeDir[0], gy = gazeDir[1], gz = gazeDir[2];
    uint32_t c1 = 0u, c2 = 0u, c4 = 0u;

    for (uint32_t ty = 0u; ty < rateH; ++ty) {
        uint32_t y0Px = ty * 8u;
        uint32_t y1Px = (y0Px + 8u <= renderH) ? (y0Px + 8u) : renderH;
        float vTex = (0.5f * static_cast<float>(y0Px + y1Px)) * invH;
        bool vInside = (vTex >= v0 && vTex <= v1);
        float vSurf = (vTex - v0) / spanV;

        float rowX = baseX + vSurf * screenAxisV[0] + ((4.0f * invW - u0) / spanU) * screenAxisU[0];
        float rowY = baseY + vSurf * screenAxisV[1] + ((4.0f * invW - u0) / spanU) * screenAxisU[1];
        float rowZ = baseZ + vSurf * screenAxisV[2] + ((4.0f * invW - u0) / spanU) * screenAxisU[2];

        uint8_t* rowDst = dst + ty * rateW;
        for (uint32_t tx = 0u; tx < rateW; ++tx) {
            float uTex = (static_cast<float>(tx * 8u + 4u)) * invW;
            uint8_t b = outerByte;
            if (vInside && uTex >= u0 && uTex <= u1) {
                float dot = rowX * gx + rowY * gy + rowZ * gz;
                float q2  = rowX * rowX + rowY * rowY + rowZ * rowZ;
                if (dot > 0.0f && (dot * dot) >= (cosFovSq * q2)) {
                    b = kSfFlatVrsRate1x1;
                } else if (dot > 0.0f && (dot * dot) >= (cosMidSq * q2)) {
                    // Balanced uses a gentle 2x1 (full vertical res) parafoveal transition ring before outer 2x2
                    b = (outerByte == kSfFlatVrsRate4x4) ? kSfFlatVrsRate2x2 : kSfFlatVrsRate2x1;
                } else if (outerByte == kSfFlatVrsRate2x2) {
                    b = kSfFlatVrsRate2x2;
                } else {
                    b = kSfFlatVrsRate4x4;
                }
            }
            if (b == kSfFlatVrsRate1x1) ++c1;
            else if (b == kSfFlatVrsRate4x4) ++c4;
            else ++c2;
            rowDst[tx] = b;

            rowX += stepUx;
            rowY += stepUy;
            rowZ += stepUz;
        }
    }
    if (outStats) *outStats = {total, c1, c2, c4};
}
