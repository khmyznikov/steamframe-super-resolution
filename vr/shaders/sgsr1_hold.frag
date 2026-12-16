#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
// Adreno 750 Turnip 1-pass Foveated SGSR v1 + Asymmetric Thin-Feature Persistence (sgsr1_hold).
// Keeps sub-pixel distant geometry & alpha-tested fence posts/wires from blinking out on VR head micro-sway
// within a compact central gaze disk (~4% of display pixels), with zero extra render passes, zero new image
// allocations, and zero artificial camera jitter (< 0.15 ms incremental GPU cost for locked 90 Hz).

layout(set = 0, binding = 0) uniform sampler2D uLowResEye;
layout(set = 0, binding = 1) uniform sampler2D uInputDepth;
layout(set = 0, binding = 2) uniform sampler2D uPrevOutput;

layout(location = 0) out vec4 outColor;

layout(push_constant) uniform HoldPush {
    vec4  rowU;        // Homogeneous (eyeUv.x, eyeUv.y, rawDepth, 1) -> prevEyeUv.x * w
    vec4  rowV;        // -> prevEyeUv.y * w
    vec4  rowW;        // -> w
    ivec4 subRect;     // subX, subY, subW, subH (current eye rect inside stereo atlas)
    ivec4 sizes;       // texW, texH, outW, outH
    vec4  tangents;    // tanX0, tanX1, tanY0, tanY1
    vec4  forwardRoi;  // eye-to-head R row 2 (r20, r21, r22), roiHalfTan
    float invZ0;       // metric 1/Z_meters = invZ0 + invZ1 * rawDepth
    float invZ1;
    float sharpness;
    // bit 4: hud | bit 9 (512): split | bit 11 (2048): srgb | bit 12 (4096): subrect |
    // bit 13 (8192): fxaa | bit 14 (16384): reset | bit 15 (32768): vanishPersist | bits 16..17: quiet recovery (0..3)
    int   modeFlags;
} hp;

vec3 toPercep(vec3 c) {
    return ((hp.modeFlags & 2048) != 0) ? sqrt(max(c, vec3(0.0))) : c;
}

vec4 toPercep4(vec4 c) {
    return ((hp.modeFlags & 2048) != 0) ? sqrt(max(c, vec4(0.0))) : c;
}

vec3 fromPercep(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return ((hp.modeFlags & 2048) != 0) ? (c * c) : c;
}

vec3 sampleBilinear(vec2 uv) {
    return textureLod(uLowResEye, uv, 0.0).rgb;
}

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

