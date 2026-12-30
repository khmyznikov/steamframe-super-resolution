#version 450
precision highp float;
precision highp int;
// Steam Frame Compositor-Fused Crisp Vector Reconstruction (fsharp_vr_crisp.frag)
// Drop-in ABI-identical replacement for SteamVR vrcompositor's fsharp_vr_ps.spv (DrawSceneFoveated):
//   - Entry point: main (bound via VkPipelineShaderStageCreateInfo::pName = "main")
//   - Inputs:  location 0 (noperspective vec2 inUv), location 1 (noperspective float inAlpha), location 2 (flat uint inTexIndex)
//   - Output:  location 0 (vec4 outColor = vec4(linearRgb * colorScale.rgb, inAlpha))
//   - Set 0:   binding 4 (CompositorBlock, colorScale @ +192), binding 5 (FsharpBlock, viewportInfo @ +80, edgeSharpness @ +96),
//              binding 9 (texture2D uSceneTex[3]), binding 25 (sampler uLinearSampler)
//   - Uses pure Vulkan 1.0 OpCapability Shader (zero device feature extensions required by vrcompositor)
//   - Fovea-gated via DrawSceneFoveated's inAlpha (> 0.02) + pre-sqrt variance early-exit so compositor GPU stays sub-millisecond!

layout(constant_id = 1) const int   kEnableHud = 0;
layout(constant_id = 2) const float kSharpMult = 1.0;

layout(location = 0) noperspective in vec2  inUv;
layout(location = 1) noperspective in float inAlpha;
layout(location = 2) flat          in uint  inTexIndex;

layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 9)  uniform texture2D uSceneTex[3];
layout(set = 0, binding = 25) uniform sampler   uLinearSampler;

layout(set = 0, binding = 5, std140) uniform FsharpBlock {
    layout(row_major) mat4 m0;
    vec4  v1;
    vec4  viewportInfo;   // xy = invTexSize (1/W, 1/H), zw = texSize (W, H)
    float edgeSharpness;  // Keep +96 live so Turnip UBO push layout matches vrcompositor's descriptor!
} fb;

layout(set = 0, binding = 4, std140) uniform CompositorBlock {
    layout(row_major) mat4 cMat0;
    layout(row_major) mat4 cMat1;
    vec4 cV2;
    vec4 cV3;
    vec4 cV4;
    vec4 cV5;
    vec4 colorScale;      // offset 192: linear RGB compositor brightness/fade tint
} cb;

mediump vec3 toPercep(mediump vec3 c) {
    return sqrt(max(c, vec3(0.0)));
}

mediump vec3 fromPercep(mediump vec3 c) {
    c = clamp(c, vec3(0.0), vec3(1.0));
    return c * c;
}

mediump vec3 sampleSceneLin(vec2 uv) {
    if (inTexIndex == 0u) return textureLod(sampler2D(uSceneTex[0], uLinearSampler), uv, 0.0).rgb;
    if (inTexIndex == 1u) return textureLod(sampler2D(uSceneTex[1], uLinearSampler), uv, 0.0).rgb;
    return textureLod(sampler2D(uSceneTex[2], uLinearSampler), uv, 0.0).rgb;
}

