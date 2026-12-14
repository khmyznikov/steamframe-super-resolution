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
    int   modeFlags;   // bit 4: hud | bit 9 (512): split | bit 11 (2048): srgb | bit 12 (4096): subrect | bit 14 (16384): reset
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

// Signed isolated narrow-line impulse detector: nonzero on thin bright/dark posts & rails, ~0 on flat surfaces
float linePulse(float l, float c, float r) {
    return max(0.0, min(c - l, c - r)) + min(0.0, max(c - l, c - r));
}

vec3 stabilizeThinFeatures(vec3 current, vec2 eyeUV, vec2 srcUV, vec2 uvLo, vec2 uvHi, float r, float rOuter) {
    if ((hp.modeFlags & 16384) != 0 || r >= rOuter) return current;

    vec2 outSize = vec2(float(hp.sizes.z), float(hp.sizes.w));
    vec2 renderSize = vec2(float(hp.subRect.z), float(hp.subRect.w));
    vec2 invTex = 1.0 / vec2(float(hp.sizes.x), float(hp.sizes.y));

    float rawZ = textureLod(uInputDepth, srcUV, 0.0).r;
    float zForReproj = rawZ;
    float farTrust = 1.0;
    if (rawZ <= 1e-6) {
        // Exact 0.0 indicates cleared depth; fall back to pure rotational reprojection (z=1.0 -> invZ ~ 0)
        zForReproj = 1.0;
    } else {
        float rho = max(hp.invZ0 + hp.invZ1 * rawZ, 0.0);
        // Reject close-up hands / weapons (< 1.1..2.2 m) so viewmodels never trail; full trust >= 2.2 m
        farTrust = 1.0 - smoothstep(1.0 / 2.2, 1.0 / 1.1, rho);
        if (farTrust <= 0.0) return current;
    }

    vec4 point = vec4(eyeUV, zForReproj, 1.0);
    float w = dot(hp.rowW, point);
    if (w <= 1e-5) return current;

    vec2 prevUV = vec2(dot(hp.rowU, point), dot(hp.rowV, point)) / w;
    if (prevUV.x <= 0.002 || prevUV.x >= 0.998 || prevUV.y <= 0.002 || prevUV.y >= 0.998) return current;

    float motion = length((prevUV - eyeUV) * renderSize);
    if (motion >= 2.20) return current;

    vec3 history = textureLod(uPrevOutput, prevUV, 0.0).rgb;
    if (abs(current.g - history.g) < (2.0 / 255.0)) return current;

    vec2 sX = vec2(1.25 * invTex.x, 0.0);
    vec2 sY = vec2(0.0, 1.25 * invTex.y);
    vec2 hX = vec2(1.25 / max(renderSize.x, 1.0), 0.0);
    vec2 hY = vec2(0.0, 1.25 / max(renderSize.y, 1.0));

    float cL = textureLod(uLowResEye,  clamp(srcUV  - sX, uvLo, uvHi), 0.0).g;
    float cR = textureLod(uLowResEye,  clamp(srcUV  + sX, uvLo, uvHi), 0.0).g;
    float cU = textureLod(uLowResEye,  clamp(srcUV  - sY, uvLo, uvHi), 0.0).g;
    float cD = textureLod(uLowResEye,  clamp(srcUV  + sY, uvLo, uvHi), 0.0).g;

    float hL = textureLod(uPrevOutput, clamp(prevUV - hX, vec2(0.002), vec2(0.998)), 0.0).g;
    float hR = textureLod(uPrevOutput, clamp(prevUV + hX, vec2(0.002), vec2(0.998)), 0.0).g;
    float hU = textureLod(uPrevOutput, clamp(prevUV - hY, vec2(0.002), vec2(0.998)), 0.0).g;
    float hD = textureLod(uPrevOutput, clamp(prevUV + hY, vec2(0.002), vec2(0.998)), 0.0).g;

    float nowPH = linePulse(cL, current.g, cR);
    float oldPH = linePulse(hL, history.g, hR);
    float nowPV = linePulse(cU, current.g, cD);
    float oldPV = linePulse(hU, history.g, hD);

    bool useVert = max(abs(nowPH), abs(oldPH)) >= max(abs(nowPV), abs(oldPV));
    float nowPulse = useVert ? nowPH : nowPV;
    float oldPulse = useVert ? oldPH : oldPV;
    if (nowPulse * oldPulse < -0.002) return current;

    float newStrength = abs(nowPulse);
    float oldStrength = abs(oldPulse);
    float lineTrust = smoothstep(0.015, 0.065, max(newStrength, oldStrength));
    if (lineTrust <= 0.001) return current;

    // Perpendicular +-0.55 output-px ridge extremum guard prevents bilinear resampling from washing out 1px posts
    float ridgeAmt = smoothstep(0.015, 0.060, oldStrength) * (1.0 - smoothstep(0.50, 1.30, motion));
    if (ridgeAmt > 0.01) {
        vec2 perpOff = useVert ? vec2(0.55 / outSize.x, 0.0) : vec2(0.0, 0.55 / outSize.y);
        vec3 hN1 = textureLod(uPrevOutput, clamp(prevUV - perpOff, vec2(0.002), vec2(0.998)), 0.0).rgb;
        vec3 hN2 = textureLod(uPrevOutput, clamp(prevUV + perpOff, vec2(0.002), vec2(0.998)), 0.0).rgb;
        vec3 hPeak = (oldPulse > 0.0) ? max(history, max(hN1, hN2)) : min(history, min(hN1, hN2));
        history = mix(history, hPeak, 0.58 * ridgeAmt);
    }

    // Flank-only background agreement (excludes center so a disappearing post never triggers self-rejection!)
    float flankDiff = useVert ? max(abs(cL - hL), abs(cR - hR))
                              : max(abs(cU - hU), abs(cD - hD));
    float bgTrust = 1.0 - smoothstep(0.055, 0.17, flankDiff);

    // Fast acquisition (58% immediate uptake when a post appears) + 94% hold when a sub-pixel post vanishes!
    float acquiring = smoothstep(0.010, 0.065, newStrength - oldStrength);
    float vanishing = smoothstep(0.010, 0.065, oldStrength - newStrength);
    float keep = 0.82;
    keep = mix(keep, 0.42, acquiring);
    keep = mix(keep, 0.94, vanishing);

    keep = mix(keep, 0.12, smoothstep(0.65, 1.65, motion));
    keep *= 1.0 - smoothstep(1.65, 2.20, motion);

    float feather = 1.0 - smoothstep(rOuter * 0.80, rOuter, r);
    keep *= farTrust * lineTrust * bgTrust * feather;

    return mix(current, history, clamp(keep, 0.0, 0.95));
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

    // Left half in sgsr2_split: pure spatial Calm SGSR v1 for live A/B comparison against Foveated Persistence
    if (isSplit && dEye.x < 0.0) {
        vec3 leftCol = (r < rOuter) ? sampleSgsr1Calm(srcUV, hp.sharpness, uvLo, uvHi) : sampleBilinear(srcUV);
        outColor = vec4(clamp(leftCol, 0.0, 1.0), 1.0);
        return;
    }

    if (r >= rOuter) {
        outColor = vec4(clamp(sampleBilinear(srcUV), 0.0, 1.0), 1.0);
        return;
    }

    vec3 spatial = sampleSgsr1Calm(srcUV, hp.sharpness, uvLo, uvHi);
    float rInner = rOuter * 0.80;
    if (r > rInner) {
        spatial = mix(spatial, sampleBilinear(srcUV), smoothstep(rInner, rOuter, r));
    }

    vec3 outRgb = stabilizeThinFeatures(spatial, eyeUV, srcUV, uvLo, uvHi, r, rOuter);
    outColor = vec4(clamp(outRgb, 0.0, 1.0), 1.0);
}
