#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
precision highp float;
precision highp int;
// Adreno 750 Turnip zero-copy VkRenderPass 1-pass circular foveated upscaler (GMEM + UBWC).
// Supports Qualcomm SGSR v1 12-tap anisotropic edge-directed Lanczos (sgsr1 / sgsr1_split),
// 5-tap anti-ringing Catmull-Rom + zero-fetch FP16 RCAS (fgpu / fgpu_split / gpu),
// 1-tap hardware bilinear, and 1-tap nearest directly into SteamVR's compositor VkImage.

layout(set = 0, binding = 0) uniform sampler2D uLowResEye;
layout(location = 0) out vec4 outColor;

// Optional pipeline specialization constant:
//  -1 = dynamic uber-shader (default; used by OpenVR, HUD debug rings, and A/B split modes)
//   0 = dedicated 4-GPR peripheral 1-tap bilinear shader (zero foveal matrix / upscaler code)
//   1 = dedicated foveal SGSR 1 shader
//   2 = dedicated foveal Crisp Vector shader (FXAA bypassed)
//   3 = dedicated foveal Catmull-Rom + RCAS shader
layout(constant_id = 0) const int kSpecMode = -1;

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
mediump float sgsr1FastLanczos2(mediump float x) {
    mediump float wA = x - 4.0;
    mediump float wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}

mediump vec2 sgsr1WeightY(mediump float dx, mediump float dy, mediump float c, vec3 data) {
    float std = data.x;
    mediump vec2 dir = data.yz;
    mediump float edgeDis = dx * dir.y + dy * dir.x;
    mediump float cClamp = clamp(c * c * std, 0.0, 1.0);
    mediump float x = (dx * dx + dy * dy) + (edgeDis * edgeDis) * (cClamp * 0.7 - 1.0);
    mediump float w = sgsr1FastLanczos2(x);
    return vec2(w, w * c);
}

vec2 sgsr1EdgeDirection(mediump vec4 left, mediump vec4 right) {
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
    mediump vec3 baseLin = textureLod(uLowResEye, uv, 0.0).rgb;
    mediump vec3 color = toPercep(vec3(baseLin));
    vec2 imgCoord = uv * texSize + vec2(-0.5, 0.5);
    vec2 imgCoordPixel = floor(imgCoord);
    vec2 coord = imgCoordPixel * invSize;
    mediump vec2 pl = imgCoord - imgCoordPixel;
    mediump vec4 left = toPercep4(textureGather(uLowResEye, coord, 1));

    mediump float edgeVote = abs(left.z - left.y) + abs(color.g - left.y) + abs(color.g - left.z);
    if (edgeVote <= (4.0 / 255.0)) {
        return vec3(baseLin);
    }
    coord.x += invSize.x;
    mediump vec4 right = toPercep4(textureGather(uLowResEye, coord + vec2(invSize.x, 0.0), 1));
    mediump vec4 upDown;
    upDown.xy = toPercep4(textureGather(uLowResEye, coord + vec2(0.0, -invSize.y), 1)).wz;
    upDown.zw = toPercep4(textureGather(uLowResEye, coord + vec2(0.0,  invSize.y), 1)).yx;

    mediump float mean = (left.y + left.z + right.x + right.w) * 0.25;
    left -= vec4(mean);
    right -= vec4(mean);
    upDown -= vec4(mean);
    mediump float cw = color.g - mean;

    mediump float sum = abs(left.x) + abs(left.y) + abs(left.z) + abs(left.w) +
                        abs(right.x) + abs(right.y) + abs(right.z) + abs(right.w) +
                        abs(upDown.x) + abs(upDown.y) + abs(upDown.z) + abs(upDown.w);
    float sumMean = min(10.14185 / max(float(sum), 1e-5), 120.0);
    vec3 data = vec3(sumMean * sumMean, sgsr1EdgeDirection(left, right));

    mediump vec2 aWY = sgsr1WeightY(pl.x,       pl.y + 1.0, upDown.x, data);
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

    mediump float finalY = float(aWY.y) / max(float(aWY.x), 1e-5);
    mediump float maxY = max(max(left.y, left.z), max(right.x, right.w));
    mediump float minY = min(min(left.y, left.z), min(right.x, right.w));
    // Monotonic C0-continuous sharpness curve: 1.0 at sharpness=0.0, 2.0 (Qualcomm stock) at sharpness=0.45
    float baseGain = 1.0 + clamp(edgeSharpness, 0.0, 1.5) * (1.0 / 0.45);
    mediump float span = maxY - minY;
    mediump float highContrast = smoothstep(0.14, 0.42, span);
    mediump float gainBase = baseGain;
    mediump float gainCap  = min(baseGain, 1.05);
    mediump float gain = mix(gainBase, gainCap, highContrast);
    mediump float deltaY = clamp(gain * finalY, minY, maxY) - cw;
    mediump float limit = mix(23.0 / 255.0, 7.0 / 255.0, highContrast);
    deltaY = clamp(deltaY, -limit, limit);
    return fromPercep(vec3(clamp(color + vec3(deltaY), vec3(0.0), vec3(1.0))));
}

