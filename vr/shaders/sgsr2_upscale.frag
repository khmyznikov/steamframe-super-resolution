#version 450
// Adreno 750 Turnip VkRenderPass SGSR v2 (2-pass-fs) Pass 2: Foveated Temporal Upscale + A/B Split.
// Adapted from Snapdragon Game Super Resolution v2 (sgsr/v2/include/glsl_2_pass_fs/sgsr2_upscale.fs)
// Copyright (c) 2024, Qualcomm Innovation Center, Inc. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

layout(set = 0, binding = 0) uniform sampler2D uInputColor;
layout(set = 0, binding = 1) uniform sampler2D uMotionDepthClip;
layout(set = 0, binding = 2) uniform sampler2D uPrevHistory;

layout(location = 0) out vec4 outSceneColor;

layout(push_constant) uniform Sgsr2UpscalePush {
    int   texW;             // Underlying color VkImage width (e.g. 3072 for 2WxH atlas, or 1536)
    int   texH;             // Underlying color VkImage height
    int   subX;             // Eye sub-rect X origin in color texels
    int   subY;             // Eye sub-rect Y origin in color texels
    int   subW;             // Eye render width (e.g. 1536)
    int   subH;             // Eye render height (e.g. 1536)
    int   outW;             // Display output width (e.g. 2496)
    int   outH;             // Display output height (e.g. 2496)
    float jitterX;          // Sub-pixel jitter [-0.5, +0.5] in render pixels (0 in default VR mode)
    float jitterY;
    float scaleRatioX;      // float(outW) / float(subW)
    float prevGazeHeadTanX; // Previous frame's head-space gaze tangent X for core-history validity
    float gazeHeadTanX;     // Current frame's head-space gaze tangent X (0 if untracked)
    float reset;            // 1.0 on first frame / cut, 0.0 steady-state
    float sharpness;        // User sharpness setting (0..1.5); pre-TAA gain is capped while Comp Fuse handles display tier
    int   modeFlags;        // bit 4 (16): hud | bit 9 (512): isSplit | bit 11 (2048): srgbInOut | bit 12 (4096): histPercepIO | bit 14 (16384): eyeTracked
    float tanL;
    float tanR;
    float tanY0;
    float tanY1;
    float r00; float r01; float r02;
    float r10; float r11; float r12;
    float r20; float r21; float r22;
    float roiHalfTan;
    float gazeHeadTanY;     // Current frame's head-space gaze tangent Y (0 if untracked)
    float prevGazeHeadTanY; // Previous frame's head-space gaze tangent Y for core-history validity
} pc;

vec3 toPercep(vec3 c) {
    return ((pc.modeFlags & 2048) != 0) ? sqrt(max(c, vec3(0.0))) : c;
}

vec4 toPercep4(vec4 c) {
    return ((pc.modeFlags & 2048) != 0) ? sqrt(max(c, vec4(0.0))) : c;
}

vec3 toHistPercep(vec3 c) {
    return ((pc.modeFlags & 4096) != 0) ? c : toPercep(c);
}

vec3 fromPercep(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return ((pc.modeFlags & 2048) != 0) ? (c * c) : c;
}

