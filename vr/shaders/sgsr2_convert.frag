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
    float cameraFovHor;    // tan(halfHorizFov)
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
    // Subtracting 1.0 places g00 at exact integer (subOrigin + 2*mdaCoord), so Vulkan textureGather selects:
    //   btmLeft.y  = (2*mx,   2*my  ), btmRight.x = (2*mx+1, 2*my  )
    //   topLeft.z  = (2*mx,   2*my+1), topRight.w = (2*mx+1, 2*my+1)  --> exact central 2x2!
    vec2 atlasPos = vec2(float(pc.subX), float(pc.subY)) + eyeUv * renderSize;
    vec2 g00 = clamp((atlasPos - vec2(1.0)) * invTex, gLo, max(gLo, gHi - 2.0 * invTex));
    vec2 g10 = min(g00 + vec2(2.0 * invTex.x, 0.0), gHi);
    vec2 g01 = min(g00 + vec2(0.0, 2.0 * invTex.y), gHi);
    vec2 g11 = min(g00 + 2.0 * invTex, gHi);

    vec4 btmLeft  = normDepth4(textureGather(uInputDepth, g00, 0));
    vec4 btmRight = normDepth4(textureGather(uInputDepth, g10, 0));
    vec4 topLeft  = normDepth4(textureGather(uInputDepth, g01, 0));
    vec4 topRight = normDepth4(textureGather(uInputDepth, g11, 0));

    float maxC      = min(min(min(btmLeft.y, btmRight.x), topLeft.z), topRight.w);
    float btmLeft4  = min(min(min(btmLeft.y,  btmLeft.x),  btmLeft.z),  btmLeft.w);
    float btmRight4 = min(min(min(btmRight.y, btmRight.x), btmRight.z), btmRight.w);
    float topLeft4  = min(min(min(topLeft.y,  topLeft.x),  topLeft.z),  topLeft.w);
    float topRight4 = min(min(min(topRight.y, topRight.x), topRight.z), topRight.w);
    float nearestZ  = min(min(btmLeft4, btmRight4), min(topLeft4, topRight4));

    // Reproject (eyeUv.x, eyeUv.y, nearestZ, 1.0) into previous frame's unjittered [0..1]^2 eyeUv
    vec4 prevH = pc.uvToPrevUv0 * eyeUv.x
               + pc.uvToPrevUv1 * eyeUv.y
               + pc.uvToPrevUv2 * nearestZ
               + pc.uvToPrevUv3;
    vec2 prevUv = prevH.xy / max(prevH.w, 1e-5);
    vec2 unjitUv = eyeUv + vec2(pc.unjitOffX, pc.unjitOffY);
    vec2 motion = 2.0 * (unjitUv - prevUv);

    float depthclip = 0.0;
    if (maxC < 1.0 - 1.0e-5) {
        // In standard [0..1] hyperbolic Z, (1 - maxC) = nearZ / dist, so relative metric depth jump
        // |D_neigh - D_near| / D_neigh == |maxC - neigh4| / (1 - maxC). Use a 6% relative depth threshold.
        float depthSep = 0.06 * max(1.0 - maxC, 1.0e-5);
        const float kEps = 1.19e-7;
        float wDepth = 0.0;
        wDepth += clamp(depthSep / (abs(maxC - btmLeft4)  + kEps), 0.0, 1.0);
        wDepth += clamp(depthSep / (abs(maxC - btmRight4) + kEps), 0.0, 1.0);
        wDepth += clamp(depthSep / (abs(maxC - topLeft4)  + kEps), 0.0, 1.0);
        wDepth += clamp(depthSep / (abs(maxC - topRight4) + kEps), 0.0, 1.0);
        float edgeDepthJump = clamp(1.0 - wDepth * 0.25, 0.0, 1.0);

        // Static silhouettes are NOT disocclusions: scale depthclip by actual render-space pixel motion
        // so standing still / micro-motion keeps full temporal stabilization on thin wires, fences & pillars!
        float motionRenderPx = 0.5 * length(motion * renderSize);
        depthclip = edgeDepthJump * smoothstep(0.30, 1.80, motionRenderPx);
    }

    outMotionDepthClip = vec4(motion, depthclip, 0.0);
}