// Crisp / Vector spatial upscaler (SF_DISP_CRISP = 13 / SF_DISP_CRISP_SPLIT = 14)
// Purpose-built for geometric / cel-shaded / high-contrast font VR games (Pistol Whip, SUPERHOT VR, Beat Saber):
// - Full 3-channel RGB structure tensor (handles isoluminant neon boundaries & 1-px font stems)
// - Bilinearly blended per-vertex 5-tap envelopes + windowed anisotropic Lanczos2 (C0-continuous across texel cells)
// - Rotation-invariant 2nd-difference Laplacian ramp gate (preserves smooth spotlight/sky gradients)
// - Collinear L-infinity box steepening (zero hue shift, zero overshoot halos, FXAA bypassed)
f16vec3 crispFetch(ivec2 p, ivec2 lo, ivec2 hi) {
    return f16vec3(toPercep(texelFetch(uLowResEye, clamp(p, lo, hi), 0).rgb));
}

void crispAccVertex(f16vec3 c16, f16vec3 l16, f16vec3 r16, f16vec3 u16, f16vec3 d16, float wt,
                    inout vec3 J, inout float curvAcc, inout f16vec3 lo, inout f16vec3 hi) {
    vec3 c = vec3(c16), l = vec3(l16), r = vec3(r16), u = vec3(u16), d = vec3(d16);
    vec3 a = r - c, b = c - l, e = d - c, hp = c - u;
    float gxSq = 0.5 * (dot(a, a) + dot(b, b));
    float gySq = 0.5 * (dot(e, e) + dot(hp, hp));
    J += wt * vec3(gxSq, gySq, 0.25 * dot(a + b, e + hp));
    vec3 lapX = a - b, lapY = e - hp;
    float lapE = 0.25 * (dot(lapX, lapX) + dot(lapY, lapY));
    curvAcc += wt * (lapE / (gxSq + gySq + 1e-5));
    float16_t w16 = float16_t(wt);
    lo += w16 * min(c16, min(min(l16, r16), min(u16, d16)));
    hi += w16 * max(c16, max(max(l16, r16), max(u16, d16)));
}

void crispAddTap(f16vec3 c16, vec2 d, vec3 m, inout vec4 s) {
    vec2 d2 = d * d;
    float r = min(m.x * (d2.x + d2.y) + m.y * (d2.x - d2.y) + m.z * 2.0 * d.x * d.y, 4.0);
    float q = r - 4.0;
    vec2 b = clamp(1.0 - d2, 0.0, 1.0);
    vec2 e = clamp(2.0 - abs(d), 0.0, 1.0);
    float w = (r - 1.0) * q * q * q * (1.0 / 64.0) * (b.x + b.y - b.x * b.y) * e.x * e.y;
    s += vec4(vec3(c16) * w, w);
}

