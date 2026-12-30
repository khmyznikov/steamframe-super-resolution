#version 450
// Steam Frame Theater 2D Overlay Foveated Calm SGSR v1 + Texel-Snapped Ridge FXAA (fsharp_2d_calm.frag)
// Drop-in ABI-identical replacement for SteamVR vrcompositor's 4 DrawOverlays foveal shaders:
//   - fsharp_2d_ps.spv                  (kApplyGamma = 0, kDrawRegion = 0)
//   - fsharp_2d_gamma_ps.spv            (kApplyGamma = 1, kDrawRegion = 0)
//   - fsharp_2d_drawregion_ps.spv       (kApplyGamma = 0, kDrawRegion = 1)
//   - fsharp_2d_drawregion_gamma_ps.spv (kApplyGamma = 1, kDrawRegion = 1)
//
// Verified against Steam Frame vrcompositor SPIR-V & DrawOverlays disassembly (0xa9d40..0xaa320):
//   - Inputs:  location 0 (perspective vec2 inUv), BuiltIn FragCoord
//   - Output:  location 0 (vec4 outColor)
//   - Set 0:   binding 4 (OverlayBlock: colorScale @ +384, ignoreAlpha @ +512, premultiplyAlpha @ +516,
//                         discardOutsideUnitUv @ +532),
//              binding 5 (Fsharp2dBlock: viewportInfo @ +0, edgeSharpness @ +16, centerX @ +20,
//                         centerY @ +24, radius @ +28 — exact 32-byte layout),
//              binding 9 (texture2D uOverlayTex), binding 25 (sampler uLinearSampler)

layout(constant_id = 0) const int   kEnableFxaa = 1;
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

vec3 toPercep(vec3 c) {
    return (kApplyGamma != 0) ? clamp(c, 0.0, 1.0) : sqrt(max(c, vec3(0.0)));
}

vec4 toPercep4(vec4 c) {
    return (kApplyGamma != 0) ? clamp(c, 0.0, 1.0) : sqrt(max(c, vec4(0.0)));
}

vec3 percepToLinear(vec3 p) {
    p = clamp(p, 0.0, 1.0);
    return (kApplyGamma != 0) ? srgbToLinear3(p) : (p * p);
}

vec4 sampleRaw(vec2 uv) {
    return textureLod(sampler2D(uOverlayTex, uLinearSampler), uv, 0.0);
}

vec4 gatherGreenPercep(vec2 uv) {
    return toPercep4(textureGather(sampler2D(uOverlayTex, uLinearSampler), uv, 1));
}

float sgsr1FastLanczos2(float x) {
    float wA = x - 4.0;
    float wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}

vec2 sgsr1WeightY(float dx, float dy, float c, vec3 data) {
    float std = data.x;
    vec2 dir  = data.yz;
    float edgeDis = dx * dir.y + dy * dir.x;
    float x = (dx * dx + dy * dy) + (edgeDis * edgeDis) * (clamp(c * c * std, 0.0, 1.0) * 0.7 - 1.0);
    float w = sgsr1FastLanczos2(x);
    return vec2(w, w * c);
}

vec2 sgsr1EdgeDirection(vec4 left, vec4 right) {
    float RxLz = right.x - left.z;
    float RwLy = right.w - left.y;
    vec2 delta = vec2(RxLz + RwLy, RxLz - RwLy);
    return delta * inversesqrt(delta.x * delta.x + delta.y * delta.y + 3.0757401e-05);
}