vec3 fromHistPercep(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return ((pc.modeFlags & 4096) != 0) ? c : fromPercep(c);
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

// Companion quadratic B-spline with identical DC=1 and first moment = u (0.000000 linear-ramp phase error):
// splineColor - blurColor isolates pure second-derivative texture micro-contrast with zero Halton jitter wobble!
vec3 bSpline3ZeroPhase(float u) {
    u = clamp(u, -0.5, 0.5);
    float m = 0.5 - u;
    float p = 0.5 + u;
    return vec3(0.5 * m * m, 0.75 - u * u, 0.5 * p * p);
}

// Exact 9-tap separable anti-ringing Catmull-Rom history sampler (weights sum identically to 1.0)
// Paired with a scale-matched +/-0.5 render-texel bilinear quad (`halfRenderUv`) so `outHistMean` &
// `outHistSpan` have the EXACT same angular footprint and Nyquist zero as `curLowMean` & `curLowSpan`!
vec3 sampleHistoryCatmullPercep(vec2 uv, vec2 halfRenderUv, out float outHistSpan, out vec3 outHistMean) {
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
    vec2 tc3  = clamp((tc1 + 2.0) * invSize, 0.5 * invSize, 0.5 * invSize + (texSize - 1.0) * invSize);
    vec2 tc12 = clamp((tc1 + w2 / max(w12, vec2(1e-5))) * invSize, 0.5 * invSize, 1.0 - 0.5 * invSize);

    vec3 c0 = toHistPercep(textureLod(uPrevHistory, vec2(tc12.x, tc0.y ), 0.0).rgb);
    vec3 c1 = toHistPercep(textureLod(uPrevHistory, vec2(tc0.x,  tc12.y), 0.0).rgb);
    vec3 c2 = toHistPercep(textureLod(uPrevHistory, vec2(tc12.x, tc12.y), 0.0).rgb);
    vec3 c3 = toHistPercep(textureLod(uPrevHistory, vec2(tc3.x,  tc12.y), 0.0).rgb);
    vec3 c4 = toHistPercep(textureLod(uPrevHistory, vec2(tc12.x, tc3.y ), 0.0).rgb);
    vec3 c5 = toHistPercep(textureLod(uPrevHistory, vec2(tc0.x,  tc0.y ), 0.0).rgb);
    vec3 c6 = toHistPercep(textureLod(uPrevHistory, vec2(tc3.x,  tc0.y ), 0.0).rgb);
    vec3 c7 = toHistPercep(textureLod(uPrevHistory, vec2(tc0.x,  tc3.y ), 0.0).rgb);
    vec3 c8 = toHistPercep(textureLod(uPrevHistory, vec2(tc3.x,  tc3.y ), 0.0).rgb);

    vec3 cMin = min(min(min(c0, c1), min(c3, c4)), c2);
    vec3 cMax = max(max(max(c0, c1), max(c3, c4)), c2);
    vec3 sum = (c5 * w0.x + c0 * w12.x + c6 * w3.x) * w0.y
             + (c1 * w0.x + c2 * w12.x + c3 * w3.x) * w12.y
             + (c7 * w0.x + c4 * w12.x + c8 * w3.x) * w3.y;
    vec3 catmullRes = clamp(sum, cMin, cMax);

    vec2 uvLo = 0.5 * invSize;
    vec2 uvHi = 1.0 - 0.5 * invSize;
    vec3 h00 = toHistPercep(textureLod(uPrevHistory, clamp(uv + vec2(-halfRenderUv.x, -halfRenderUv.y), uvLo, uvHi), 0.0).rgb);
    vec3 h10 = toHistPercep(textureLod(uPrevHistory, clamp(uv + vec2( halfRenderUv.x, -halfRenderUv.y), uvLo, uvHi), 0.0).rgb);
    vec3 h01 = toHistPercep(textureLod(uPrevHistory, clamp(uv + vec2(-halfRenderUv.x,  halfRenderUv.y), uvLo, uvHi), 0.0).rgb);
    vec3 h11 = toHistPercep(textureLod(uPrevHistory, clamp(uv + vec2( halfRenderUv.x,  halfRenderUv.y), uvLo, uvHi), 0.0).rgb);
    vec3 hMin4 = min(min(h00, h10), min(h01, h11));
    vec3 hMax4 = max(max(h00, h10), max(h01, h11));
    vec3 hSpan4 = hMax4 - hMin4;
    outHistSpan = max(hSpan4.r, max(hSpan4.g, hSpan4.b));
    outHistMean = 0.25 * (h00 + h10 + h01 + h11);
    return catmullRes;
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
vec3 sampleSgsr1Percep(vec2 eyeUv, vec3 preSampledCenter, bool hasPreSample, float edgeSharpness) {
    vec2 texSize = vec2(float(pc.texW), float(pc.texH));
    vec2 invSize = 1.0 / texSize;
    // Conservative 2.0-texel border margin prevents right-hand +2 gather from crossing the stereo atlas seam!
    vec2 uvLo = (vec2(float(pc.subX), float(pc.subY)) + vec2(2.0)) * invSize;
    vec2 uvHi = max(uvLo, (vec2(float(pc.subX + pc.subW), float(pc.subY + pc.subH)) - vec2(2.0)) * invSize);
    vec2 rawUv = (vec2(float(pc.subX), float(pc.subY)) + eyeUv * vec2(float(pc.subW), float(pc.subH))) * invSize;
    vec2 uv = clamp(rawUv, uvLo, uvHi);

    bool inInterior = hasPreSample && all(equal(uv, rawUv));
    vec3 color = inInterior ? preSampledCenter : toPercep(textureLod(uInputColor, uv, 0.0).rgb);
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
    float baseGain = 1.0 + clamp(edgeSharpness, 0.0, 1.5) * (1.0 / 0.45);
    float span = maxY - minY;
    float highContrast = smoothstep(0.14, 0.42, span);
    float gain = mix(baseGain, min(baseGain, 1.05), highContrast);
    float deltaY = clamp(gain * finalY, minY, maxY) - cw;
    float limit = mix(23.0 / 255.0, 7.0 / 255.0, highContrast);
    deltaY = clamp(deltaY, -limit, limit);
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
    vec2 gazeDelta = headTan - vec2(pc.gazeHeadTanX, pc.gazeHeadTanY);
    float r = length(gazeDelta);
    float rOuter = pc.roiHalfTan * 1.24;
    float rInner = rOuter * 0.82;

    vec2 jitterOff = vec2(pc.jitterX, pc.jitterY);
    vec2 jitterUv = clamp(hruv + jitterOff * renderSizeRcp, vec2(0.0), vec2(1.0));

    bool hudOn      = ((pc.modeFlags & 16) != 0) && ((pc.modeFlags & 4096) == 0);
    bool isSplit    = (pc.modeFlags & 512) != 0;

    if (isSplit && hudOn && abs(headTan.x) <= 0.0025) {
        outSceneColor = vec4(fromHistPercep(vec3(0.15, 0.95, 0.55)), 1.0);
        return;
    }
    if (hudOn && rOuter > 0.0 && abs(r - rOuter) <= 0.0055) {
        outSceneColor = vec4(fromHistPercep(vec3(0.15, 0.85, 1.00)), 1.0);
        return;
    }

    // Periphery outside eye-tracked ROI: 1 bilinear tap and ZERO uMotionDepthClip / uPrevHistory reads
    vec3 periphPercep = sampleEyeBilinearPercep(jitterUv);

    // Left half in sgsr2_split: single-frame spatial SGSR v1 with matching rInner..rOuter feather for exact A/B comparison
    if (isSplit && headTan.x < 0.0) {
        vec3 sgsr1Left = periphPercep;
        if (r < rOuter) {
            vec3 sgCore = sampleSgsr1Percep(jitterUv, periphPercep, true, pc.sharpness);
            sgsr1Left = (r <= rInner) ? sgCore : mix(sgCore, periphPercep, smoothstep(rInner, rOuter, r));
        }
        outSceneColor = vec4(fromHistPercep(sgsr1Left), 1.0);
        return;
    }

    if (r >= rOuter) {
        outSceneColor = vec4(fromHistPercep(periphPercep), 1.0);
        return;
    }

    bool hasJit = (abs(pc.jitterX) + abs(pc.jitterY) > 1e-4);
    vec2 halfRenderUv = 0.5 * renderSizeRcp;

    float depthFactor = 0.0;
    vec2 prevUv = hruv;
    float qPrev = 0.0;
    if (hasJit || (pc.reset <= 0.5 && rInner > 0.0)) {
        vec3 mda = textureLod(uMotionDepthClip, jitterUv, 0.0).xyz;
        vec2 motion = mda.xy;
        depthFactor = mda.z;

        prevUv = -0.5 * motion + hruv;
        bool prevInBounds = (prevUv.x >= 0.0 && prevUv.x <= 1.0 && prevUv.y >= 0.0 && prevUv.y <= 1.0);
        prevUv = clamp(prevUv, vec2(0.0), vec2(1.0));

        // Evaluate whether prevUv came from last frame's clean unfeathered temporal core (rPrev < rInner - Catmull margin):
        // Rejects peripheral bilinear & feathered pixels exposed by eye saccades so newly foveated regions never tremble!
        if (prevInBounds && pc.reset <= 0.5 && rInner > 0.0) {
            vec3 prevDEye = vec3(mix(pc.tanL, pc.tanR, prevUv.x), mix(pc.tanY0, pc.tanY1, prevUv.y), -1.0);
            vec3 prevDHead = vec3(
                dot(vec3(pc.r00, pc.r01, pc.r02), prevDEye),
                dot(vec3(pc.r10, pc.r11, pc.r12), prevDEye),
                dot(vec3(pc.r20, pc.r21, pc.r22), prevDEye)
            );
            vec2 prevHeadTan = prevDHead.xy / max(-prevDHead.z, 1e-4);
            float rPrev = length(prevHeadTan - vec2(pc.prevGazeHeadTanX, pc.prevGazeHeadTanY));
            float catmullMargin = 2.5 * max(abs(pc.tanR - pc.tanL), abs(pc.tanY1 - pc.tanY0)) / max(float(pc.outW), 1.0);
            float rCoreSafe = max(0.0, rInner - catmullMargin);
            qPrev = 1.0 - smoothstep(rCoreSafe * 0.90, max(rCoreSafe, 1e-5), rPrev);
        }
    }

    vec3 outPercep;

    if (!hasJit) {
        // Pre-TAA SGSR 1 gain is capped at Qualcomm stock 0.45 (2.0x) while Comp Fuse handles higher display sharpness tiers,
        // preventing 4.44x pre-TAA over-sharpening from inflating temporal variance and edge chatter!
        float preTaaSharp = min(pc.sharpness, 0.45);
        vec3 sgsr1Cur = sampleSgsr1Percep(hruv, periphPercep, true, preTaaSharp);
        if (qPrev <= 1e-3) {
            outPercep = sgsr1Cur;
        } else {
            ivec2 inputPos = clamp(ivec2(jitterUv * renderSize), ivec2(0), ivec2(pc.subW - 1, pc.subH - 1));
            vec3 cTL = fetchEyePercep(inputPos + ivec2(-1, -1));
            vec3 cU  = fetchEyePercep(inputPos + ivec2( 0, -1));
            vec3 cTR = fetchEyePercep(inputPos + ivec2( 1, -1));
            vec3 cL  = fetchEyePercep(inputPos + ivec2(-1,  0));
            vec3 c0  = fetchEyePercep(inputPos);
            vec3 cR  = fetchEyePercep(inputPos + ivec2( 1,  0));
            vec3 cBL = fetchEyePercep(inputPos + ivec2(-1,  1));
            vec3 cD  = fetchEyePercep(inputPos + ivec2( 0,  1));
            vec3 cBR = fetchEyePercep(inputPos + ivec2( 1,  1));

            vec3 c3Min = min(c0, min(min(min(cL, cR), min(cU, cD)), min(min(cTL, cTR), min(cBL, cBR))));
            vec3 c3Max = max(c0, max(max(max(cL, cR), max(cU, cD)), max(max(cTL, cTR), max(cBL, cBR))));

            vec3 rectCenter = (c0 * 4.0 + (cL + cR + cU + cD) * 2.0 + (cTL + cTR + cBL + cBR)) * (1.0 / 16.0);
            vec3 rectSq     = (c0*c0 * 4.0 + (cL*cL + cR*cR + cU*cU + cD*cD) * 2.0 + (cTL*cTL + cTR*cTR + cBL*cBL + cBR*cBR)) * (1.0 / 16.0);
            vec3 rectVar    = sqrt(max(rectSq - rectCenter * rectCenter, vec3(1e-8)));
            vec3 inSpan3    = c3Max - c3Min;
            float inSpan    = max(inSpan3.r, max(inSpan3.g, inSpan3.b));
            float isSilhouette = smoothstep(0.24, 0.48, inSpan);

            // Matched +/-0.5 render-px bilinear quad on current input so curLowMean/curLowSpan have the
            // EXACT same continuous footprint and sub-pixel phase response as histLowMean/histLowSpan!
            vec3 q00 = sampleEyeBilinearPercep(hruv + vec2(-halfRenderUv.x, -halfRenderUv.y));
            vec3 q10 = sampleEyeBilinearPercep(hruv + vec2( halfRenderUv.x, -halfRenderUv.y));
            vec3 q01 = sampleEyeBilinearPercep(hruv + vec2(-halfRenderUv.x,  halfRenderUv.y));
            vec3 q11 = sampleEyeBilinearPercep(hruv + vec2( halfRenderUv.x,  halfRenderUv.y));
            vec3 curLowMean  = 0.25 * (q00 + q10 + q01 + q11);
            vec3 curLowMin   = min(min(q00, q10), min(q01, q11));
            vec3 curLowMax   = max(max(q00, q10), max(q01, q11));
            vec3 clSpan3     = curLowMax - curLowMin;
            float curLowSpan = max(clSpan3.r, max(clSpan3.g, clSpan3.b));

            float histLowSpan = 0.0;
            vec3 histLowMean  = vec3(0.0);
            vec3 historyColor = sampleHistoryCatmullPercep(prevUv, halfRenderUv, histLowSpan, histLowMean);

            // 1.5 LSB quantization dead-zone + smooth boxReact threshold eliminates the 1-LSB 8-bit static limit cycle!
            vec3 lowSigma  = max(0.45 * (curLowMax - curLowMin), vec3(0.016));
            vec3 meanResid = max(abs(histLowMean - curLowMean) - vec3(1.5 / 255.0), vec3(0.0));
            float innovZ   = max(meanResid.r / lowSigma.r,
                                 max(meanResid.g / lowSigma.g, meanResid.b / lowSigma.b));
            float innov    = smoothstep(0.60, 1.45, innovZ) * (1.0 - 0.75 * isSilhouette);

            float contrastRatio = histLowSpan / max(curLowSpan * 0.85, 1e-4);
            float texActive     = smoothstep(0.022, 0.060, curLowSpan) * (1.0 - isSilhouette);
            float smudgeLoss    = (1.0 - smoothstep(0.28, 0.62, contrastRatio)) * texActive;

            float antiSmudge = max(innov, smudgeLoss);
            float boxReact   = max(depthFactor, smoothstep(0.15, 0.85, antiSmudge));

            float baseBox = mix(1.10, 1.60, isSilhouette);
            float boxSize = mix(baseBox, 0.28, boxReact);
            vec3 sboxVar  = rectVar * boxSize;
            vec3 curAnchor = mix(sgsr1Cur, rectCenter, boxReact);
            vec3 loBox = min(max(c3Min, rectCenter - sboxVar), curAnchor);
            vec3 hiBox = max(min(c3Max, rectCenter + sboxVar), curAnchor);
            vec3 clampedHist = clamp(historyColor, loBox, hiBox);

            float baseAlpha = mix(0.36, 0.20, isSilhouette);
            float alpha = clamp(max(baseAlpha, max(depthFactor, 0.75 * antiSmudge)), 0.18, 1.0);
            float wHist = (1.0 - alpha) * qPrev;
            outPercep = mix(sgsr1Cur, clampedHist, wHist);
        }
    } else {
        // Opt-in SF_VR_SGSR2_JITTER=1 path: 4-phase antithetic RGSS + zero-phase spline reconstruction
        ivec2 inputPos = clamp(ivec2(jitterUv * renderSize), ivec2(0), ivec2(pc.subW - 1, pc.subH - 1));
        vec3 cTL = fetchEyePercep(inputPos + ivec2(-1, -1));
        vec3 cU  = fetchEyePercep(inputPos + ivec2( 0, -1));
        vec3 cTR = fetchEyePercep(inputPos + ivec2( 1, -1));
        vec3 cL  = fetchEyePercep(inputPos + ivec2(-1,  0));
        vec3 c0  = fetchEyePercep(inputPos);
        vec3 cR  = fetchEyePercep(inputPos + ivec2( 1,  0));
        vec3 cBL = fetchEyePercep(inputPos + ivec2(-1,  1));
        vec3 cD  = fetchEyePercep(inputPos + ivec2( 0,  1));
        vec3 cBR = fetchEyePercep(inputPos + ivec2( 1,  1));

        vec3 c3Min = min(c0, min(min(min(cL, cR), min(cU, cD)), min(min(cTL, cTR), min(cBL, cBR))));
        vec3 c3Max = max(c0, max(max(max(cL, cR), max(cU, cD)), max(max(cTL, cTR), max(cBL, cBR))));

        vec2 srcPos = vec2(inputPos) + vec2(0.5) - jitterOff;
        vec2 deltaPos = srcPos - hruv * renderSize;
        // inputPos already selects the nearest source texel (|deltaPos| <= 0.5), so direct distance is exact!
        float minD2 = dot(deltaPos, deltaPos) * (pc.scaleRatioX * pc.scaleRatioX);

        ivec2 unjitPos = clamp(ivec2(hruv * renderSize), ivec2(0), ivec2(pc.subW - 1, pc.subH - 1));
        vec3 uMin = c3Min;
        vec3 uMax = c3Max;
        vec3 uSum = vec3(0.0);
        vec3 uSq  = vec3(0.0);
        if (unjitPos == inputPos) {
            uSum = (c0 * 4.0 + (cL + cR + cU + cD) * 2.0 + (cTL + cTR + cBL + cBR)) * (1.0 / 16.0);
            uSq  = (c0*c0 * 4.0 + (cL*cL + cR*cR + cU*cU + cD*cD) * 2.0 + (cTL*cTL + cTR*cTR + cBL*cBL + cBR*cBR)) * (1.0 / 16.0);
        } else {
            for (int jy = -1; jy <= 1; ++jy) {
                float wyB = (jy == 0) ? 2.0 : 1.0;
                for (int jx = -1; jx <= 1; ++jx) {
                    float wB = wyB * ((jx == 0) ? 2.0 : 1.0) * (1.0 / 16.0);
                    vec3 tv = fetchEyePercep(unjitPos + ivec2(jx, jy));
                    uMin = min(uMin, tv);
                    uMax = max(uMax, tv);
                    uSum += tv * wB;
                    uSq  += tv * tv * wB;
                }
            }
        }
        vec3 rectCenter = uSum;
        vec3 uVar = sqrt(max(uSq - rectCenter * rectCenter, vec3(1e-8)));
        vec3 rectVar = max(uVar, (uMax - uMin) * 0.28);
        vec3 rectMin = uMin;
        vec3 rectMax = uMax;

        vec3 inSpan3 = rectMax - rectMin;
        float inSpan = max(inSpan3.r, max(inSpan3.g, inSpan3.b));
        float isSilhouette = smoothstep(0.26, 0.48, inSpan);

        vec3 wx = spline3ZeroPhase(-deltaPos.x);
        vec3 wy = spline3ZeroPhase(-deltaPos.y);
        vec3 splineColor = (cTL * wx.x + cU * wx.y + cTR * wx.z) * wy.x
                         + (cL  * wx.x + c0 * wx.y + cR  * wx.z) * wy.y
                         + (cBL * wx.x + cD * wx.y + cBR * wx.z) * wy.z;

        vec3 bx = bSpline3ZeroPhase(-deltaPos.x);
        vec3 by = bSpline3ZeroPhase(-deltaPos.y);
        vec3 blurColor = (cTL * bx.x + cU * bx.y + cTR * bx.z) * by.x
                       + (cL  * bx.x + c0 * bx.y + cR  * bx.z) * by.y
                       + (cBL * bx.x + cD * bx.y + cBR * bx.z) * by.z;

        vec3 splineClamped = clamp(splineColor, c3Min, c3Max);
        vec3 upsampled = splineClamped;
        if (pc.sharpness > 1e-3) {
            vec3 headroom = clamp(4.0 * min(c3Min, vec3(1.0) - c3Max), vec3(0.0), vec3(1.0));
            float sharpGain = (pc.sharpness / 0.45) * 0.95 * (1.0 - 0.90 * isSilhouette);
            upsampled = clamp(splineClamped + (splineClamped - blurColor) * (sharpGain * headroom), c3Min, c3Max);
        }

        if (qPrev <= 1e-3) {
            outPercep = upsampled;
        } else {
            vec3 q00 = sampleEyeBilinearPercep(jitterUv + vec2(-halfRenderUv.x, -halfRenderUv.y));
            vec3 q10 = sampleEyeBilinearPercep(jitterUv + vec2( halfRenderUv.x, -halfRenderUv.y));
            vec3 q01 = sampleEyeBilinearPercep(jitterUv + vec2(-halfRenderUv.x,  halfRenderUv.y));
            vec3 q11 = sampleEyeBilinearPercep(jitterUv + vec2( halfRenderUv.x,  halfRenderUv.y));
            vec3 curLowMean = 0.25 * (q00 + q10 + q01 + q11);
            vec3 curLowMin  = min(min(q00, q10), min(q01, q11));
            vec3 curLowMax  = max(max(q00, q10), max(q01, q11));
            vec3 clSpan3    = curLowMax - curLowMin;
            float curLowSpan = max(clSpan3.r, max(clSpan3.g, clSpan3.b));

            float histLowSpan = 0.0;
            vec3 histLowMean  = vec3(0.0);
            vec3 historyColor = sampleHistoryCatmullPercep(prevUv, halfRenderUv, histLowSpan, histLowMean);

            float kw = fastNegExp(-3.0 * minD2);
            float silGate = 1.0 - isSilhouette;
            vec3 lowSigma = max(0.40 * (curLowMax - curLowMin), vec3(0.016));
            vec3 meanResid = max(abs(histLowMean - curLowMean) - vec3(1.5 / 255.0), vec3(0.0));
            float innovZ = max(meanResid.r / lowSigma.r,
                               max(meanResid.g / lowSigma.g, meanResid.b / lowSigma.b)) * silGate;
            float innov = smoothstep(0.60, 1.45, innovZ);

            float contrastRatio = histLowSpan / max(curLowSpan * 0.85, 1e-4);
            float texActive = smoothstep(0.024, 0.065, curLowSpan) * silGate;
            float smudgeLoss = (1.0 - smoothstep(0.28, 0.62, contrastRatio)) * texActive;

            float antiSmudge = max(innov, smudgeLoss);
            float reactivity = max(depthFactor, smoothstep(0.15, 0.85, antiSmudge));

            float baseBox = mix(1.25, 2.00, isSilhouette);
            float boxSize = mix(baseBox, 0.35, reactivity);
            vec3 sboxVar = rectVar * boxSize;
            vec3 clampMin = max(rectMin, rectCenter - sboxVar);
            vec3 clampMax = min(rectMax, rectCenter + sboxVar);
            vec3 clampedHist = clamp(historyColor, clampMin, clampMax);

            float baseAlpha = (0.07 + 0.09 * kw) * mix(1.0, 0.50, isSilhouette);
            float reactiveAlpha = max(depthFactor, 0.68 * antiSmudge);
            float alpha = clamp(max(baseAlpha, reactiveAlpha), 0.035, 1.0);
            outPercep = mix(upsampled, clampedHist, (1.0 - alpha) * qPrev);
        }
    }

    if (r > rInner) {
        outPercep = mix(outPercep, periphPercep, smoothstep(rInner, rOuter, r));
    }

    outSceneColor = vec4(fromHistPercep(outPercep), 1.0);
}
