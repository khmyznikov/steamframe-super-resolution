#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
// Adreno 750 Turnip zero-copy VkRenderPass 1-pass circular foveated upscaler (GMEM + UBWC).
// Supports Qualcomm SGSR v1 12-tap anisotropic edge-directed Lanczos (sgsr1 / sgsr1_split),
// 5-tap anti-ringing Catmull-Rom + zero-fetch FP16 RCAS (fgpu / fgpu_split / gpu),
// 1-tap hardware bilinear, and 1-tap nearest directly into SteamVR's compositor VkImage.

layout(set = 0, binding = 0) uniform sampler2D uLowResEye;
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform PushConsts {
    int inW;
    int inH;
    int outW;
    int outH;
    int roiOutX;
    int roiOutY;
    int roiOutW;
    int roiOutH;
    float gazeHeadTanX;
    float gazeHeadTanY;
    int featherPx;
    int modeFlags; // bits 0..3: dispMode | bit 4: hud | bits 7..8: compare | bit 10 (1024): unormInSrgbOut | bit 11 (2048): srgbInSrgbOut | bit 12 (4096): hasSrcSubrect | bit 13 (8192): fxaa
    float tanL;
    float tanR;
    float tanY0;
    float tanY1;
    float r00; float r01; float r02;
    float r10; float r11; float r12;
    float r20; float r21; float r22;
    float roiHalfTan;
    float sharpness;
} pc;

vec3 toPercep(vec3 c) {
    return ((pc.modeFlags & 2048) != 0) ? sqrt(max(c, vec3(0.0))) : c;
}

vec4 toPercep4(vec4 c) {
    return ((pc.modeFlags & 2048) != 0) ? sqrt(max(c, vec4(0.0))) : c;
}

vec3 fromPercep(vec3 c) {
    return ((pc.modeFlags & 2048) != 0) ? (c * c) : c;
}

vec3 hudColor(vec3 srgbCol) {
    return ((pc.modeFlags & 2048) != 0) ? (srgbCol * srgbCol) : srgbCol;
}

vec3 sampleCatmullRom5Rcas(vec2 uv, float sharpAmt, vec2 uvLo, vec2 uvHi) {
    vec2 texSize = vec2(float(pc.inW), float(pc.inH));
    vec2 invSize = 1.0 / texSize;
    vec2 pos = uv * texSize;
    vec2 tc1 = floor(pos - 0.5) + 0.5;
    vec2 f = pos - tc1;
    vec2 f2 = f * f;
    vec2 f3 = f2 * f;

    vec2 w0f  = f2 - 0.5 * (f3 + f);
    vec2 w12f = 1.0 - 0.5 * f2 + 0.5 * f;
    vec2 w2f  = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
    vec2 w3f  = 0.5 * (f3 - f2);

    vec2 tc0  = clamp((tc1 - 1.0) * invSize, uvLo, uvHi);
    vec2 tc3  = clamp((tc1 + 2.0) * invSize, uvLo, uvHi);
    vec2 tc12 = clamp((tc1 + w2f / max(w12f, vec2(1e-5))) * invSize, uvLo, uvHi);

    f16vec2 w0 = f16vec2(w0f), w12 = f16vec2(w12f), w3 = f16vec2(w3f);
    float16_t s0 = w12.x * w0.y;
    float16_t s1 = w0.x  * w12.y;
    float16_t s2 = w12.x * w12.y;
    float16_t s3 = w3.x  * w12.y;
    float16_t s4 = w12.x * w3.y;
    float16_t invSum = float16_t(1.0) / max(w12.x + w12.y - s2, float16_t(1e-3));

    f16vec3 c0 = f16vec3(toPercep(textureLod(uLowResEye, vec2(tc12.x, tc0.y ), 0.0).rgb));
    f16vec3 c1 = f16vec3(toPercep(textureLod(uLowResEye, vec2(tc0.x,  tc12.y), 0.0).rgb));
    f16vec3 c2 = f16vec3(toPercep(textureLod(uLowResEye, vec2(tc12.x, tc12.y), 0.0).rgb));
    f16vec3 c3 = f16vec3(toPercep(textureLod(uLowResEye, vec2(tc3.x,  tc12.y), 0.0).rgb));
    f16vec3 c4 = f16vec3(toPercep(textureLod(uLowResEye, vec2(tc12.x, tc3.y ), 0.0).rgb));

    f16vec3 cMin = min(min(min(c0, c1), min(c3, c4)), c2);
    f16vec3 cMax = max(max(max(c0, c1), max(c3, c4)), c2);
    f16vec3 bicubic = clamp((c0 * s0 + c1 * s1 + c2 * s2 + c3 * s3 + c4 * s4) * invSum, cMin, cMax);
    if (sharpAmt > 1e-3) {
        f16vec3 neigh = float16_t(0.25) * (c0 + c1 + c3 + c4);
        f16vec3 headroom = clamp(float16_t(4.0) * min(cMin, f16vec3(1.0) - cMax), f16vec3(0.0), f16vec3(1.0));
        f16vec3 wSharp = f16vec3(float16_t(sharpAmt)) * headroom;
        f16vec3 span = cMax - cMin;
        f16vec3 loLim = max(cMin - float16_t(0.05) * float16_t(sharpAmt) * span, f16vec3(0.0));
        f16vec3 hiLim = min(cMax + float16_t(0.05) * float16_t(sharpAmt) * span, f16vec3(1.0));
        bicubic = clamp(bicubic + (bicubic - neigh) * wSharp, loLim, hiLim);
    }
    return fromPercep(vec3(bicubic));
}