vec3 sampleCalmSgsr1Percep(vec2 rawUv, vec2 texSize, vec2 invSize, vec2 uvLo, vec2 uvHi, float baseGain, vec3 basePercep) {
    vec2 uv = clamp(rawUv, uvLo, uvHi);
    vec2 imgCoord = uv * texSize + vec2(-0.5, 0.5);
    vec2 imgCoordPixel = floor(imgCoord);
    vec2 coord = clamp(imgCoordPixel * invSize, uvLo, uvHi);
    vec2 pl = imgCoord - imgCoordPixel;

    vec4 left = gatherGreenPercep(coord);
    float edgeVote = abs(left.z - left.y) + abs(basePercep.g - left.y) + abs(basePercep.g - left.z);
    float edgeFade = smoothstep(3.0 / 255.0, 14.0 / 255.0, edgeVote);
    if (edgeFade <= 0.0001) {
        return basePercep;
    }

    vec2 coordR = clamp(vec2(coord.x + invSize.x, coord.y), uvLo, uvHi);
    vec4 right  = gatherGreenPercep(clamp(coordR + vec2(invSize.x, 0.0), uvLo, uvHi));
    vec4 upDown;
    upDown.xy = gatherGreenPercep(clamp(coordR + vec2(0.0, -invSize.y), uvLo, uvHi)).wz;
    upDown.zw = gatherGreenPercep(clamp(coordR + vec2(0.0,  invSize.y), uvLo, uvHi)).yx;

    float mean = (left.y + left.z + right.x + right.w) * 0.25;
    left   -= vec4(mean);
    right  -= vec4(mean);
    upDown -= vec4(mean);
    float cw = basePercep.g - mean;

    float sum = abs(left.x) + abs(left.y) + abs(left.z) + abs(left.w) +
                abs(right.x) + abs(right.y) + abs(right.z) + abs(right.w) +
                abs(upDown.x) + abs(upDown.y) + abs(upDown.z) + abs(upDown.w);
    float sumMean = min(10.1418505 / max(sum, 1e-5), 120.0);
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

    float finalY = aWY.y / max(aWY.x, 1e-5);
    float maxY = max(max(left.y, left.z), max(right.x, right.w));
    float minY = min(min(left.y, left.z), min(right.x, right.w));

    float span = maxY - minY;
    float highContrast = smoothstep(0.12, 0.38, span);
    float gain = mix(baseGain, min(baseGain, 1.04), highContrast);
    float deltaY = (clamp(gain * finalY, minY, maxY) - cw) * edgeFade;
    float limit = mix(14.0 / 255.0, 6.0 / 255.0, highContrast);
    deltaY = clamp(deltaY, -limit, limit);

    return clamp(basePercep + vec3(deltaY), 0.0, 1.0);
}

vec3 applyRidgeFxaaPercep(vec3 fovPercep, vec2 rawUv, vec2 texSize, vec2 invSize, vec2 uvLo, vec2 uvHi) {
    vec2 uv = clamp(rawUv, uvLo, uvHi);
    vec2 tc = clamp((floor(uv * texSize) + vec2(0.5)) * invSize, uvLo, uvHi);
    vec2 h  = 0.5 * invSize;

    vec3 pM  = toPercep(sampleRaw(tc).rgb);
    vec3 pNW = toPercep(sampleRaw(clamp(tc + vec2(-h.x, -h.y), uvLo, uvHi)).rgb);
    vec3 pNE = toPercep(sampleRaw(clamp(tc + vec2( h.x, -h.y), uvLo, uvHi)).rgb);
    vec3 pSW = toPercep(sampleRaw(clamp(tc + vec2(-h.x,  h.y), uvLo, uvHi)).rgb);
    vec3 pSE = toPercep(sampleRaw(clamp(tc + vec2( h.x,  h.y), uvLo, uvHi)).rgb);

    float lumaMin = min(pM.g, min(min(pNW.g, pNE.g), min(pSW.g, pSE.g)));
    float lumaMax = max(pM.g, max(max(pNW.g, pNE.g), max(pSW.g, pSE.g)));
    float range = lumaMax - lumaMin;
    float edgeMask = smoothstep(0.08, 0.24, range);
    if (edgeMask <= 0.001) {
        return fovPercep;
    }

    vec2 dir;
    dir.x = -((pNW.g + pNE.g) - (pSW.g + pSE.g));
    dir.y =  ((pNW.g + pSW.g) - (pNE.g + pSE.g));
    float dirReduce = max((pNW.g + pNE.g + pSW.g + pSE.g) * (0.25 * 0.125), 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, vec2(-6.0), vec2(6.0)) * invSize;

    vec3 pA = 0.5 * (
        toPercep(sampleRaw(clamp(uv + dir * (1.0 / 3.0 - 0.5), uvLo, uvHi)).rgb) +
        toPercep(sampleRaw(clamp(uv + dir * (2.0 / 3.0 - 0.5), uvLo, uvHi)).rgb));
    vec3 pB = pA * 0.5 + 0.25 * (
        toPercep(sampleRaw(clamp(uv - dir * 0.5, uvLo, uvHi)).rgb) +
        toPercep(sampleRaw(clamp(uv + dir * 0.5, uvLo, uvHi)).rgb));

    vec3 fxaaEdge = (pB.g < lumaMin || pB.g > lumaMax) ? pA : pB;

    float rangeInv = 1.0 / max(range, 1e-4);
    vec3 pAvg4 = 0.25 * (pNW + pNE + pSW + pSE);
    float curvature = clamp(abs(pAvg4.g - pM.g) * rangeInv, 0.0, 1.0);
    float gx = 0.5 * ((pNE.g + pSE.g) - (pNW.g + pSW.g));
    float gy = 0.5 * ((pSW.g + pSE.g) - (pNW.g + pNE.g));
    float gradient = clamp(max(abs(gx), abs(gy)) * rangeInv, 0.0, 1.0);
    float ridge = smoothstep(0.20, 0.75, curvature) * (1.0 - smoothstep(0.20, 0.80, gradient));
    float subpix = mix(0.20 * smoothstep(0.20, 0.85, curvature), 0.62, ridge);
    vec3 fxaaPercep = mix(fxaaEdge, pAvg4, subpix);

    return mix(fovPercep, fxaaPercep, 0.85 * edgeMask);
}

