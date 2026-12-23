// Shared Vulkan push-constant structs & mode flag bits for Steam Frame VR shaders.
// Every struct layout is compile-time verified against vr/shaders/*.{comp,frag} via static_assert.
#pragma once

#include <stddef.h>
#include <stdint.h>

// Graphics push-constant modeFlags for vr/shaders/upscale_foveated.frag:
//   bits 0..3:     dispMode (SF_DISP_*)
//   bit 4 (16):    hud pip + fovea/gaze reticle
//   bits 7..8:     compareMode ((cmp & 3) << 7)
//   bit 10 (1024): unormInSrgbOut (sampled UNORM view, writing SRGB attachment)
//   bit 11 (2048): srgbInSrgbOut  (sampled SRGB view -> linear, perceptual sqrt/sq, writing SRGB attachment)
//   bit 12 (4096): hasSrcSubrect  (roiOutX..roiOutH carry {subX, subY, subW, subH})
//   bit 13 (8192): fxaa           (1-pass ridge-aware FXAA inside foveal ROI)
//   bit 14 (16384): eyeTracked    (live/synthetic eye gaze active -> green gaze reticle when hud=1)
static constexpr int32_t kSfGfxFlagHud            = 16;
static constexpr int32_t kSfGfxFlagSwapRB         = 32; // GLES direct path only
static constexpr int32_t kSfGfxFlagCompareShift   = 7;
static constexpr int32_t kSfGfxFlagUnormInSrgbOut = 1024;
static constexpr int32_t kSfGfxFlagSrgbInSrgbOut  = 2048;
static constexpr int32_t kSfGfxFlagSubrect        = 4096;
static constexpr int32_t kSfGfxFlagFxaa           = 8192;
static constexpr int32_t kSfGfxFlagEyeTracked     = 16384;

// Compute push-constant modeFlags for vr/shaders/unpack_eye_foveated_u8.comp:
//   bits 0..3:  dispMode (0..8)
//   bit 4 (16): hud
//   bit 5 (32): swapRB
//   bit 6 (64): stripOnly
//   bits 7..8:  compareMode ((cmp & 3) << 7)
static constexpr int32_t kSfCompFlagHud          = 16;
static constexpr int32_t kSfCompFlagSwapRB       = 32;
static constexpr int32_t kSfCompFlagStripOnly    = 64;
static constexpr int32_t kSfCompFlagCompareShift = 7;

// Matches vr/shaders/pack_eye_s2d4_u8.comp
struct SfPushPack {
    int32_t roiX;
    int32_t roiY;
    int32_t mw;
    int32_t mhIn;
    int32_t bpr;
    int32_t srcW;
    int32_t srcH;
};
static_assert(sizeof(SfPushPack) == 28, "SfPushPack ABI mismatch");

// Matches vr/shaders/unpack_eye_foveated_u8.comp (compute path: offsets 32,36 are int32 bpr, npuActive)
struct SfPushUnpackCompute {
    int32_t inW;
    int32_t inH;
    int32_t outW;
    int32_t outH;
    int32_t roiOutX;
    int32_t roiOutY;
    int32_t roiOutW;
    int32_t roiOutH;
    int32_t bpr;
    int32_t npuActive;
    int32_t featherPx;
    int32_t modeFlags;
    float   tanL;
    float   tanR;
    float   tanY0;
    float   tanY1;
    float   r00, r01, r02;
    float   r10, r11, r12;
    float   r20, r21, r22;
    float   roiHalfTan;
    float   sharpness;
};
static_assert(sizeof(SfPushUnpackCompute) == 108, "SfPushUnpackCompute ABI mismatch");
static_assert(offsetof(SfPushUnpackCompute, bpr) == 32, "SfPushUnpackCompute.bpr offset mismatch");
static_assert(offsetof(SfPushUnpackCompute, modeFlags) == 44, "SfPushUnpackCompute.modeFlags offset mismatch");
static_assert(offsetof(SfPushUnpackCompute, roiHalfTan) == 100, "SfPushUnpackCompute.roiHalfTan offset mismatch");
static_assert(offsetof(SfPushUnpackCompute, sharpness) == 104, "SfPushUnpackCompute.sharpness offset mismatch");

