#version 450
precision highp float;
precision highp int;
// Steam Frame Phase 4: Compositor-Fused Calm SGSR v1 + Texel-Snapped Ridge FXAA
// Drop-in ABI-identical replacement for SteamVR vrcompositor's fsharp_vr_ps.spv (DrawSceneFoveated):
//   - Entry point: PS_main
//   - Inputs:  location 0 (noperspective vec2 inUv), location 1 (noperspective float inAlpha), location 2 (flat uint inTexIndex)
//   - Output:  location 0 (vec4 outColor = vec4(linearRgb * colorScale.rgb, inAlpha))
//   - Set 0:   binding 4 (CompositorBlock, colorScale @ +192), binding 5 (FsharpBlock, viewportInfo @ +80, edgeSharpness @ +96),
//              binding 9 (texture2D uSceneTex[3]), binding 25 (sampler uLinearSampler)
//
// SGSR v1 algorithm adapted from Snapdragon Game Super Resolution (BSD-3-Clause, Copyright (c) 2023 Qualcomm Innovation Center, Inc.)

layout(constant_id = 0) const int   kEnableFxaa = 1;
layout(constant_id = 1) const int   kEnableHud  = 0;
layout(constant_id = 2) const float kSharpMult  = 1.0;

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
    float edgeSharpness;  // Valve scalar sharpness (~2.0 when hwSharpening = 0.4)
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

mediump vec4 toPercep4(mediump vec4 c) {
    return sqrt(max(c, vec4(0.0)));
}

mediump vec3 fromPercep(mediump vec3 c) {
    c = clamp(c, vec3(0.0), vec3(1.0));
    return c * c;
}

// Constant-index uniform dispatch over uSceneTex[0..2] (requires only Vulkan 1.0 OpCapability Shader)
mediump vec3 sampleSceneLin(vec2 uv) {
    if (inTexIndex == 0u) return textureLod(sampler2D(uSceneTex[0], uLinearSampler), uv, 0.0).rgb;
    if (inTexIndex == 1u) return textureLod(sampler2D(uSceneTex[1], uLinearSampler), uv, 0.0).rgb;
    return textureLod(sampler2D(uSceneTex[2], uLinearSampler), uv, 0.0).rgb;
}

mediump vec4 gatherSceneGreenPercep(vec2 uv) {
    mediump vec4 g;
    if (inTexIndex == 0u)      g = textureGather(sampler2D(uSceneTex[0], uLinearSampler), uv, 1);
    else if (inTexIndex == 1u) g = textureGather(sampler2D(uSceneTex[1], uLinearSampler), uv, 1);
    else                       g = textureGather(sampler2D(uSceneTex[2], uLinearSampler), uv, 1);
    return toPercep4(g);
}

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
    return delta * inversesqrt(delta.x * delta.x + delta.y * delta.y + 3.0757401e-05);
}

mediump vec3 sampleCalmSgsr1Lin(vec2 rawUv, vec2 texSize, vec2 invSize, vec2 uvLo, vec2 uvHi, float baseGain) {
    vec2 uv = clamp(rawUv, uvLo, uvHi);
    mediump vec3 colorPercep = toPercep(sampleSceneLin(uv));

    vec2 imgCoord = uv * texSize + vec2(-0.5, 0.5);
    vec2 imgCoordPixel = floor(imgCoord);
    vec2 coord = clamp(imgCoordPixel * invSize, uvLo, uvHi);
    mediump vec2 pl = imgCoord - imgCoordPixel;

    mediump vec4 left = gatherSceneGreenPercep(coord);
    mediump float edgeVote = abs(left.z - left.y) + abs(colorPercep.g - left.y) + abs(colorPercep.g - left.z);
    // Smooth C1 fade from 3/255..14/255 eliminates frame-to-frame branch popping on subtle close-wall shading
    // as vrcompositor's async IMU reprojection drifts inUv sub-texel every vsync!
    mediump float edgeFade = smoothstep(3.0 / 255.0, 14.0 / 255.0, edgeVote);
    if (edgeFade <= 0.0001) {
        return fromPercep(colorPercep);
    }

    vec2 coordR = clamp(vec2(coord.x + invSize.x, coord.y), uvLo, uvHi);
    mediump vec4 right  = gatherSceneGreenPercep(clamp(coordR + vec2(invSize.x, 0.0), uvLo, uvHi));
    mediump vec4 upDown;
    upDown.xy = gatherSceneGreenPercep(clamp(coordR + vec2(0.0, -invSize.y), uvLo, uvHi)).wz;
    upDown.zw = gatherSceneGreenPercep(clamp(coordR + vec2(0.0,  invSize.y), uvLo, uvHi)).yx;

    mediump float mean = (left.y + left.z + right.x + right.w) * 0.25;
    left   -= vec4(mean);
    right  -= vec4(mean);
    upDown -= vec4(mean);
    mediump float cw = colorPercep.g - mean;

    mediump float sum = abs(left.x) + abs(left.y) + abs(left.z) + abs(left.w) +
                        abs(right.x) + abs(right.y) + abs(right.z) + abs(right.w) +
                        abs(upDown.x) + abs(upDown.y) + abs(upDown.z) + abs(upDown.w);
    float sumMean = min(10.1418505 / max(float(sum), 1e-5), 120.0);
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

    // Phase-linear edge-directed reconstruction: keeps sub-texel transition slope near 1.0 so continuous
    // 80-120 Hz IMU async reprojection glides smoothly across physical panel pixels with zero texel-grid shake!
    mediump float span = maxY - minY;
    mediump float highContrast = smoothstep(0.12, 0.38, span);
    mediump float gainBase = baseGain;
    mediump float gainCap  = min(baseGain, 1.02);
    mediump float gain = mix(gainBase, gainCap, highContrast);
    mediump float deltaY = (clamp(gain * finalY, minY, maxY) - cw) * edgeFade;
    mediump float limit = mix(12.0 / 255.0, 5.0 / 255.0, highContrast);
    deltaY = clamp(deltaY, -limit, limit);

    return fromPercep(clamp(colorPercep + vec3(deltaY), vec3(0.0), vec3(1.0)));
}