vec3 sampleBilinear(vec2 uv) {
    return textureLod(uLowResEye, uv, 0.0).rgb;
}

vec3 sampleNearest(int ox, int oy, ivec2 subOrigin, ivec2 subSize) {
    int sx = subOrigin.x + clamp(((2 * ox + 1) * subSize.x) / (2 * max(pc.outW, 1)), 0, subSize.x - 1);
    int sy = subOrigin.y + clamp(((2 * oy + 1) * subSize.y) / (2 * max(pc.outH, 1)), 0, subSize.y - 1);
    return texelFetch(uLowResEye, ivec2(sx, sy), 0).rgb;
}

// Adapted from Snapdragon Game Super Resolution v1 (sgsr1_shader_mobile_edge_direction.frag)
// Copyright (c) 2023-2025, Qualcomm Innovation Center, Inc. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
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

vec3 sampleSgsr1Edge(vec2 uv, float edgeSharpness, vec2 uvLo, vec2 uvHi) {
    vec2 texSize = vec2(float(pc.inW), float(pc.inH));
    vec2 invSize = 1.0 / texSize;
    // 2.0-texel margin (uvLo already has +0.5 -> +2.0 total) keeps right-hand +2 gather strictly inside eye sub-rect
    uv = clamp(uv, uvLo + 1.5 * invSize, max(uvLo + 1.5 * invSize, uvHi - 1.5 * invSize));
    vec3 baseLin = textureLod(uLowResEye, uv, 0.0).rgb;
    vec3 color = toPercep(baseLin);
    vec2 imgCoord = uv * texSize + vec2(-0.5, 0.5);
    vec2 imgCoordPixel = floor(imgCoord);
    vec2 coord = imgCoordPixel * invSize;
    vec2 pl = imgCoord - imgCoordPixel;
    vec4 left = toPercep4(textureGather(uLowResEye, coord, 1));

    float edgeVote = abs(left.z - left.y) + abs(color.g - left.y) + abs(color.g - left.z);
    float edgeFade = smoothstep(3.0 / 255.0, 14.0 / 255.0, edgeVote);
    if (edgeFade <= 0.0001) {
        return baseLin;
    }
    coord.x += invSize.x;
    vec4 right = toPercep4(textureGather(uLowResEye, coord + vec2(invSize.x, 0.0), 1));
    vec4 upDown;
    upDown.xy = toPercep4(textureGather(uLowResEye, coord + vec2(0.0, -invSize.y), 1)).wz;
    upDown.zw = toPercep4(textureGather(uLowResEye, coord + vec2(0.0,  invSize.y), 1)).yx;

    float mean = (left.y + left.z + right.x + right.w) * 0.25;
    left -= vec4(mean);
    right -= vec4(mean);
    upDown -= vec4(mean);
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
    // Monotonic C0-continuous sharpness curve: 1.0 at sharpness=0.0, 2.0 (Qualcomm stock) at sharpness=0.45
    float baseGain = 1.0 + clamp(edgeSharpness, 0.0, 1.5) * (1.0 / 0.45);
    float span = maxY - minY;
    float highContrast = smoothstep(0.14, 0.42, span);
    float gain = mix(baseGain, min(baseGain, 1.05), highContrast);
    float deltaY = (clamp(gain * finalY, minY, maxY) - cw) * edgeFade;
    float limit = mix(23.0 / 255.0, 7.0 / 255.0, highContrast);
    deltaY = clamp(deltaY, -limit, limit);
    return fromPercep(clamp(color + vec3(deltaY), 0.0, 1.0));
}

