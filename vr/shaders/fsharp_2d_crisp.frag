#version 450
precision highp float;
precision highp int;
// Steam Frame Theater 2D Overlay Foveated Crisp RGB Vector Reconstruction (fsharp_2d_crisp.frag)
// Drop-in ABI-identical replacement for SteamVR vrcompositor's 4 DrawOverlays foveal shaders:
//   - fsharp_2d_ps.spv                  (kApplyGamma = 0, kDrawRegion = 0)
//   - fsharp_2d_gamma_ps.spv            (kApplyGamma = 1, kDrawRegion = 0)
//   - fsharp_2d_drawregion_ps.spv       (kApplyGamma = 0, kDrawRegion = 1)
//   - fsharp_2d_drawregion_gamma_ps.spv (kApplyGamma = 1, kDrawRegion = 1)

layout(constant_id = 1) const int   kEnableHud  = 0;
layout(constant_id = 2) const float kSharpMult  = 1.0;
layout(constant_id = 3) const int   kApplyGamma = 0;
layout(constant_id = 4) const int   kDrawRegion = 0;

layout(location = 0) in  vec2 inUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 9)  uniform texture2D uOverlayTex;
layout(set = 0, binding = 25) uniform sampler   uLinearSampler;

layout(set = 0, binding = 5, std140) uniform Fsharp2dBlock {
    vec4  viewportInfo;   // +0:  xy = invTexSize (1/W, 1/H), zw = texSize (W, H)
    float edgeSharpness;  // +16: Valve scalar sharpness (~1.0..2.0)
    float centerX;        // +20: eye-tracked fovea center X in gl_FragCoord pixels
    float centerY;        // +24: eye-tracked fovea center Y in gl_FragCoord pixels
    float radius;         // +28: eye-tracked fovea radius in gl_FragCoord pixels
} fb;

layout(set = 0, binding = 4, std140) uniform OverlayBlock {
    vec4 pad0[24];              // +0..+383 (384 bytes)
    vec4 colorScale;            // +384: RGBA tint & opacity
    vec4 pad1[7];               // +400..+511 (112 bytes)
    uint ignoreAlpha;           // +512: 0 = discard when baseSample.a < 1.0
    uint premultiplyAlpha;      // +516: != 0 = multiply outColor.rgb by final alpha
    uint pad520;                // +520
    uint pad524;                // +524
    uint pad528;                // +528
    uint discardOutsideUnitUv;  // +532: drawregion out-of-[0,1]^2 behavior
} cb;

vec3 srgbToLinear3(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    vec3 lo = c * (1.0 / 12.92);
    vec3 hi = pow((c + 0.055) * (1.0 / 1.055), vec3(2.4));
    return mix(hi, lo, lessThanEqual(c, vec3(0.04045)));
}

mediump vec3 toPercep(mediump vec3 c) {
    return (kApplyGamma != 0) ? clamp(c, vec3(0.0), vec3(1.0)) : sqrt(max(c, vec3(0.0)));
}

vec3 percepToLinear(mediump vec3 p) {
    vec3 pf = clamp(vec3(p), 0.0, 1.0);
    return (kApplyGamma != 0) ? srgbToLinear3(pf) : (pf * pf);
}

mediump vec4 sampleRaw(vec2 uv) {
    return textureLod(sampler2D(uOverlayTex, uLinearSampler), uv, 0.0);
}

mediump vec3 fetchOverlayPercep(ivec2 p, ivec2 lo, ivec2 hi) {
    ivec2 c = clamp(p, lo, hi);
    return toPercep(texelFetch(sampler2D(uOverlayTex, uLinearSampler), c, 0).rgb);
}

void crispAccVertex(mediump vec3 c, mediump vec3 l, mediump vec3 r, mediump vec3 u, mediump vec3 d, mediump float wt,
                    inout vec3 J, inout float curvAcc, inout mediump vec3 lo, inout mediump vec3 hi) {
    vec3 a = vec3(r - c), b = vec3(c - l), e = vec3(d - c), hp = vec3(c - u);
    float gxSq = 0.5 * (dot(a, a) + dot(b, b));
    float gySq = 0.5 * (dot(e, e) + dot(hp, hp));
    float wf = float(wt);
    J += wf * vec3(gxSq, gySq, 0.25 * dot(a + b, e + hp));
    vec3 lapX = a - b, lapY = e - hp;
    float lapE = 0.25 * (dot(lapX, lapX) + dot(lapY, lapY));
    curvAcc += wf * (lapE / (gxSq + gySq + 1e-5));
    lo += wt * min(c, min(min(l, r), min(u, d)));
    hi += wt * max(c, max(max(l, r), max(u, d)));
}