// Matches vr/shaders/upscale_foveated.frag (graphics path: offsets 32,36 are float gazeHeadTanX, gazeHeadTanY!)
struct SfPushUpscaleGfx {
    int32_t inW;
    int32_t inH;
    int32_t outW;
    int32_t outH;
    int32_t roiOutX;      // subX when (modeFlags & kSfModeFlagSubrect) != 0
    int32_t roiOutY;      // subY when (modeFlags & kSfModeFlagSubrect) != 0
    int32_t roiOutW;      // subW when (modeFlags & kSfModeFlagSubrect) != 0
    int32_t roiOutH;      // subH when (modeFlags & kSfModeFlagSubrect) != 0
    float   gazeHeadTanX; // Dynamic eye-tracked gaze center in head tangent space (+X right)
    float   gazeHeadTanY; // Dynamic eye-tracked gaze center in head tangent space (+Y up)
    int32_t featherPx;    // Packed destination viewport offset: (dstOffX & 0xFFFF) | ((dstOffY & 0xFFFF) << 16)
    int32_t modeFlags;
    float   tanL;
    float   tanR;
    float   tanY0;
    float   tanY1;
    float   r00, r01, r02;
    float   r10, r11, r12;
    float   r20, r21, r22;
    float   roiHalfTan;
    float   sharpness;
};
static_assert(sizeof(SfPushUpscaleGfx) == 108, "SfPushUpscaleGfx ABI mismatch");
static_assert(offsetof(SfPushUpscaleGfx, gazeHeadTanX) == 32, "SfPushUpscaleGfx.gazeHeadTanX offset mismatch");
static_assert(offsetof(SfPushUpscaleGfx, gazeHeadTanY) == 36, "SfPushUpscaleGfx.gazeHeadTanY offset mismatch");
static_assert(offsetof(SfPushUpscaleGfx, modeFlags) == 44, "SfPushUpscaleGfx.modeFlags offset mismatch");
static_assert(offsetof(SfPushUpscaleGfx, tanL) == 48, "SfPushUpscaleGfx.tanL offset mismatch");
static_assert(offsetof(SfPushUpscaleGfx, r00) == 64, "SfPushUpscaleGfx.r00 offset mismatch");
static_assert(offsetof(SfPushUpscaleGfx, roiHalfTan) == 100, "SfPushUpscaleGfx.roiHalfTan offset mismatch");
static_assert(offsetof(SfPushUpscaleGfx, sharpness) == 104, "SfPushUpscaleGfx.sharpness offset mismatch");

// Matches vr/shaders/sgsr2_convert.frag
struct SfSgsr2ConvertPush {
    float   uvToPrevUv[16];
    int32_t depthTexW;
    int32_t depthTexH;
    int32_t subX;
    int32_t subY;
    int32_t subW;
    int32_t subH;
    int32_t flags;
    float   unjitOffX;
    float   unjitOffY;
    int32_t outMdaW;
    int32_t outMdaH;
};
static_assert(sizeof(SfSgsr2ConvertPush) == 108, "SfSgsr2ConvertPush ABI mismatch");

// Matches vr/shaders/sgsr2_upscale.frag
struct SfSgsr2UpscalePush {
    int32_t texW;
    int32_t texH;
    int32_t subX;
    int32_t subY;
    int32_t subW;
    int32_t subH;
    int32_t outW;
    int32_t outH;
    float   jitterX;
    float   jitterY;
    float   scaleRatioX;
    float   prevGazeHeadTanX;
    float   gazeHeadTanX;
    float   reset;
    float   sharpness;
    int32_t modeFlags;
    float   tanL;
    float   tanR;
    float   tanY0;
    float   tanY1;
    float   r00, r01, r02;
    float   r10, r11, r12;
    float   r20, r21, r22;
    float   roiHalfTan;
    float   gazeHeadTanY;
    float   prevGazeHeadTanY;
};
static_assert(sizeof(SfSgsr2UpscalePush) == 128, "SfSgsr2UpscalePush ABI mismatch");

// Matches vr/shaders/sgsr2_composite.frag
struct SfSgsr2CompositePush {
    int32_t texW;
    int32_t texH;
    int32_t subX;
    int32_t subY;
    int32_t subW;
    int32_t subH;
    int32_t outW;
    int32_t outH;
    float   jitterX;
    float   jitterY;
    int32_t modeFlags;
    float   roiHalfTan;
    float   tanL;
    float   tanR;
    float   tanY0;
    float   tanY1;
    float   r00, r01, r02;
    float   r10, r11, r12;
    float   r20, r21, r22;
    float   gazeHeadTanX;
    float   gazeHeadTanY;
};
static_assert(sizeof(SfSgsr2CompositePush) == 108, "SfSgsr2CompositePush ABI mismatch");