// Fast 1-pass FXAA 3.11 Console/Mobile directional + ridge-aware sub-pixel anti-aliasing on low-res eye input:
// - Snaps neighborhood luma probes to exact input texel centers (preventing 8:13 upscaling phase shimmer)
// - Uses curvature vs net-gradient ridge detection to soften 1-px bold $alphatest bars without blurring wall textures
vec3 applyFxaaEdges(vec3 fovCol, vec2 uv, vec2 uvLo, vec2 uvHi) {
    vec2 texSize = vec2(float(pc.inW), float(pc.inH));
    vec2 invSize = 1.0 / texSize;
    vec2 tc = clamp((floor(uv * texSize) + vec2(0.5)) * invSize, uvLo, uvHi);
    vec2 h = 0.5 * invSize;
    vec3 rgbM  = textureLod(uLowResEye, tc, 0.0).rgb;
    vec3 rgbNW = textureLod(uLowResEye, clamp(tc + vec2(-h.x, -h.y), uvLo, uvHi), 0.0).rgb;
    vec3 rgbNE = textureLod(uLowResEye, clamp(tc + vec2( h.x, -h.y), uvLo, uvHi), 0.0).rgb;
    vec3 rgbSW = textureLod(uLowResEye, clamp(tc + vec2(-h.x,  h.y), uvLo, uvHi), 0.0).rgb;
    vec3 rgbSE = textureLod(uLowResEye, clamp(tc + vec2( h.x,  h.y), uvLo, uvHi), 0.0).rgb;

    float lumaM  = toPercep(rgbM).g;
    float lumaNW = toPercep(rgbNW).g;
    float lumaNE = toPercep(rgbNE).g;
    float lumaSW = toPercep(rgbSW).g;
    float lumaSE = toPercep(rgbSE).g;

    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));
    float range = lumaMax - lumaMin;
    float edgeMask = smoothstep(0.08, 0.24, range);
    if (edgeMask <= 0.001) {
        return fovCol;
    }

    vec2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));
    float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * 0.125), 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, vec2(-6.0), vec2(6.0)) * invSize;

    vec3 rgbA = 0.5 * (
        textureLod(uLowResEye, clamp(uv + dir * (1.0 / 3.0 - 0.5), uvLo, uvHi), 0.0).rgb +
        textureLod(uLowResEye, clamp(uv + dir * (2.0 / 3.0 - 0.5), uvLo, uvHi), 0.0).rgb);
    vec3 rgbB = rgbA * 0.5 + 0.25 * (
        textureLod(uLowResEye, clamp(uv - dir * 0.5, uvLo, uvHi), 0.0).rgb +
        textureLod(uLowResEye, clamp(uv + dir * 0.5, uvLo, uvHi), 0.0).rgb);

    float lumaB = toPercep(rgbB).g;
    vec3 fxaaEdge = (lumaB < lumaMin || lumaB > lumaMax) ? rgbA : rgbB;

    // Ridge-aware thin-bar detector: isolated 1-px bars have high symmetric curvature and cancelling net gradient
    float rangeInv = 1.0 / max(range, 1e-4);
    vec3 rgbAvg4 = 0.25 * (rgbNW + rgbNE + rgbSW + rgbSE);
    float avg4 = 0.25 * (lumaNW + lumaNE + lumaSW + lumaSE);
    float curvature = clamp(abs(avg4 - lumaM) * rangeInv, 0.0, 1.0);
    float gx = 0.5 * ((lumaNE + lumaSE) - (lumaNW + lumaSW));
    float gy = 0.5 * ((lumaSW + lumaSE) - (lumaNW + lumaNE));
    float gradient = clamp(max(abs(gx), abs(gy)) * rangeInv, 0.0, 1.0);
    float ridge = smoothstep(0.20, 0.75, curvature) * (1.0 - smoothstep(0.20, 0.80, gradient));
    float subpix = mix(0.20 * smoothstep(0.20, 0.85, curvature), 0.62, ridge);
    vec3 fxaaCol = mix(fxaaEdge, rgbAvg4, subpix);

    return mix(fovCol, fxaaCol, 0.90 * edgeMask);
}

vec3 sampleCompareBaseline(int compareMode, int ox, int oy, vec2 srcUv, vec2 uvLo, vec2 uvHi, ivec2 subOrigin, ivec2 subSize, float r, float rOuter) {
    if (compareMode == 3) {
        if (r >= rOuter) return sampleBilinear(srcUv);
        vec3 fc = sampleCatmullRom5Rcas(srcUv, pc.sharpness, uvLo, uvHi);
        float rIn = rOuter * 0.80;
        return (r <= rIn) ? fc : mix(fc, sampleBilinear(srcUv), smoothstep(rIn, rOuter, r));
    }
    if (compareMode == 2) return sampleBilinear(srcUv);
    if (compareMode == 1) return sampleCatmullRom5Rcas(srcUv, 0.0, uvLo, uvHi);
    return sampleNearest(ox, oy, subOrigin, subSize);
}

