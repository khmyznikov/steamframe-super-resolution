#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
// Adreno 750 Turnip zero-copy VkRenderPass SGSR v2 (2-pass-fs) Pass 2: Temporal Upscale + History MRT + A/B Split.
// Adapted from Snapdragon Game Super Resolution v2 (sgsr/v2/include/glsl_2_pass_fs/sgsr2_upscale.fs)
// Copyright (c) 2024, Qualcomm Innovation Center, Inc. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

layout(set = 0, binding = 0) uniform sampler2D uInputColor;
layout(set = 0, binding = 1) uniform sampler2D uMotionDepthClip;
layout(set = 0, binding = 2) uniform sampler2D uPrevHistory;

layout(location = 0) out vec4 outSceneColor;

layout(push_constant) uniform Sgsr2UpscalePush {
    int   texW;          // Underlying color VkImage width (e.g. 3072 for 2WxH atlas, or 1536)
    int   texH;          // Underlying color VkImage height
    int   subX;          // Eye sub-rect X origin in color texels
    int   subY;          // Eye sub-rect Y origin in color texels
    int   subW;          // Eye render width (e.g. 1536)
    int   subH;          // Eye render height (e.g. 1536)
    int   outW;          // Display output width (e.g. 2496)
    int   outH;          // Display output height (e.g. 2496)
    float jitterX;       // Sub-pixel jitter [-0.5, +0.5] in render pixels (0 if static frustum)
    float jitterY;
    float scaleRatioX;   // float(outW) / float(subW)
    float scaleRatioY;   // min(2.0, pow(outW*outH / (subW*subH), 3.0))
    float minLerp;       // Minimum history contribution on static camera (e.g. 0.15)
    float reset;         // 1.0 on first frame / cut, 0.0 steady-state
    float sharpness;     // Post-temporal RCAS micro-contrast applied ONLY to outSceneColor (0..1.5)
    int   modeFlags;     // bit 4 (16): hud | bits 7..8: compare | bit 9 (512): isSplit | bit 11 (2048): srgbInOut | bit 13 (8192): vFlipped
    float tanL;
    float tanR;
    float tanY0;
    float tanY1;
    float r00; float r01; float r02;
    float r10; float r11; float r12;
    float r20; float r21; float r22;
    float roiHalfTan;
} pc;

vec3 toPercep(vec3 c) {
    return ((pc.modeFlags & 2048) != 0) ? sqrt(max(c, vec3(0.0))) : c;
}

vec4 toPercep4(vec4 c) {
    return ((pc.modeFlags & 2048) != 0) ? sqrt(max(c, vec4(0.0))) : c;
}

vec3 fromPercep(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return ((pc.modeFlags & 2048) != 0) ? (c * c) : c;
}

float fastNegExp(float x) {
    return exp2(x * 1.442695);
}

// Exact zero-phase-error 1D 3-tap spline on {-1, 0, +1} for u in [-0.5, 0.5]:
//   w(-1) + w(0) + w(+1) == 1.0          (exact constant reproduction)
//  -w(-1) + w(+1)        == u            (exact 0.000000 linear-ramp phase error!)
//   w(+0.5) == [0, 0.5, 0.5]             (exact C0 continuity across texel boundaries)
vec3 spline3ZeroPhase(float u) {
    u = clamp(u, -0.5, 0.5);
    float au = abs(u);
    float s = 0.85 * au * (0.5 - au);
    float wC = 1.0 - au + 2.0 * s;
    return (u >= 0.0) ? vec3(-s, wC, au - s) : vec3(au - s, wC, -s);
}

void accumBoxMomentTap(
    vec3 sampleColor, vec2 baseOffset, float curveBias,
    inout vec3 rectMin, inout vec3 rectMax,
    inout vec3 rectCenter, inout vec3 rectVar, inout float rectWeight
) {
    float d2 = dot(baseOffset, baseOffset);
    float bw = fastNegExp(d2 * curveBias);
    rectMin = min(rectMin, sampleColor);
    rectMax = max(rectMax, sampleColor);
    vec3 ws = sampleColor * bw;
    rectCenter += ws;
    rectVar += sampleColor * ws;
    rectWeight += bw;
}