vec3 sampleCrispVector(vec2 uv, float sharpness, ivec2 subOrigin, ivec2 subSize) {
    if (subSize.x < 4 || subSize.y < 4) {
        return sampleBilinear(uv);
    }
    vec2 pos = uv * vec2(float(pc.inW), float(pc.inH)) - 0.5;
    vec2 fl = floor(pos);
    vec2 f = pos - fl;
    ivec2 p = ivec2(fl);
    ivec2 loIdx = subOrigin;
    ivec2 hiIdx = subOrigin + subSize - ivec2(1);

    f16vec3 c00 = crispFetch(p,                loIdx, hiIdx);
    f16vec3 c10 = crispFetch(p + ivec2(1, 0),  loIdx, hiIdx);
    f16vec3 c01 = crispFetch(p + ivec2(0, 1),  loIdx, hiIdx);
    f16vec3 c11 = crispFetch(p + ivec2(1, 1),  loIdx, hiIdx);

    vec4 W = vec4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y),
                  (1.0 - f.x) * f.y,         f.x * f.y);
    vec3 bil = W.x * vec3(c00) + W.y * vec3(c10) + W.z * vec3(c01) + W.w * vec3(c11);

    vec3 e0 = vec3(c00) - bil, e1 = vec3(c10) - bil, e2 = vec3(c01) - bil, e3 = vec3(c11) - bil;
    float varSq = dot(W, vec4(dot(e0, e0), dot(e1, e1), dot(e2, e2), dot(e3, e3)));
    const float kMinVarSq = (3.5 / 255.0) * (3.5 / 255.0);
    if (varSq <= kMinVarSq) {
        return fromPercep(bil);
    }
    float sdFade = smoothstep(3.5 / 255.0, 14.0 / 255.0, sqrt(varSq));

    f16vec3 u0 = crispFetch(p + ivec2( 0, -1), loIdx, hiIdx);
    f16vec3 u1 = crispFetch(p + ivec2( 1, -1), loIdx, hiIdx);
    f16vec3 d0 = crispFetch(p + ivec2( 0,  2), loIdx, hiIdx);
    f16vec3 d1 = crispFetch(p + ivec2( 1,  2), loIdx, hiIdx);
    f16vec3 l0 = crispFetch(p + ivec2(-1,  0), loIdx, hiIdx);
    f16vec3 l1 = crispFetch(p + ivec2(-1,  1), loIdx, hiIdx);
    f16vec3 r0 = crispFetch(p + ivec2( 2,  0), loIdx, hiIdx);
    f16vec3 r1 = crispFetch(p + ivec2( 2,  1), loIdx, hiIdx);

    vec3 J = vec3(0.0);
    f16vec3 lo = f16vec3(0.0), hi = f16vec3(0.0);
    float curvAcc = 0.0;
    crispAccVertex(c00, l0,  c10, u0,  c01, W.x, J, curvAcc, lo, hi);
    crispAccVertex(c10, c00, r0,  u1,  c11, W.y, J, curvAcc, lo, hi);
    crispAccVertex(c01, l1,  c11, c00, d0,  W.z, J, curvAcc, lo, hi);
    crispAccVertex(c11, c01, r1,  c10, d1,  W.w, J, curvAcc, lo, hi);

    float edgeGate = smoothstep(0.06, 0.28, curvAcc);
    if (edgeGate <= 0.0) {
        return fromPercep(bil);
    }

    vec2 g = vec2(J.x - J.y, 2.0 * J.z) / (J.x + J.y + 1e-5);
    float coh = length(g);
    float ax = abs(g.x);
    float lt = 1.0 - 0.75 * coh;
    float ln = 1.0 + coh * (coh - ax) / (coh + ax + 1e-3);
    vec3 m = vec3(0.5 * (ln + lt), 0.5 * (ln - lt) * (g / max(coh, 1e-3)));

    vec4 s = vec4(0.0);
    crispAddTap(c00,               - f, m, s); crispAddTap(c10, vec2( 1.0,  0.0) - f, m, s);
    crispAddTap(c01, vec2( 0.0,  1.0) - f, m, s); crispAddTap(c11, vec2( 1.0,  1.0) - f, m, s);
    crispAddTap(u0,  vec2( 0.0, -1.0) - f, m, s); crispAddTap(u1,  vec2( 1.0, -1.0) - f, m, s);
    crispAddTap(d0,  vec2( 0.0,  2.0) - f, m, s); crispAddTap(d1,  vec2( 1.0,  2.0) - f, m, s);
    crispAddTap(l0,  vec2(-1.0,  0.0) - f, m, s); crispAddTap(l1,  vec2(-1.0,  1.0) - f, m, s);
    crispAddTap(r0,  vec2( 2.0,  0.0) - f, m, s); crispAddTap(r1,  vec2( 2.0,  1.0) - f, m, s);
    vec3 v = s.rgb / max(s.w, 1e-4);

    float sh = clamp(sharpness, 0.0, 1.5);
    float k = 1.0 + edgeGate * min(0.30 + sh * 1.25, 1.55);
    vec3 lo3 = vec3(lo), hi3 = vec3(hi);
    vec3 mid = 0.5 * (lo3 + hi3);
    vec3 dv = v - mid;
    vec3 halfSpan = 0.5 * (hi3 - lo3);
    vec3 safeHalf = mix(vec3(1.0), halfSpan, greaterThan(halfSpan, vec3(1e-4)));
    vec3 normDv = mix(vec3(0.0), abs(dv) / safeHalf, greaterThan(halfSpan, vec3(1e-4)));
    float a = max(normDv.r, max(normDv.g, normDv.b));
    v = mid + dv * (k / ((1.0 + (k - 1.0) * min(a, 1.0)) * max(a, 1.0)));
    v = mix(bil, v, sdFade * edgeGate);
    return fromPercep(clamp(v, 0.0, 1.0));
}