void writeOut(vec3 col) {
    col = clamp(col, 0.0, 1.0);
    if ((pc.modeFlags & 1024) != 0) {
        // uLowResEye was sampled via UNORM view (exact sRGB values); convert to linear so SRGB ROP encodes losslessly
        vec3 lo = col * (1.0 / 12.92);
        vec3 hi = pow((col + 0.055) * (1.0 / 1.055), vec3(2.4));
        col = mix(lo, hi, greaterThan(col, vec3(0.04045)));
    }
    outColor = vec4(col, 1.0);
}

void main() {
    int ox = int(gl_FragCoord.x);
    int oy = int(gl_FragCoord.y);
    vec2 uv = gl_FragCoord.xy / vec2(float(pc.outW), float(pc.outH));

    ivec2 subOrigin = ((pc.modeFlags & 4096) != 0) ? ivec2(pc.roiOutX, pc.roiOutY) : ivec2(0, 0);
    ivec2 subSize   = ((pc.modeFlags & 4096) != 0) ? ivec2(pc.roiOutW, pc.roiOutH) : ivec2(pc.inW, pc.inH);
    vec2 invSize    = 1.0 / vec2(float(pc.inW), float(pc.inH));
    vec2 uvLo       = (vec2(subOrigin) + vec2(0.5)) * invSize;
    vec2 uvHi       = (vec2(subOrigin + subSize) - vec2(0.5)) * invSize;
    vec2 srcUv      = clamp((vec2(subOrigin) + uv * vec2(subSize)) * invSize, uvLo, uvHi);

    int  dispMode    = pc.modeFlags & 15;
    bool hudOn       = (pc.modeFlags & 16) != 0;
    int  compareMode = (pc.modeFlags >> 7) & 3;

    if (dispMode == 3) { writeOut(sampleNearest(ox, oy, subOrigin, subSize)); return; }
    if (dispMode == 4) { writeOut(sampleBilinear(srcUv)); return; }
    if (dispMode == 2) { writeOut(sampleCatmullRom5Rcas(srcUv, pc.sharpness, uvLo, uvHi)); return; }

    vec3 dEye = vec3(mix(pc.tanL, pc.tanR, uv.x), mix(pc.tanY0, pc.tanY1, uv.y), -1.0);
    vec3 dHead = vec3(
        dot(vec3(pc.r00, pc.r01, pc.r02), dEye),
        dot(vec3(pc.r10, pc.r11, pc.r12), dEye),
        dot(vec3(pc.r20, pc.r21, pc.r22), dEye)
    );
    vec2 headTan = dHead.xy / max(-dHead.z, 1e-4);
    vec2 gazeDelta = headTan - vec2(pc.gazeHeadTanX, pc.gazeHeadTanY);
    float r = length(gazeDelta);
    float rOuter = pc.roiHalfTan * 1.18;

    bool isSplit = (dispMode == 6 || dispMode == 8);
    bool useSgsr = (dispMode == 7 || dispMode == 8);
    bool eyeTracked = (pc.modeFlags & 16384) != 0;

    if (isSplit && hudOn && abs(headTan.x) <= 0.0025) {
        writeOut(hudColor(vec3(0.15, 0.95, 0.55)));
        return;
    }
    if (hudOn && rOuter > 0.0 && abs(r - rOuter) <= 0.0055) {
        writeOut(hudColor(vec3(0.15, 0.85, 1.00)));
        return;
    }
    if (hudOn && eyeTracked) {
        bool gazeRing = abs(r - 0.035) <= 0.0022;
        bool gazeTick = (abs(gazeDelta.x) <= 0.0018 && abs(gazeDelta.y) >= 0.035 && abs(gazeDelta.y) <= 0.052) ||
                        (abs(gazeDelta.y) <= 0.0018 && abs(gazeDelta.x) >= 0.035 && abs(gazeDelta.x) <= 0.052);
        if (gazeRing || gazeTick) {
            writeOut(hudColor(vec3(0.20, 1.00, 0.45)));
            return;
        }
    }
    if (isSplit && headTan.x < 0.0) {
        writeOut(sampleCompareBaseline(compareMode, ox, oy, srcUv, uvLo, uvHi, subOrigin, subSize, r, rOuter));
        return;
    }
    if (r >= rOuter) {
        writeOut(sampleBilinear(srcUv));
        return;
    }

    vec3 fovCol = useSgsr ? sampleSgsr1Edge(srcUv, pc.sharpness, uvLo, uvHi)
                          : sampleCatmullRom5Rcas(srcUv, pc.sharpness, uvLo, uvHi);
    if ((pc.modeFlags & 8192) != 0) {
        fovCol = applyFxaaEdges(fovCol, srcUv, uvLo, uvHi);
    }
    float rInner = rOuter * 0.80;
    if (r <= rInner) {
        writeOut(fovCol);
        return;
    }
    vec3 linCol = sampleBilinear(srcUv);
    writeOut(mix(fovCol, linCol, smoothstep(rInner, rOuter, r)));
}