// Exact 9-tap separable anti-ringing Catmull-Rom history sampler (weights sum identically to 1.0)
vec3 sampleHistoryCatmullPercep(vec2 uv) {
    vec2 texSize = vec2(float(pc.outW), float(pc.outH));
    vec2 invSize = 1.0 / texSize;
    vec2 pos = uv * texSize;
    vec2 tc1 = floor(pos - 0.5) + 0.5;
    vec2 f = pos - tc1;
    vec2 f2 = f * f;
    vec2 f3 = f2 * f;

    vec2 w0  = f2 - 0.5 * (f3 + f);
    vec2 w12 = 1.0 - 0.5 * f2 + 0.5 * f;
    vec2 w2  = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
    vec2 w3  = 0.5 * (f3 - f2);

    vec2 tc0  = clamp((tc1 - 1.0) * invSize, 0.5 * invSize, 1.0 - 0.5 * invSize);
    vec2 tc3  = clamp((tc1 + 2.0) * invSize, 0.5 * invSize, 1.0 - 0.5 * invSize);
    vec2 tc12 = clamp((tc1 + w2 / max(w12, vec2(1e-5))) * invSize, 0.5 * invSize, 1.0 - 0.5 * invSize);

    vec3 c0 = toPercep(textureLod(uPrevHistory, vec2(tc12.x, tc0.y ), 0.0).rgb);
    vec3 c1 = toPercep(textureLod(uPrevHistory, vec2(tc0.x,  tc12.y), 0.0).rgb);
    vec3 c2 = toPercep(textureLod(uPrevHistory, vec2(tc12.x, tc12.y), 0.0).rgb);
    vec3 c3 = toPercep(textureLod(uPrevHistory, vec2(tc3.x,  tc12.y), 0.0).rgb);
    vec3 c4 = toPercep(textureLod(uPrevHistory, vec2(tc12.x, tc3.y ), 0.0).rgb);
    vec3 c5 = toPercep(textureLod(uPrevHistory, vec2(tc0.x,  tc0.y ), 0.0).rgb);
    vec3 c6 = toPercep(textureLod(uPrevHistory, vec2(tc3.x,  tc0.y ), 0.0).rgb);
    vec3 c7 = toPercep(textureLod(uPrevHistory, vec2(tc0.x,  tc3.y ), 0.0).rgb);
    vec3 c8 = toPercep(textureLod(uPrevHistory, vec2(tc3.x,  tc3.y ), 0.0).rgb);

    vec3 cMin = min(min(min(c0, c1), min(c3, c4)), c2);
    vec3 cMax = max(max(max(c0, c1), max(c3, c4)), c2);
    vec3 sum = (c5 * w0.x + c0 * w12.x + c6 * w3.x) * w0.y
             + (c1 * w0.x + c2 * w12.x + c3 * w3.x) * w12.y
             + (c7 * w0.x + c4 * w12.x + c8 * w3.x) * w3.y;
    return clamp(sum, cMin, cMax);
}

vec3 fetchEyePercep(ivec2 localPos) {
    int lx = clamp(localPos.x, 0, pc.subW - 1);
    int ly = clamp(localPos.y, 0, pc.subH - 1);
    return toPercep(texelFetch(uInputColor, ivec2(pc.subX + lx, pc.subY + ly), 0).rgb);
}

vec3 sampleEyeBilinearPercep(vec2 eyeUv) {
    vec2 invTex = 1.0 / vec2(float(pc.texW), float(pc.texH));
    vec2 uvLo = (vec2(float(pc.subX), float(pc.subY)) + vec2(0.5)) * invTex;
    vec2 uvHi = (vec2(float(pc.subX + pc.subW), float(pc.subY + pc.subH)) - vec2(0.5)) * invTex;
    vec2 srcUv = clamp((vec2(float(pc.subX), float(pc.subY)) + eyeUv * vec2(float(pc.subW), float(pc.subH))) * invTex, uvLo, uvHi);
    return toPercep(textureLod(uInputColor, srcUv, 0.0).rgb);
}

// Spatial SGSR v1 baseline for left-side live A/B comparison in sgsr2_split mode
float sgsr1FastLanczos2(float x) {
    float wA = x - 4.0;
    float wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}