// Fast 1-pass FXAA 3.11 Console/Mobile directional + ridge-aware sub-pixel anti-aliasing on low-res eye input:
// - Snaps neighborhood luma probes to exact input texel centers (preventing 8:13 upscaling phase shimmer)
// - Uses curvature vs net-gradient ridge detection to soften 1-px bold $alphatest bars without blurring wall textures
vec3 applyFxaaEdges(vec3 fovColIn, vec2 uv, vec2 uvLo, vec2 uvHi) {
    mediump vec3 fovCol = fovColIn;
    vec2 texSize = vec2(float(pc.inW), float(pc.inH));
    vec2 invSize = 1.0 / texSize;
    vec2 tc = clamp((floor(uv * texSize) + vec2(0.5)) * invSize, uvLo, uvHi);
    vec2 h = 0.5 * invSize;
    mediump vec3 rgbM  = textureLod(uLowResEye, tc, 0.0).rgb;
    mediump vec3 rgbNW = textureLod(uLowResEye, clamp(tc + vec2(-h.x, -h.y), uvLo, uvHi), 0.0).rgb;
    mediump vec3 rgbNE = textureLod(uLowResEye, clamp(tc + vec2( h.x, -h.y), uvLo, uvHi), 0.0).rgb;
    mediump vec3 rgbSW = textureLod(uLowResEye, clamp(tc + vec2(-h.x,  h.y), uvLo, uvHi), 0.0).rgb;
    mediump vec3 rgbSE = textureLod(uLowResEye, clamp(tc + vec2( h.x,  h.y), uvLo, uvHi), 0.0).rgb;

    mediump float lumaM  = toPercep(vec3(rgbM)).g;
    mediump float lumaNW = toPercep(vec3(rgbNW)).g;
    mediump float lumaNE = toPercep(vec3(rgbNE)).g;
    mediump float lumaSW = toPercep(vec3(rgbSW)).g;
    mediump float lumaSE = toPercep(vec3(rgbSE)).g;

    mediump float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    mediump float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));
    mediump float range = lumaMax - lumaMin;
    mediump float edgeMask = smoothstep(0.08, 0.24, range);
    if (edgeMask <= 0.001) {
        return vec3(fovCol);
    }

    vec2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));
    float dirReduce = max(float(lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * 0.125), 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, vec2(-6.0), vec2(6.0)) * invSize;

    mediump vec3 rgbA = 0.5 * (
        textureLod(uLowResEye, clamp(uv + dir * (1.0 / 3.0 - 0.5), uvLo, uvHi), 0.0).rgb +
        textureLod(uLowResEye, clamp(uv + dir * (2.0 / 3.0 - 0.5), uvLo, uvHi), 0.0).rgb);
    mediump vec3 rgbB = rgbA * 0.5 + 0.25 * (
        textureLod(uLowResEye, clamp(uv - dir * 0.5, uvLo, uvHi), 0.0).rgb +
        textureLod(uLowResEye, clamp(uv + dir * 0.5, uvLo, uvHi), 0.0).rgb);

    mediump float lumaB = toPercep(vec3(rgbB)).g;
    mediump vec3 fxaaEdge = (lumaB < lumaMin || lumaB > lumaMax) ? rgbA : rgbB;

    // Ridge-aware thin-bar detector: isolated 1-px bars have high symmetric curvature and cancelling net gradient
    float rangeInv = 1.0 / max(float(range), 1e-4);
    mediump vec3 rgbAvg4 = 0.25 * (rgbNW + rgbNE + rgbSW + rgbSE);
    mediump float avg4 = 0.25 * (lumaNW + lumaNE + lumaSW + lumaSE);
    mediump float curvature = clamp(abs(float(avg4 - lumaM)) * rangeInv, 0.0, 1.0);
    mediump float gx = 0.5 * ((lumaNE + lumaSE) - (lumaNW + lumaSW));
    mediump float gy = 0.5 * ((lumaSW + lumaSE) - (lumaNW + lumaNE));
    mediump float gradient = clamp(max(abs(float(gx)), abs(float(gy))) * rangeInv, 0.0, 1.0);
    mediump float ridge = smoothstep(0.20, 0.75, curvature) * (1.0 - smoothstep(0.20, 0.80, gradient));
    mediump float subpix = mix(0.20 * smoothstep(0.20, 0.85, curvature), 0.62, ridge);
    mediump vec3 fxaaCol = mix(fxaaEdge, rgbAvg4, subpix);

    return vec3(mix(fovCol, fxaaCol, 0.90 * edgeMask));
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
    vec2 dstOff = vec2(float(pc.featherPx & 0xFFFF), float((pc.featherPx >> 16) & 0xFFFF));
    vec2 fragLocal = gl_FragCoord.xy - dstOff;
    int ox = int(fragLocal.x);
    int oy = int(fragLocal.y);
    vec2 uv = fragLocal / vec2(float(pc.outW), float(pc.outH));

    ivec2 subOrigin = ((pc.modeFlags & 4096) != 0) ? ivec2(pc.roiOutX, pc.roiOutY) : ivec2(0, 0);
    ivec2 subSize   = ((pc.modeFlags & 4096) != 0) ? ivec2(pc.roiOutW, pc.roiOutH) : ivec2(pc.inW, pc.inH);
    vec2 invSize    = 1.0 / vec2(float(pc.inW), float(pc.inH));
    vec2 uvLo       = (vec2(subOrigin) + vec2(0.5)) * invSize;
    vec2 uvHi       = (vec2(subOrigin + subSize) - vec2(0.5)) * invSize;
    vec2 srcUv      = clamp((vec2(subOrigin) + uv * vec2(subSize)) * invSize, uvLo, uvHi);

    // Specialized 4-GPR peripheral bilinear pipeline (zero 3D matrix / upscaler register pressure!)
    if (kSpecMode == 0) {
        writeOut(sampleBilinear(srcUv));
        return;
    }

    int  dispMode    = pc.modeFlags & 15;
    bool hudOn       = (pc.modeFlags & 16) != 0;
    int  compareMode = (pc.modeFlags >> 7) & 3;

    if (kSpecMode < 0) {
        if (dispMode == 3) { writeOut(sampleNearest(ox, oy, subOrigin, subSize)); return; }
        if (dispMode == 4) { writeOut(sampleBilinear(srcUv)); return; }
        if (dispMode == 2) { writeOut(sampleCatmullRom5Rcas(srcUv, pc.sharpness, uvLo, uvHi)); return; }
    }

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

    if (kSpecMode > 0) {
        if (r >= rOuter) {
            writeOut(sampleBilinear(srcUv));
            return;
        }
        vec3 specCol;
        if (kSpecMode == 2) {
            specCol = sampleCrispVector(srcUv, pc.sharpness, subOrigin, subSize);
        } else if (kSpecMode == 1) {
            specCol = sampleSgsr1Edge(srcUv, pc.sharpness, uvLo, uvHi);
            if ((pc.modeFlags & 8192) != 0) {
                specCol = applyFxaaEdges(specCol, srcUv, uvLo, uvHi);
            }
        } else {
            specCol = sampleCatmullRom5Rcas(srcUv, pc.sharpness, uvLo, uvHi);
            if ((pc.modeFlags & 8192) != 0) {
                specCol = applyFxaaEdges(specCol, srcUv, uvLo, uvHi);
            }
        }
        float rIn = rOuter * 0.80;
        if (r <= rIn) {
            writeOut(specCol);
            return;
        }
        writeOut(mix(specCol, sampleBilinear(srcUv), smoothstep(rIn, rOuter, r)));
        return;
    }

    bool isSplit  = (dispMode == 6 || dispMode == 8 || dispMode == 14);
    bool useCrisp = (dispMode == 13 || dispMode == 14);
    bool useSgsr  = (dispMode == 7 || dispMode == 8);

    if (isSplit && hudOn && abs(headTan.x) <= 0.0025) {
        writeOut(hudColor(vec3(0.15, 0.95, 0.55)));
        return;
    }
    if (hudOn && rOuter > 0.0 && abs(r - rOuter) <= 0.0055) {
        writeOut(hudColor(vec3(0.15, 0.85, 1.00)));
        return;
    }
    if (isSplit && headTan.x < 0.0) {
        writeOut(sampleCompareBaseline(compareMode, ox, oy, srcUv, uvLo, uvHi, subOrigin, subSize, r, rOuter));
        return;
    }
    if (r >= rOuter) {
        writeOut(sampleBilinear(srcUv));
        return;
    }

    vec3 fovCol = useCrisp ? sampleCrispVector(srcUv, pc.sharpness, subOrigin, subSize)
                : useSgsr  ? sampleSgsr1Edge(srcUv, pc.sharpness, uvLo, uvHi)
                           : sampleCatmullRom5Rcas(srcUv, pc.sharpness, uvLo, uvHi);
    if (!useCrisp && (pc.modeFlags & 8192) != 0) {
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