mediump vec3 applyRidgeFxaaLin(mediump vec3 fovCol, vec2 rawUv, vec2 texSize, vec2 invSize, vec2 uvLo, vec2 uvHi) {
    vec2 uv = clamp(rawUv, uvLo, uvHi);
    vec2 tc = clamp((floor(uv * texSize) + vec2(0.5)) * invSize, uvLo, uvHi);
    vec2 h  = 0.5 * invSize;

    mediump vec3 rgbM  = sampleSceneLin(tc);
    mediump vec3 rgbNW = sampleSceneLin(clamp(tc + vec2(-h.x, -h.y), uvLo, uvHi));
    mediump vec3 rgbNE = sampleSceneLin(clamp(tc + vec2( h.x, -h.y), uvLo, uvHi));
    mediump vec3 rgbSW = sampleSceneLin(clamp(tc + vec2(-h.x,  h.y), uvLo, uvHi));
    mediump vec3 rgbSE = sampleSceneLin(clamp(tc + vec2( h.x,  h.y), uvLo, uvHi));

    mediump float lumaM  = sqrt(max(rgbM.g,  0.0));
    mediump float lumaNW = sqrt(max(rgbNW.g, 0.0));
    mediump float lumaNE = sqrt(max(rgbNE.g, 0.0));
    mediump float lumaSW = sqrt(max(rgbSW.g, 0.0));
    mediump float lumaSE = sqrt(max(rgbSE.g, 0.0));

    mediump float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    mediump float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));
    mediump float range = lumaMax - lumaMin;
    mediump float edgeMask = smoothstep(0.08, 0.24, range);
    if (edgeMask <= 0.001) {
        return fovCol;
    }

    vec2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));
    float dirReduce = max(float(lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * 0.125), 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, vec2(-6.0), vec2(6.0)) * invSize;

    mediump vec3 rgbA = 0.5 * (
        sampleSceneLin(clamp(uv + dir * (1.0 / 3.0 - 0.5), uvLo, uvHi)) +
        sampleSceneLin(clamp(uv + dir * (2.0 / 3.0 - 0.5), uvLo, uvHi)));
    mediump vec3 rgbB = rgbA * 0.5 + 0.25 * (
        sampleSceneLin(clamp(uv - dir * 0.5, uvLo, uvHi)) +
        sampleSceneLin(clamp(uv + dir * 0.5, uvLo, uvHi)));

    mediump float lumaB = sqrt(max(rgbB.g, 0.0));
    mediump vec3 fxaaEdge = (lumaB < lumaMin || lumaB > lumaMax) ? rgbA : rgbB;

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

    return mix(fovCol, fxaaCol, 0.90 * edgeMask);
}

void main() {
    if (kEnableHud != 0 && inAlpha >= 0.06 && inAlpha <= 0.14) {
        // Debug contour visualizing vrcompositor's live eye-tracked DrawSceneFoveated mesh rim
        outColor = vec4(vec3(0.92, 0.12, 0.95) * cb.colorScale.rgb, 1.0);
        return;
    }

    // Keep fb.edgeSharpness live in FsharpBlock (+96) to match Turnip UBO push layout, while scaling down
    // Valve's 2.0x gain to near-unity phase-linear reconstruction (1.12x default, 1.02x on silhouettes)
    // so 80-120 Hz async IMU reprojection never stair-steps texels across physical panel pixels!
    float valveBase = (fb.edgeSharpness > 0.05) ? min(fb.edgeSharpness, 2.0) : 2.0;
    float baseGain  = clamp(0.56 * valveBase * kSharpMult, 1.00, 1.45);
    float uboAnchor = valveBase * 1e-7;

    if (inAlpha <= 0.02) {
        outColor = vec4(vec3(sampleSceneLin(inUv)) * cb.colorScale.rgb + vec3(uboAnchor), inAlpha);
        return;
    }

    vec2 invSize = fb.viewportInfo.xy;
    vec2 texSize = fb.viewportInfo.zw;

    // Guard side-by-side 2WxH stereo-atlas seam (e.g. OpenVR mode=passthru 3072x1536)
    vec2 uvLo = 1.5 * invSize;
    vec2 uvHi = vec2(1.0) - 1.5 * invSize;
    if (texSize.x >= 1.8 * texSize.y) {
        if (inUv.x >= 0.5) {
            uvLo.x = 0.5 + 1.5 * invSize.x;
        } else {
            uvHi.x = 0.5 - 1.5 * invSize.x;
        }
    }
    uvHi = max(uvLo, uvHi);

    mediump vec3 colLin = sampleCalmSgsr1Lin(inUv, texSize, invSize, uvLo, uvHi, baseGain);

    // Run texel-snapped Ridge FXAA when upscaling sub-optical-density buffers (<= 2650 px, e.g. Pass 1536^2 or SGSR2 2160^2);
    // skip redundant second FXAA pass when input was already pre-upscaled to >= 2880^2.
    if (kEnableFxaa != 0 && texSize.y <= 2650.0) {
        colLin = applyRidgeFxaaLin(colLin, inUv, texSize, invSize, uvLo, uvHi);
    }

    outColor = vec4(vec3(colLin) * cb.colorScale.rgb + vec3(uboAnchor), inAlpha);
}
