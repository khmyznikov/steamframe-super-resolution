#version 450
// Adreno 750 Turnip zero-copy VkRenderPass SGSR v2 (2-pass-fs) Pass 1: Depth Dilation + Motion/Disocclusion.
// Adapted from Snapdragon Game Super Resolution v2 (sgsr/v2/include/glsl_2_pass_fs/sgsr2_convert.fs)
// Copyright (c) 2024, Qualcomm Innovation Center, Inc. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

layout(set = 0, binding = 0) uniform sampler2D uInputDepth;
layout(location = 0) out vec4 outMotionDepthClip;

layout(push_constant) uniform Sgsr2ConvertPush {
    vec4  uvToPrevUv0;     // Column 0 of 4x4 homogeneous (eyeUv.x, eyeUv.y, normDepth, 1) -> prevEyeUvH
    vec4  uvToPrevUv1;     // Column 1
    vec4  uvToPrevUv2;     // Column 2
    vec4  uvToPrevUv3;     // Column 3
    int   depthTexW;       // Full underlying depth VkImage width (e.g. 3072 for 2WxH atlas, or 1536)
    int   depthTexH;       // Full underlying depth VkImage height
    int   subX;            // Eye sub-rect X origin in depth texels
    int   subY;            // Eye sub-rect Y origin in depth texels
    int   subW;            // Eye sub-rect width in depth texels (renderSize.x)
    int   subH;            // Eye sub-rect height in depth texels (renderSize.y)
    int   flags;           // bit 0: reverseZ
    float unjitOffX;       // -jitterX / subW
    float unjitOffY;       // -jitterY / subH
    int   outMdaW;         // Output MotionDepthClip width (e.g. subW / 2)
    int   outMdaH;         // Output MotionDepthClip height (e.g. subH / 2)
} pc;

vec4 normDepth4(vec4 d) {
    return ((pc.flags & 1) != 0) ? (vec4(1.0) - d) : d;
}

void main() {
    vec2 mdaSize = vec2(float(pc.outMdaW), float(pc.outMdaH));
    vec2 renderSize = vec2(float(pc.subW), float(pc.subH));
    vec2 eyeUv = gl_FragCoord.xy / mdaSize;

    // Map eyeUv [0..1]^2 into depth atlas UV, strictly clamping 2x2 gather footprints inside the eye sub-rect
    vec2 invTex = 1.0 / vec2(float(pc.depthTexW), float(pc.depthTexH));
    vec2 gLo = (vec2(float(pc.subX), float(pc.subY)) + vec2(1.0)) * invTex;
    vec2 gHi = max(gLo, (vec2(float(pc.subX + pc.subW), float(pc.subY + pc.subH)) - vec2(1.0)) * invTex);

    // For half-res mdaCoord = ivec2(gl_FragCoord.xy), eyeUv * renderSize = 2*mdaCoord + 1.0.
    // Subtracting 1.0 places g00 at (subOrigin + 2*mdaCoord), so the four 2x2 gathers form a centered
    // 4x4 footprint [2*m - 1 .. 2*m + 2] around the 2x2 source block [2*m .. 2*m + 1].
    vec2 atlasPos = vec2(float(pc.subX), float(pc.subY)) + eyeUv * renderSize;
    vec2 g00 = clamp((atlasPos - vec2(1.0)) * invTex, gLo, max(gLo, gHi - 2.0 * invTex));
    vec2 g10 = min(g00 + vec2(2.0 * invTex.x, 0.0), gHi);
    vec2 g01 = min(g00 + vec2(0.0, 2.0 * invTex.y), gHi);
    vec2 g11 = min(g00 + 2.0 * invTex, gHi);

    vec4 btmLeft  = normDepth4(textureGather(uInputDepth, g00, 0));
    vec4 btmRight = normDepth4(textureGather(uInputDepth, g10, 0));
    vec4 topLeft  = normDepth4(textureGather(uInputDepth, g01, 0));
    vec4 topRight = normDepth4(textureGather(uInputDepth, g11, 0));

    float btmLeft4  = min(min(min(btmLeft.y,  btmLeft.x),  btmLeft.z),  btmLeft.w);
    float btmRight4 = min(min(min(btmRight.y, btmRight.x), btmRight.z), btmRight.w);
    float topLeft4  = min(min(min(topLeft.y,  topLeft.x),  topLeft.z),  topLeft.w);
    float topRight4 = min(min(min(topRight.y, topRight.x), topRight.z), topRight.w);
    float nearestZ  = min(min(btmLeft4, btmRight4), min(topLeft4, topRight4));

    float btmLeftMax  = max(max(btmLeft.y,  btmLeft.x),  max(btmLeft.z,  btmLeft.w));
    float btmRightMax = max(max(btmRight.y, btmRight.x), max(btmRight.z, btmRight.w));
    float topLeftMax  = max(max(topLeft.y,  topLeft.x),  max(topLeft.z,  topLeft.w));
    float topRightMax = max(max(topRight.y, topRight.x), max(topRight.z, topRight.w));
    float farthestZ   = max(max(btmLeftMax, btmRightMax), max(topLeftMax, topRightMax));

    // Exact 2x2 source block [2*m .. 2*m + 1] inside the 4x4 gather [2*m - 1 .. 2*m + 2]:
    // In unjittered VR (`unjitOff == 0`), reprojecting with `innerNearZ` prevents foreground translation
    // from dragging a 6.5-display-pixel halo of background/horizon rocks around depth edges!
    float innerNearZ = min(min(btmLeft.y, btmRight.x), min(topLeft.z, topRight.w));
    bool hasJit = (abs(pc.unjitOffX) + abs(pc.unjitOffY) > 1e-6);
    float motionZ = hasJit ? nearestZ : innerNearZ;

    // Reproject (eyeUv.x, eyeUv.y, motionZ, 1.0) into previous frame's unjittered [0..1]^2 eyeUv
    vec4 prevBase = pc.uvToPrevUv0 * eyeUv.x
                  + pc.uvToPrevUv1 * eyeUv.y
                  + pc.uvToPrevUv3;
    vec4 prevH    = prevBase + pc.uvToPrevUv2 * motionZ;
    vec2 prevUv   = prevH.xy / max(prevH.w, 1e-5);
    vec2 unjitUv  = eyeUv + vec2(pc.unjitOffX, pc.unjitOffY);
    vec2 motion   = 2.0 * (unjitUv - prevUv);

    // Translation-parallax disocclusion across the 4x4 neighborhood (0.12 render-px = 0.19 display-px noise floor):
    // Under pure HMD rotation parallaxPx == 0.0; at multi-depth foreground/horizon edges it rejects halo pull before 0.2 px!
    vec4 prevHNear   = prevBase + pc.uvToPrevUv2 * nearestZ;
    vec4 prevHFar    = prevBase + pc.uvToPrevUv2 * farthestZ;
    vec2 prevUvNear  = prevHNear.xy / max(prevHNear.w, 1e-5);
    vec2 prevUvFar   = prevHFar.xy  / max(prevHFar.w,  1e-5);
    float parallaxPx = length((prevUvNear - prevUvFar) * renderSize);
    float depthclip  = clamp((parallaxPx - 0.12) * 0.85, 0.0, 1.0);

    outMotionDepthClip = vec4(motion, depthclip, 0.0);
}