void main() {
    vec2 invSize = fb.viewportInfo.xy;
    vec2 texSize = fb.viewportInfo.zw;

    // 1. Uniform-control-flow UV derivatives BEFORE any discard/return:
    //    Taper reconstruction smoothly to 0.0 when minifying (e.g. shrunken/distant virtual TV) so Draw 1's
    //    hardware mip-filtered base remains alias-free, and bypass tiny non-game UI overlays (< 640x360).
    vec2 dxTex = dFdx(inUv * texSize);
    vec2 dyTex = dFdy(inUv * texSize);
    float maxFootprint = max(length(dxTex), length(dyTex));
    float magWeight = 1.0 - smoothstep(1.05, 1.45, maxFootprint);
    if (texSize.x < 640.0 || texSize.y < 360.0) {
        magWeight = 0.0;
    }

    // Keep all UBO members live (cannot be constant-folded by spirv-opt) so Turnip UBO push layout matches vrcompositor
    float uboAnchor = clamp(fb.edgeSharpness, 0.0, 2.0) * 1e-7 +
                      clamp(float(cb.discardOutsideUnitUv), 0.0, 1.0) * 1e-7;

    float distPx = distance(gl_FragCoord.xy, vec2(fb.centerX, fb.centerY));
    float foveaAlpha = smoothstep(fb.radius, fb.radius * 0.9, distPx);

    vec4 baseRaw = sampleRaw(inUv);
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

    if (kEnableHud != 0 && foveaAlpha >= 0.08 && foveaAlpha <= 0.18 && texSize.x >= 640.0 && texSize.y >= 360.0) {
        vec4 hudCol = vec4(vec3(0.92, 0.12, 0.95), 1.0) * cb.colorScale;
        hudCol.a *= foveaAlpha;
        if (cb.premultiplyAlpha != 0u) hudCol.rgb *= hudCol.a;
        outColor = hudCol;
        return;
    }

    vec3 basePercep = toPercep(baseRaw.rgb);
    vec3 finalPercep = basePercep;

    float activeBlend = magWeight * smoothstep(0.01, 0.08, foveaAlpha);
    if (activeBlend > 0.001) {
        vec2 uvLo = 1.5 * invSize;
        vec2 uvHi = max(uvLo, vec2(1.0) - 1.5 * invSize);
        float valveBase = (fb.edgeSharpness > 0.05) ? min(fb.edgeSharpness, 2.0) : 2.0;
        float baseGain  = clamp(0.58 * valveBase * kSharpMult, 1.00, 1.48);

        vec3 reconPercep = sampleCalmSgsr1Percep(inUv, texSize, invSize, uvLo, uvHi, baseGain, basePercep);
        if (kEnableFxaa != 0 && texSize.y <= 1500.0) {
            reconPercep = applyRidgeFxaaPercep(reconPercep, inUv, texSize, invSize, uvLo, uvHi);
        }
        finalPercep = mix(basePercep, reconPercep, activeBlend);
    }

    vec3 linRgb = percepToLinear(finalPercep) + vec3(uboAnchor);
    vec4 res = vec4(linRgb, 1.0) * cb.colorScale;
    res.a *= foveaAlpha;
    if (cb.premultiplyAlpha != 0u) {
        res.rgb *= res.a;
    }
    outColor = res;
}