mediump vec3 fetchScenePercep(ivec2 p, ivec2 lo, ivec2 hi) {
    ivec2 c = clamp(p, lo, hi);
    mediump vec3 lin;
    if (inTexIndex == 0u)      lin = texelFetch(sampler2D(uSceneTex[0], uLinearSampler), c, 0).rgb;
    else if (inTexIndex == 1u) lin = texelFetch(sampler2D(uSceneTex[1], uLinearSampler), c, 0).rgb;
    else                       lin = texelFetch(sampler2D(uSceneTex[2], uLinearSampler), c, 0).rgb;
    return toPercep(lin);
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
    if (kEnableHud != 0 && inAlpha >= 0.06 && inAlpha <= 0.14) {
        outColor = vec4(vec3(0.12, 0.95, 0.88) * cb.colorScale.rgb, 1.0);
        return;
    }

    // Keep fb.edgeSharpness (+96) live in FsharpBlock so Turnip UBO push layout matches vrcompositor,
    // without letting SteamVR's internal hwSharpening scalar dilute our HUD sharpness tier!
    float uboAnchor = clamp(fb.edgeSharpness, 0.0, 2.0) * 1e-4;

    // Strictly bound Crisp work to DrawSceneFoveated's eye-tracked foveal mesh (inAlpha > 0.02)!
    if (inAlpha <= 0.02) {
        outColor = vec4(vec3(sampleSceneLin(inUv)) * cb.colorScale.rgb, inAlpha);
        return;
    }

    vec2 texSize = max(fb.viewportInfo.zw, vec2(4.0));
    ivec2 iSize = ivec2(texSize + vec2(0.5));
    ivec2 loIdx = ivec2(0);
    ivec2 hiIdx = max(iSize - ivec2(1), ivec2(0));
    // Guard side-by-side 2WxH stereo-atlas seam (OpenVR passthru)
    if (texSize.x >= 1.8 * texSize.y) {
        int halfW = iSize.x >> 1;
        if (inUv.x >= 0.5) loIdx.x = halfW;
        else               hiIdx.x = max(halfW - 1, 0);
    }

    vec2 pos = inUv * texSize - 0.5;
    vec2 fl = floor(pos);
    mediump vec2 f = pos - fl;
    ivec2 p = ivec2(fl);

    mediump vec3 c00 = fetchScenePercep(p,               loIdx, hiIdx);
    mediump vec3 c10 = fetchScenePercep(p + ivec2(1, 0), loIdx, hiIdx);
    mediump vec3 c01 = fetchScenePercep(p + ivec2(0, 1), loIdx, hiIdx);
    mediump vec3 c11 = fetchScenePercep(p + ivec2(1, 1), loIdx, hiIdx);

    mediump vec4 W = vec4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y),
                          (1.0 - f.x) * f.y,         f.x * f.y);
    mediump vec3 bil = W.x * c00 + W.y * c10 + W.z * c01 + W.w * c11;

    vec3 e0 = vec3(c00 - bil), e1 = vec3(c10 - bil), e2 = vec3(c01 - bil), e3 = vec3(c11 - bil);
    float varSq = dot(vec4(W), vec4(dot(e0, e0), dot(e1, e1), dot(e2, e2), dot(e3, e3)));
    const float kMinVarSq = (3.5 / 255.0) * (3.5 / 255.0);
    if (varSq <= kMinVarSq) {
        outColor = vec4(vec3(fromPercep(bil)) * cb.colorScale.rgb, inAlpha);
        return;
    }
    mediump float sdFade = smoothstep(3.5 / 255.0, 14.0 / 255.0, sqrt(varSq));

    mediump vec3 u0 = fetchScenePercep(p + ivec2( 0, -1), loIdx, hiIdx);
    mediump vec3 u1 = fetchScenePercep(p + ivec2( 1, -1), loIdx, hiIdx);
    mediump vec3 d0 = fetchScenePercep(p + ivec2( 0,  2), loIdx, hiIdx);
    mediump vec3 d1 = fetchScenePercep(p + ivec2( 1,  2), loIdx, hiIdx);
    mediump vec3 l0 = fetchScenePercep(p + ivec2(-1,  0), loIdx, hiIdx);
    mediump vec3 l1 = fetchScenePercep(p + ivec2(-1,  1), loIdx, hiIdx);
    mediump vec3 r0 = fetchScenePercep(p + ivec2( 2,  0), loIdx, hiIdx);
    mediump vec3 r1 = fetchScenePercep(p + ivec2( 2,  1), loIdx, hiIdx);

    vec3 J = vec3(0.0);
    mediump vec3 lo = vec3(0.0), hi = vec3(0.0);
    float curvAcc = 0.0;
    crispAccVertex(c00, l0,  c10, u0,  c01, W.x, J, curvAcc, lo, hi);
    crispAccVertex(c10, c00, r0,  u1,  c11, W.y, J, curvAcc, lo, hi);
    crispAccVertex(c01, l1,  c11, c00, d0,  W.z, J, curvAcc, lo, hi);
    crispAccVertex(c11, c01, r1,  c10, d1,  W.w, J, curvAcc, lo, hi);

    mediump float edgeGate = smoothstep(0.06, 0.28, curvAcc);
    if (edgeGate <= 0.0) {
        outColor = vec4(vec3(fromPercep(bil)) * cb.colorScale.rgb, inAlpha);
        return;
    }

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

    // Match In-Layer Crisp's steepening curve across Low/Med/High kSharpMult = {0.65, 1.00, 1.40}
    // (tier 0 -> k=1.72, tier 1 -> k=2.10, tier 2 -> k=2.54 vs In-Layer Crisp's 2.55).
    float k = 1.0 + float(edgeGate) * clamp(1.10 * kSharpMult + uboAnchor, 0.30, 1.55);
    mediump vec3 mid = 0.5 * (lo + hi);
    mediump vec3 dv = v - mid;
    vec3 halfSpan = 0.5 * vec3(hi - lo);
    vec3 safeHalf = mix(vec3(1.0), halfSpan, greaterThan(halfSpan, vec3(1e-4)));
    vec3 normDv = mix(vec3(0.0), abs(vec3(dv)) / safeHalf, greaterThan(halfSpan, vec3(1e-4)));
    float a = max(normDv.r, max(normDv.g, normDv.b));
    mediump float gain = k / ((1.0 + (k - 1.0) * min(a, 1.0)) * max(a, 1.0));
    v = mid + dv * gain;

    mediump float meshBlend = smoothstep(0.02, 0.08, inAlpha);
    v = mix(bil, v, sdFade * edgeGate * meshBlend);
    outColor = vec4(vec3(fromPercep(v)) * cb.colorScale.rgb, inAlpha);
}