vec2 sgsr1WeightY(float dx, float dy, float c, vec3 data) {
    float std = data.x;
    vec2 dir = data.yz;
    float edgeDis = dx * dir.y + dy * dir.x;
    float x = (dx * dx + dy * dy) + (edgeDis * edgeDis) * (clamp(c * c * std, 0.0, 1.0) * 0.7 - 1.0);
    float w = sgsr1FastLanczos2(x);
    return vec2(w, w * c);
}
vec2 sgsr1EdgeDirection(vec4 left, vec4 right) {
    float RxLz = right.x - left.z;
    float RwLy = right.w - left.y;
    vec2 delta = vec2(RxLz + RwLy, RxLz - RwLy);
    return delta * inversesqrt(delta.x * delta.x + delta.y * delta.y + 3.075740e-05);
}
vec3 sampleSgsr1Percep(vec2 eyeUv, float edgeSharpness) {
    vec2 texSize = vec2(float(pc.texW), float(pc.texH));
    vec2 invSize = 1.0 / texSize;
    vec2 uvLo = (vec2(float(pc.subX), float(pc.subY)) + vec2(1.5)) * invSize;
    vec2 uvHi = max(uvLo, (vec2(float(pc.subX + pc.subW), float(pc.subY + pc.subH)) - vec2(1.5)) * invSize);
    vec2 uv = clamp((vec2(float(pc.subX), float(pc.subY)) + eyeUv * vec2(float(pc.subW), float(pc.subH))) * invSize, uvLo, uvHi);

    vec3 color = toPercep(textureLod(uInputColor, uv, 0.0).rgb);
    vec2 imgCoord = uv * texSize + vec2(-0.5, 0.5);
    vec2 imgCoordPixel = floor(imgCoord);
    vec2 coord = imgCoordPixel * invSize;
    vec2 pl = imgCoord - imgCoordPixel;
    vec4 left = toPercep4(textureGather(uInputColor, coord, 1));
    float edgeVote = abs(left.z - left.y) + abs(color.g - left.y) + abs(color.g - left.z);
    if (edgeVote <= (4.0 / 255.0)) return color;

    coord.x += invSize.x;
    vec4 right = toPercep4(textureGather(uInputColor, coord + vec2(invSize.x, 0.0), 1));
    vec4 upDown;
    upDown.xy = toPercep4(textureGather(uInputColor, coord + vec2(0.0, -invSize.y), 1)).wz;
    upDown.zw = toPercep4(textureGather(uInputColor, coord + vec2(0.0,  invSize.y), 1)).yx;

    float mean = (left.y + left.z + right.x + right.w) * 0.25;
    left -= vec4(mean); right -= vec4(mean); upDown -= vec4(mean);
    float cw = color.g - mean;
    float sum = abs(left.x) + abs(left.y) + abs(left.z) + abs(left.w) +
                abs(right.x) + abs(right.y) + abs(right.z) + abs(right.w) +
                abs(upDown.x) + abs(upDown.y) + abs(upDown.z) + abs(upDown.w);
    float sumMean = min(10.14185 / max(sum, 1e-5), 120.0);
    vec3 data = vec3(sumMean * sumMean, sgsr1EdgeDirection(left, right));

    vec2 aWY = sgsr1WeightY(pl.x,       pl.y + 1.0, upDown.x, data);
    aWY += sgsr1WeightY(pl.x - 1.0, pl.y + 1.0, upDown.y, data);
    aWY += sgsr1WeightY(pl.x - 1.0, pl.y - 2.0, upDown.z, data);
    aWY += sgsr1WeightY(pl.x,       pl.y - 2.0, upDown.w, data);
    aWY += sgsr1WeightY(pl.x + 1.0, pl.y - 1.0, left.x,   data);
    aWY += sgsr1WeightY(pl.x,       pl.y - 1.0, left.y,   data);
    aWY += sgsr1WeightY(pl.x,       pl.y,       left.z,   data);
    aWY += sgsr1WeightY(pl.x + 1.0, pl.y,       left.w,   data);
    aWY += sgsr1WeightY(pl.x - 1.0, pl.y - 1.0, right.x,  data);
    aWY += sgsr1WeightY(pl.x - 2.0, pl.y - 1.0, right.y,  data);
    aWY += sgsr1WeightY(pl.x - 2.0, pl.y,       right.z,  data);
    aWY += sgsr1WeightY(pl.x - 1.0, pl.y,       right.w,  data);

    float finalY = aWY.y / aWY.x;
    float maxY = max(max(left.y, left.z), max(right.x, right.w));
    float minY = min(min(left.y, left.z), min(right.x, right.w));
    float sharpScale = (edgeSharpness > 1e-3) ? (2.0 * (edgeSharpness / 0.45)) : 2.0;
    float deltaY = clamp(clamp(sharpScale * finalY, minY, maxY) - cw, -23.0 / 255.0, 23.0 / 255.0);
    return clamp(color + vec3(deltaY), 0.0, 1.0);
}