void crispAddTap(mediump vec3 c, mediump vec2 d, mediump vec3 m, inout mediump vec4 s) {
    mediump vec2 d2 = d * d;
    mediump float r = min(m.x * (d2.x + d2.y) + m.y * (d2.x - d2.y) + m.z * 2.0 * d.x * d.y, 4.0);
    mediump float q = r - 4.0;
    mediump vec2 b = clamp(1.0 - d2, 0.0, 1.0);
    mediump vec2 e = clamp(2.0 - abs(d), 0.0, 1.0);
    mediump float w = (r - 1.0) * q * q * q * (1.0 / 64.0) * (b.x + b.y - b.x * b.y) * e.x * e.y;
    s += vec4(c * w, w);
}

void main() {
    vec2 texSize = max(fb.viewportInfo.zw, vec2(4.0));

    // Uniform-control-flow UV derivatives BEFORE any discard/return:
    // Taper high-frequency vector steepening when minifying so shrunken/distant TVs use Draw 1's mip base.
    vec2 dxTex = dFdx(inUv * texSize);
    vec2 dyTex = dFdy(inUv * texSize);
    float maxFootprint = max(length(dxTex), length(dyTex));
    float magWeight = 1.0 - smoothstep(1.05, 1.45, maxFootprint);
    if (fb.viewportInfo.z < 640.0 || fb.viewportInfo.w < 360.0) {
        magWeight = 0.0;
    }

    float uboAnchor = clamp(fb.edgeSharpness, 0.0, 2.0) * 1e-7 +
                      clamp(float(cb.discardOutsideUnitUv), 0.0, 1.0) * 1e-7;

    float distPx = distance(gl_FragCoord.xy, vec2(fb.centerX, fb.centerY));
    float foveaAlpha = smoothstep(fb.radius, fb.radius * 0.9, distPx);

    mediump vec4 baseRaw = sampleRaw(inUv);
    if (cb.ignoreAlpha == 0u && baseRaw.a < 1.0) {
        discard;
    }

    bool outOfUnitUv = (inUv.x < 0.0 || inUv.y < 0.0 || inUv.x > 1.0 || inUv.y > 1.0);
    if (kDrawRegion != 0 && outOfUnitUv) {
        if (cb.discardOutsideUnitUv != 0u) {
            discard;
        }
        outColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    if (kEnableHud != 0 && foveaAlpha >= 0.08 && foveaAlpha <= 0.18 &&
        fb.viewportInfo.z >= 640.0 && fb.viewportInfo.w >= 360.0) {
        vec4 hudCol = vec4(vec3(0.12, 0.95, 0.88), 1.0) * cb.colorScale;
        hudCol.a *= foveaAlpha;
        if (cb.premultiplyAlpha != 0u) hudCol.rgb *= hudCol.a;
        outColor = hudCol;
        return;
    }

    mediump float activeBlend = magWeight * smoothstep(0.01, 0.08, foveaAlpha);
    mediump vec3 finalPercep = toPercep(baseRaw.rgb);

    if (activeBlend > 0.001) {
        ivec2 iSize = ivec2(texSize + vec2(0.5));
        ivec2 loIdx = ivec2(0);
        ivec2 hiIdx = max(iSize - ivec2(1), ivec2(0));

        vec2 pos = clamp(inUv, vec2(0.0), vec2(1.0)) * texSize - 0.5;
        vec2 fl = floor(pos);
        mediump vec2 f = pos - fl;
        ivec2 p = ivec2(fl);

        mediump vec3 c00 = fetchOverlayPercep(p,               loIdx, hiIdx);
        mediump vec3 c10 = fetchOverlayPercep(p + ivec2(1, 0), loIdx, hiIdx);
        mediump vec3 c01 = fetchOverlayPercep(p + ivec2(0, 1), loIdx, hiIdx);
        mediump vec3 c11 = fetchOverlayPercep(p + ivec2(1, 1), loIdx, hiIdx);

        mediump vec4 W = vec4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y),
                              (1.0 - f.x) * f.y,         f.x * f.y);
        mediump vec3 bil = W.x * c00 + W.y * c10 + W.z * c01 + W.w * c11;

        vec3 e0 = vec3(c00 - bil), e1 = vec3(c10 - bil), e2 = vec3(c01 - bil), e3 = vec3(c11 - bil);
        float varSq = dot(vec4(W), vec4(dot(e0, e0), dot(e1, e1), dot(e2, e2), dot(e3, e3)));
        const float kMinVarSq = (3.5 / 255.0) * (3.5 / 255.0);
        if (varSq > kMinVarSq) {
            mediump float sdFade = smoothstep(3.5 / 255.0, 14.0 / 255.0, sqrt(varSq));

            mediump vec3 u0 = fetchOverlayPercep(p + ivec2( 0, -1), loIdx, hiIdx);
            mediump vec3 u1 = fetchOverlayPercep(p + ivec2( 1, -1), loIdx, hiIdx);
            mediump vec3 d0 = fetchOverlayPercep(p + ivec2( 0,  2), loIdx, hiIdx);
            mediump vec3 d1 = fetchOverlayPercep(p + ivec2( 1,  2), loIdx, hiIdx);
            mediump vec3 l0 = fetchOverlayPercep(p + ivec2(-1,  0), loIdx, hiIdx);
            mediump vec3 l1 = fetchOverlayPercep(p + ivec2(-1,  1), loIdx, hiIdx);
            mediump vec3 r0 = fetchOverlayPercep(p + ivec2( 2,  0), loIdx, hiIdx);
            mediump vec3 r1 = fetchOverlayPercep(p + ivec2( 2,  1), loIdx, hiIdx);

            vec3 J = vec3(0.0);
            mediump vec3 lo = vec3(0.0), hi = vec3(0.0);
            float curvAcc = 0.0;
            crispAccVertex(c00, l0,  c10, u0,  c01, W.x, J, curvAcc, lo, hi);
            crispAccVertex(c10, c00, r0,  u1,  c11, W.y, J, curvAcc, lo, hi);
            crispAccVertex(c01, l1,  c11, c00, d0,  W.z, J, curvAcc, lo, hi);
            crispAccVertex(c11, c01, r1,  c10, d1,  W.w, J, curvAcc, lo, hi);

            mediump float edgeGate = smoothstep(0.06, 0.28, curvAcc);
            if (edgeGate > 0.0) {
                vec2 g = vec2(J.x - J.y, 2.0 * J.z) / (J.x + J.y + 1e-5);
                float coh = length(g);
                float ax = abs(g.x);
                float lt = 1.0 - 0.75 * coh;
                float ln = 1.0 + coh * (coh - ax) / (coh + ax + 1e-3);
                mediump vec3 m = vec3(0.5 * (ln + lt), 0.5 * (ln - lt) * (g / max(coh, 1e-3)));

                mediump vec4 s = vec4(0.0);
                crispAddTap(c00,             - f, m, s); crispAddTap(c10, vec2( 1.0,  0.0) - f, m, s);
                crispAddTap(c01, vec2( 0.0,  1.0) - f, m, s); crispAddTap(c11, vec2( 1.0,  1.0) - f, m, s);
                crispAddTap(u0,  vec2( 0.0, -1.0) - f, m, s); crispAddTap(u1,  vec2( 1.0, -1.0) - f, m, s);
                crispAddTap(d0,  vec2( 0.0,  2.0) - f, m, s); crispAddTap(d1,  vec2( 1.0,  2.0) - f, m, s);
                crispAddTap(l0,  vec2(-1.0,  0.0) - f, m, s); crispAddTap(l1,  vec2(-1.0,  1.0) - f, m, s);
                crispAddTap(r0,  vec2( 2.0,  0.0) - f, m, s); crispAddTap(r1,  vec2( 2.0,  1.0) - f, m, s);
                mediump vec3 v = vec3(s.rgb) / max(float(s.w), 1e-4);

                float k = 1.0 + float(edgeGate) * clamp(1.10 * kSharpMult + uboAnchor, 0.30, 1.55);
                mediump vec3 mid = 0.5 * (lo + hi);
                mediump vec3 dv = v - mid;
                vec3 halfSpan = 0.5 * vec3(hi - lo);
                vec3 safeHalf = mix(vec3(1.0), halfSpan, greaterThan(halfSpan, vec3(1e-4)));
                vec3 normDv = mix(vec3(0.0), abs(vec3(dv)) / safeHalf, greaterThan(halfSpan, vec3(1e-4)));
                float a = max(normDv.r, max(normDv.g, normDv.b));
                mediump float gain = k / ((1.0 + (k - 1.0) * min(a, 1.0)) * max(a, 1.0));
                v = mid + dv * gain;

                finalPercep = mix(bil, v, sdFade * edgeGate * activeBlend);
            }
        }
    }

    vec3 linRgb = percepToLinear(finalPercep) + vec3(uboAnchor);
    vec4 res = vec4(linRgb, 1.0) * cb.colorScale;
    res.a *= foveaAlpha;
    if (cb.premultiplyAlpha != 0u) {
        res.rgb *= res.a;
    }
    outColor = res;
}