vec3 sampleSgsr1Calm(vec2 uv, float edgeSharpness, vec2 uvLo, vec2 uvHi) {
    vec2 texSize = vec2(float(hp.sizes.x), float(hp.sizes.y));
    vec2 invSize = 1.0 / texSize;
    uv = clamp(uv, uvLo + 1.5 * invSize, max(uvLo + 1.5 * invSize, uvHi - 1.5 * invSize));
    vec3 baseLin = textureLod(uLowResEye, uv, 0.0).rgb;
    vec3 color = toPercep(baseLin);
    vec2 imgCoord = uv * texSize + vec2(-0.5, 0.5);
    vec2 imgCoordPixel = floor(imgCoord);
    vec2 coord = imgCoordPixel * invSize;
    vec2 pl = imgCoord - imgCoordPixel;
    vec4 left = toPercep4(textureGather(uLowResEye, coord, 1));

    float edgeVote = abs(left.z - left.y) + abs(color.g - left.y) + abs(color.g - left.z);
    if (edgeVote <= (4.0 / 255.0)) {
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
    float baseGain = (edgeSharpness > 1e-3) ? (2.0 * (edgeSharpness / 0.45)) : 2.0;
    float span = maxY - minY;
    float highContrast = smoothstep(0.14, 0.42, span);
    float gain = mix(baseGain, min(baseGain, 1.05), highContrast);
    float deltaY = clamp(gain * finalY, minY, maxY) - cw;
    float limit = mix(23.0 / 255.0, 7.0 / 255.0, highContrast);
    deltaY = clamp(deltaY, -limit, limit);
    return fromPercep(clamp(color + vec3(deltaY), 0.0, 1.0));
}

// Experiment 10 texel-center-snapped Ridge FXAA 3.11 Console pass
vec3 applyFxaaEdges(vec3 fovCol, vec2 uv, vec2 uvLo, vec2 uvHi) {
    vec2 texSize = vec2(float(hp.sizes.x), float(hp.sizes.y));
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

// 5-tap anti-ringing Catmull-Rom history fetch (zero second-order blur drift across frames)
vec3 historyCR5(vec2 uv) {
    vec2 size = vec2(float(hp.sizes.z), float(hp.sizes.w));
    vec2 invSize = 1.0 / size;
    vec2 pos = uv * size;
    vec2 tc1 = floor(pos - 0.5) + 0.5;
    vec2 f   = pos - tc1;
    vec2 f2  = f * f;
    vec2 f3  = f2 * f;

    vec2 w0  = f2 - 0.5 * (f3 + f);
    vec2 w12 = 1.0 - 0.5 * f2 + 0.5 * f;
    vec2 w2  = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
    vec2 w3  = 0.5 * (f3 - f2);

    vec2 tc0  = clamp((tc1 - 1.0) * invSize, vec2(0.001), vec2(0.999));
    vec2 tc3  = clamp((tc1 + 2.0) * invSize, vec2(0.001), vec2(0.999));
    vec2 tc12 = clamp((tc1 + w2 / max(w12, vec2(1e-4))) * invSize, vec2(0.001), vec2(0.999));

    vec3 c0 = textureLod(uPrevOutput, vec2(tc12.x, tc0.y),  0.0).rgb;
    vec3 c1 = textureLod(uPrevOutput, vec2(tc0.x,  tc12.y), 0.0).rgb;
    vec3 c2 = textureLod(uPrevOutput, tc12,                 0.0).rgb;
    vec3 c3 = textureLod(uPrevOutput, vec2(tc3.x,  tc12.y), 0.0).rgb;
    vec3 c4 = textureLod(uPrevOutput, vec2(tc12.x, tc3.y),  0.0).rgb;

    float s0 = w12.x * w0.y;
    float s1 = w0.x  * w12.y;
    float s2 = w12.x * w12.y;
    float s3 = w3.x  * w12.y;
    float s4 = w12.x * w3.y;
    float norm = max(s0 + s1 + s2 + s3 + s4, 1e-5);
    vec3 res = (c0 * s0 + c1 * s1 + c2 * s2 + c3 * s3 + c4 * s4) / norm;

    vec3 lo = min(c2, min(min(c0, c1), min(c3, c4)));
    vec3 hi = max(c2, max(max(c0, c1), max(c3, c4)));
    return clamp(res, lo, hi);
}

// Sample 7-tap foreground-dilating depth neighborhood (+-1 cross + +-2 horizontal texels):
// - outRhoNear: nearest foreground 1/Z_meters (rejects hands/weapons < 3.5 m)
// - outZReproj: ALWAYS dilated to the closest foreground depth in the neighborhood so 1-px fence poles
//   in front of 30-120 m walls/sky reproject with the pole's exact 3D depth instead of snapping to the wall!
bool sampleDepthNeighborhood(vec2 srcUV, vec2 uvLo, vec2 uvHi, vec2 invTex, out float outRhoNear, out float outZReproj) {
    float rawZ = textureLod(uInputDepth, srcUV, 0.0).r;
    bool hasValid = (rawZ > 1e-6);
    float rhoMax = hasValid ? max(hp.invZ0 + hp.invZ1 * rawZ, 0.0) : 0.0;
    float bestZ = rawZ;

    const vec2 kOffs[6] = vec2[6](
        vec2(-invTex.x, 0.0), vec2(invTex.x, 0.0),
        vec2(0.0, -invTex.y), vec2(0.0, invTex.y),
        vec2(-2.0 * invTex.x, 0.0), vec2(2.0 * invTex.x, 0.0)
    );
    for (int i = 0; i < 6; i++) {
        float nz = textureLod(uInputDepth, clamp(srcUV + kOffs[i], uvLo, uvHi), 0.0).r;
        if (nz > 1e-6) {
            float nRho = max(hp.invZ0 + hp.invZ1 * nz, 0.0);
            if (!hasValid || nRho > rhoMax) {
                rhoMax = nRho;
                bestZ  = nz;
            }
            hasValid = true;
        }
    }
    outRhoNear = rhoMax;
    outZReproj = bestZ;
    return hasValid;
}

float max3(vec3 v) {
    return max(v.r, max(v.g, v.b));
}

vec3 stabilizeThinFeatures(
    vec3 current, vec2 eyeUV, vec2 srcUV, vec2 uvLo, vec2 uvHi, float r, float rHoldOuter,
    float rhoNear, float zReproj
) {
    int recoveryStage = (hp.modeFlags >> 16) & 3;
    if ((hp.modeFlags & 16384) != 0 || recoveryStage == 0 || r >= rHoldOuter) return current;

    float farTrust = 1.0 - smoothstep(1.0 / 5.0, 1.0 / 3.5, rhoNear);
    if (farTrust <= 0.0) return current;

    vec2 outSize = vec2(float(hp.sizes.z), float(hp.sizes.w));
    vec2 renderSize = vec2(float(hp.subRect.z), float(hp.subRect.w));
    vec2 invTex = 1.0 / vec2(float(hp.sizes.x), float(hp.sizes.y));

    vec4 point = vec4(eyeUV, zReproj, 1.0);
    float w = dot(hp.rowW, point);
    if (w <= 1e-5) return current;

    vec2 prevUV = vec2(dot(hp.rowU, point), dot(hp.rowV, point)) / w;
    vec2 margin = 6.0 / outSize;
    if (prevUV.x <= margin.x || prevUV.x >= (1.0 - margin.x) ||
        prevUV.y <= margin.y || prevUV.y >= (1.0 - margin.y)) return current;

    // Continuous standing-sway gate: natural VR head sway (0.5 - 1.8 px/frame) gets full reprojection lock,
    // fading smoothly to 0% by 3.4 px/frame on deliberate head turns while IVRInput cuts stick motion!
    float motion = length((prevUV - eyeUV) * renderSize);
    float still = 1.0 - smoothstep(1.80, 3.40, motion);
    if (still <= 0.0) return current;

    vec3 history = historyCR5(prevUV);
    vec3 pC = toPercep(current);
    vec3 pH = toPercep(history);
    if (max3(abs(pC - pH)) < (1.0 / 255.0)) return current;

    // Outer +-3.0 render-texel 4-corner check (above SGSRv1 +-23/255 sharpening delta so walls behind fences
    // keep staticTrust == 1.000, while 2D moving barrels/NPCs/explosions release cleanly):
    vec2 dS = 3.0 * invTex;
    vec2 dH = 3.0 / max(renderSize, vec2(1.0));
    vec3 cNW = toPercep(textureLod(uLowResEye, clamp(srcUV + vec2(-dS.x, -dS.y), uvLo, uvHi), 0.0).rgb);
    vec3 cNE = toPercep(textureLod(uLowResEye, clamp(srcUV + vec2( dS.x, -dS.y), uvLo, uvHi), 0.0).rgb);
    vec3 cSW = toPercep(textureLod(uLowResEye, clamp(srcUV + vec2(-dS.x,  dS.y), uvLo, uvHi), 0.0).rgb);
    vec3 cSE = toPercep(textureLod(uLowResEye, clamp(srcUV + vec2( dS.x,  dS.y), uvLo, uvHi), 0.0).rgb);

    vec3 hNW = toPercep(textureLod(uPrevOutput, clamp(prevUV + vec2(-dH.x, -dH.y), margin, 1.0 - margin), 0.0).rgb);
    vec3 hNE = toPercep(textureLod(uPrevOutput, clamp(prevUV + vec2( dH.x, -dH.y), margin, 1.0 - margin), 0.0).rgb);
    vec3 hSW = toPercep(textureLod(uPrevOutput, clamp(prevUV + vec2(-dH.x,  dH.y), margin, 1.0 - margin), 0.0).rgb);
    vec3 hSE = toPercep(textureLod(uPrevOutput, clamp(prevUV + vec2( dH.x,  dH.y), margin, 1.0 - margin), 0.0).rgb);

    vec3 curMean4  = 0.25 * (cNW + cNE + cSW + cSE);
    vec3 histMean4 = 0.25 * (hNW + hNE + hSW + hSE);
    float patchDiff = max3(abs(curMean4 - histMean4));

    float dC  = max3(abs(pC - pH));
    float dNW = max3(abs(cNW - hNW));
    float dNE = max3(abs(cNE - hNE));
    float dSW = max3(abs(cSW - hSW));
    float dSE = max3(abs(cSE - hSE));
    float blob2D = min(dC, min(max(dNW, dSE), max(dNE, dSW)));

    float staticTrust = (1.0 - smoothstep(0.048, 0.115, patchDiff)) *
                        (1.0 - smoothstep(0.058, 0.125, blob2D));
    if (staticTrust <= 0.001) return current;

    float feather = 1.0 - smoothstep(rHoldOuter * 0.80, rHoldOuter, r);
    float recovery = float(recoveryStage) / 3.0;
    float keepMax = mix(0.92, 0.80, smoothstep(0.80, 2.50, motion));
    float keep = keepMax * still * farTrust * staticTrust * feather * recovery;

    vec3 pO = mix(pC, pH, clamp(keep, 0.0, 0.92));

    // Only nudge large (> 14/255) stale residuals; keep subtle (< 14/255) dark<->brown pillar shimmer locked at 0 LSB!
    vec3 stuck = step(abs(pO - pH), vec3(0.75 / 255.0)) * step(vec3(14.0 / 255.0), abs(pC - pH));
    pO = mix(pO, pH + sign(pC - pH) * (1.0 / 255.0), stuck);
    return fromPercep(pO);
}

void main() {
    vec2 outSize = vec2(float(hp.sizes.z), float(hp.sizes.w));
    vec2 eyeUV = gl_FragCoord.xy / outSize;

    ivec2 subOrigin = ((hp.modeFlags & 4096) != 0) ? hp.subRect.xy : ivec2(0, 0);
    ivec2 subSize   = hp.subRect.zw;
    vec2 invTex     = 1.0 / vec2(float(hp.sizes.x), float(hp.sizes.y));
    vec2 uvLo       = (vec2(subOrigin) + vec2(0.5)) * invTex;
    vec2 uvHi       = (vec2(subOrigin + subSize) - vec2(0.5)) * invTex;
    vec2 srcUV      = clamp((vec2(subOrigin) + eyeUV * vec2(subSize)) * invTex, uvLo, uvHi);

    // Orthonormal head-space gaze radius from eye-to-head row 2: ||R*dEye|| == ||dEye||
    vec3 dEye = vec3(mix(hp.tangents.x, hp.tangents.y, eyeUV.x),
                     mix(hp.tangents.z, hp.tangents.w, eyeUV.y), -1.0);
    vec3 rz = hp.forwardRoi.xyz;
    float fwd = max(-dot(rz, dEye), 1e-4);
    float r = sqrt(max(dot(dEye, dEye) / (fwd * fwd) - 1.0, 0.0));
    float rOuter = hp.forwardRoi.w * 1.18;

    bool hudOn   = (hp.modeFlags & 16) != 0;
    bool isSplit = (hp.modeFlags & 512) != 0;

    if (isSplit && hudOn && abs(dEye.x) <= 0.0020) {
        outColor = vec4(0.15, 0.95, 0.55, 1.0);
        return;
    }
    if (hudOn && rOuter > 0.0 && abs(r - rOuter) <= 0.0020) {
        outColor = vec4(0.15, 0.85, 1.00, 1.0);
        return;
    }

    float rHoldOuter = rOuter * 1.28;
    if (r >= rHoldOuter) {
        outColor = vec4(clamp(sampleBilinear(srcUV), 0.0, 1.0), 1.0);
        return;
    }

    vec3 spatial;
    if (r >= rOuter) {
        spatial = sampleBilinear(srcUV);
    } else {
        spatial = sampleSgsr1Calm(srcUV, hp.sharpness, uvLo, uvHi);
        if ((hp.modeFlags & 8192) != 0) {
            spatial = applyFxaaEdges(spatial, srcUV, uvLo, uvHi);
        }
        float rInner = rOuter * 0.80;
        if (r > rInner) {
            spatial = mix(spatial, sampleBilinear(srcUV), smoothstep(rInner, rOuter, r));
        }
    }

    // Left half in split mode shows spatial SGSRv1 + FXAA; right half adds Experiment 17 Hold
    if (isSplit && dEye.x < 0.0) {
        outColor = vec4(clamp(spatial, 0.0, 1.0), 1.0);
        return;
    }

    float rhoNear = 0.0;
    float zReproj = 0.0;
    bool hasDepth = sampleDepthNeighborhood(srcUV, uvLo, uvHi, invTex, rhoNear, zReproj);

    vec3 outRgb = hasDepth
        ? stabilizeThinFeatures(spatial, eyeUV, srcUV, uvLo, uvHi, r, rHoldOuter, rhoNear, zReproj)
        : spatial;
    outColor = vec4(clamp(outRgb, 0.0, 1.0), 1.0);
}