void main() {
    vec2 renderSize = vec2(float(pc.subW), float(pc.subH));
    vec2 renderSizeRcp = 1.0 / renderSize;
    vec2 outputSize = vec2(float(pc.outW), float(pc.outH));
    vec2 hruv = gl_FragCoord.xy / outputSize;

    // Head-space gaze radius for foveation + split-screen HUD
    vec3 dEye = vec3(mix(pc.tanL, pc.tanR, hruv.x), mix(pc.tanY0, pc.tanY1, hruv.y), -1.0);
    vec3 dHead = vec3(
        dot(vec3(pc.r00, pc.r01, pc.r02), dEye),
        dot(vec3(pc.r10, pc.r11, pc.r12), dEye),
        dot(vec3(pc.r20, pc.r21, pc.r22), dEye)
    );
    vec2 headTan = dHead.xy / max(-dHead.z, 1e-4);
    float r = length(headTan);
    float rOuter = pc.roiHalfTan * 1.24;

    vec2 jitterOff = vec2(pc.jitterX, pc.jitterY);
    vec2 jitterUv = clamp(hruv + jitterOff * renderSizeRcp, vec2(0.0), vec2(1.0));

    vec3 mda = textureLod(uMotionDepthClip, jitterUv, 0.0).xyz;
    vec2 motion = mda.xy;
    float depthFactor = mda.z;

    vec2 prevUv = -0.5 * motion + hruv;
    bool prevInBounds = (prevUv.x >= 0.0 && prevUv.x <= 1.0 && prevUv.y >= 0.0 && prevUv.y <= 1.0);
    prevUv = clamp(prevUv, vec2(0.0), vec2(1.0));

    // Actual output-space pixel displacement this frame (Motion = 2 * deltaUv, so 0.5 * |Motion * outputSize|)
    float motionOutPx = 0.5 * length(motion * outputSize);
    bool hudOn   = (pc.modeFlags & 16) != 0;
    bool isSplit = (pc.modeFlags & 512) != 0;

    if (isSplit && hudOn && abs(headTan.x) <= 0.0020) {
        outSceneColor = vec4(fromPercep(vec3(0.15, 0.95, 0.55)), 1.0);
        return;
    }
    if (hudOn && rOuter > 0.0 && abs(r - rOuter) <= 0.0020) {
        outSceneColor = vec4(fromPercep(vec3(0.15, 0.85, 1.00)), 1.0);
        return;
    }

    // Left half in sgsr2_split: unjittered single-frame spatial SGSR v1 for aligned A/B comparison
    if (isSplit && headTan.x < 0.0) {
        vec3 sgsr1Left = (r < rOuter) ? sampleSgsr1Percep(jitterUv, pc.sharpness) : sampleEyeBilinearPercep(jitterUv);
        outSceneColor = vec4(fromPercep(sgsr1Left), 1.0);
        return;
    }

    vec3 outPercep;
    bool hasJit = (abs(pc.jitterX) + abs(pc.jitterY) > 1e-4);

    if (r >= rOuter) {
        vec3 historyColor = toPercep(textureLod(uPrevHistory, prevUv, 0.0).rgb);
        vec3 curPercep = sampleEyeBilinearPercep(jitterUv);
        float pMove = max(depthFactor, smoothstep(0.6, 3.5, motionOutPx));
        float pAlpha = (!prevInBounds || pc.reset > 0.5) ? 1.0 : mix(0.08, 0.45, pMove);
        outPercep = mix(historyColor, curPercep, pAlpha);
    } else {
        if (hasJit) {
            // Exact 9-tap separable spline3ZeroPhase + 9-tap separable Catmull-Rom history:
            // - Exact DC=1 and exact 0.000000 linear-ramp phase error (zero wall/edge extrapolation wobble).
            // - 9-tap Catmull-Rom history eliminates sub-pixel corner-omission shifting under head micro-motion.
            ivec2 inputPos = clamp(ivec2(jitterUv * renderSize), ivec2(0), ivec2(pc.subW - 1, pc.subH - 1));
            float curveBias = mix(-2.0, -3.0, clamp(motionOutPx * 0.04, 0.0, 1.0));

            vec2 srcPos = vec2(inputPos) + vec2(0.5) - jitterOff;
            vec2 deltaPos = srcPos - hruv * renderSize;

            vec3 cTL = fetchEyePercep(inputPos + ivec2(-1, -1));
            vec3 cU  = fetchEyePercep(inputPos + ivec2( 0, -1));
            vec3 cTR = fetchEyePercep(inputPos + ivec2( 1, -1));
            vec3 cL  = fetchEyePercep(inputPos + ivec2(-1,  0));
            vec3 c0  = fetchEyePercep(inputPos);
            vec3 cR  = fetchEyePercep(inputPos + ivec2( 1,  0));
            vec3 cBL = fetchEyePercep(inputPos + ivec2(-1,  1));
            vec3 cD  = fetchEyePercep(inputPos + ivec2( 0,  1));
            vec3 cBR = fetchEyePercep(inputPos + ivec2( 1,  1));

            float d2c = dot(deltaPos, deltaPos);
            float bwc = fastNegExp(d2c * curveBias);
            vec3 rectMin = c0;
            vec3 rectMax = c0;
            vec3 rectCenter = c0 * bwc;
            vec3 rectVar = c0 * c0 * bwc;
            float rectWeight = bwc;

            accumBoxMomentTap(cD,  deltaPos + vec2( 0.0,  1.0), curveBias, rectMin, rectMax, rectCenter, rectVar, rectWeight);
            accumBoxMomentTap(cU,  deltaPos + vec2( 0.0, -1.0), curveBias, rectMin, rectMax, rectCenter, rectVar, rectWeight);
            accumBoxMomentTap(cL,  deltaPos + vec2(-1.0,  0.0), curveBias, rectMin, rectMax, rectCenter, rectVar, rectWeight);
            accumBoxMomentTap(cR,  deltaPos + vec2( 1.0,  0.0), curveBias, rectMin, rectMax, rectCenter, rectVar, rectWeight);
            accumBoxMomentTap(cBR, deltaPos + vec2( 1.0,  1.0), curveBias, rectMin, rectMax, rectCenter, rectVar, rectWeight);
            accumBoxMomentTap(cBL, deltaPos + vec2(-1.0,  1.0), curveBias, rectMin, rectMax, rectCenter, rectVar, rectWeight);
            accumBoxMomentTap(cTR, deltaPos + vec2( 1.0, -1.0), curveBias, rectMin, rectMax, rectCenter, rectVar, rectWeight);
            accumBoxMomentTap(cTL, deltaPos + vec2(-1.0, -1.0), curveBias, rectMin, rectMax, rectCenter, rectVar, rectWeight);

            float invRectW = 1.0 / max(rectWeight, 1e-5);
            rectCenter *= invRectW;
            rectVar = sqrt(abs(rectVar * invRectW - rectCenter * rectCenter));

            vec3 wx = spline3ZeroPhase(-deltaPos.x);
            vec3 wy = spline3ZeroPhase(-deltaPos.y);
            vec3 splineColor = (cTL * wx.x + cU * wx.y + cTR * wx.z) * wy.x
                             + (cL  * wx.x + c0 * wx.y + cR  * wx.z) * wy.y
                             + (cBL * wx.x + cD * wx.y + cBR * wx.z) * wy.z;
            vec3 upsampled = clamp(splineColor, rectMin, rectMax);

            if (!prevInBounds || pc.reset > 0.5) {
                outPercep = upsampled;
            } else {
                vec3 historyColor = sampleHistoryCatmullPercep(prevUv);

                float prox = clamp(1.0 - 2.0 * d2c, 0.0, 1.0);
                float wConf = prox * prox;

                float boxScale = max(depthFactor, smoothstep(0.6, 3.5, motionOutPx));
                float boxSize = mix(pc.scaleRatioY, 1.0, boxScale);
                vec3 sboxVar = rectVar * boxSize;
                vec3 clampMin = max(rectMin, rectCenter - sboxVar);
                vec3 clampMax = min(rectMax, rectCenter + sboxVar);
                vec3 clampedHist = clamp(historyColor, clampMin, clampMax);

                // Smoothly hold thin 0xMSAA features across natural standing head sway (<0.7 px/frame),
                // dropping strictly to 0% at 1.8 px/frame so head turns never ghost or trail.
                bool outOfBox = any(greaterThan(clampMin, historyColor)) || any(greaterThan(historyColor, clampMax));
                float stillKeep = 0.70 * (1.0 - smoothstep(0.65, 1.80, motionOutPx)) * (1.0 - depthFactor);
                float lerpContrib = outOfBox ? stillKeep : 1.0;
                vec3 blendedHist = mix(clampedHist, historyColor, clamp(lerpContrib, 0.0, 1.0));

                float micro = smoothstep(0.05, 0.55, motionOutPx);
                float histMass = mix(mix(8.5, 4.2, micro), 1.2, boxScale);
                float motionAlphaFloor = 0.22 * smoothstep(0.8, 3.5, motionOutPx) + 0.65 * depthFactor;
                float alpha = clamp(max(wConf / (histMass + wConf), motionAlphaFloor), 0.0, 1.0);
                outPercep = mix(blendedHist, upsampled, alpha);
            }
        } else {
            // Unjittered fallback: smooth 12-tap SGSR v1 spatial input + bicubic variance-clamped temporal AA
            float calmEdgeSharp = pc.sharpness * 0.40;
            vec3 spatialSgsr1 = sampleSgsr1Percep(jitterUv, calmEdgeSharp);
            float rInner = rOuter * 0.80;
            if (r > rInner) {
                spatialSgsr1 = mix(spatialSgsr1, sampleEyeBilinearPercep(jitterUv), smoothstep(rInner, rOuter, r));
            }
            if (!prevInBounds || pc.reset > 0.5) {
                outPercep = spatialSgsr1;
            } else {
                vec3 historyColor = sampleHistoryCatmullPercep(prevUv);
                ivec2 centerPos = ivec2(jitterUv * renderSize);
                vec3 c0 = fetchEyePercep(centerPos);
                vec3 c1 = fetchEyePercep(centerPos + ivec2( 1,  0));
                vec3 c2 = fetchEyePercep(centerPos + ivec2(-1,  0));
                vec3 c3 = fetchEyePercep(centerPos + ivec2( 0,  1));
                vec3 c4 = fetchEyePercep(centerPos + ivec2( 0, -1));
                vec3 c5 = fetchEyePercep(centerPos + ivec2( 1,  1));
                vec3 c6 = fetchEyePercep(centerPos + ivec2(-1,  1));
                vec3 c7 = fetchEyePercep(centerPos + ivec2( 1, -1));
                vec3 c8 = fetchEyePercep(centerPos + ivec2(-1, -1));

                vec3 boxMin = min(min(min(c0, c1), min(c2, c3)), min(min(c4, c5), min(c6, min(c7, c8))));
                vec3 boxMax = max(max(max(c0, c1), max(c2, c3)), max(max(c4, c5), max(c6, max(c7, c8))));
                boxMin = min(boxMin, spatialSgsr1);
                boxMax = max(boxMax, spatialSgsr1);

                vec3 m1 = (c0 + c1 + c2 + c3 + c4 + c5 + c6 + c7 + c8) * (1.0 / 9.0);
                vec3 m2 = (c0*c0 + c1*c1 + c2*c2 + c3*c3 + c4*c4 + c5*c5 + c6*c6 + c7*c7 + c8*c8) * (1.0 / 9.0);
                vec3 sigma = sqrt(max(m2 - m1 * m1, vec3(0.0)));

                float motionFactor = max(depthFactor, clamp(motionOutPx * 0.12, 0.0, 1.0));
                float gamma = mix(1.65, 0.80, motionFactor);
                vec3 pad = vec3(mix(0.025, 0.0, motionFactor));
                vec3 clampMin = max(boxMin - pad, m1 - gamma * sigma - pad);
                vec3 clampMax = min(boxMax + pad, m1 + gamma * sigma + pad);
                vec3 clampedHist = clamp(historyColor, clampMin, clampMax);

                float calmTrust = 0.55 * (1.0 - smoothstep(0.25, 2.20, motionOutPx)) * (1.0 - depthFactor);
                vec3 blendedHist = mix(clampedHist, historyColor, calmTrust);
                float alpha = clamp(mix(0.10, 0.24, smoothstep(0.20, 2.50, motionOutPx)) + 0.76 * depthFactor, 0.10, 1.0);
                outPercep = mix(blendedHist, spatialSgsr1, alpha);
            }
        }
    }

    outSceneColor = vec4(fromPercep(outPercep), 1.0);
}
