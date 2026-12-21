#version 450
// Adreno 750 Turnip Zero-Copy SGSR v2 Pass 2B (GMEM single-attachment composite into GetSubmitTexture):
//   kFoveaStage == 0: Ultra-low-GPR fullscreen 1-tap peripheral bilinear into on-chip GMEM SRAM
//   kFoveaStage == 1: Scissored foveal 10-bit perceptual history composite + non-polluting HUD overlay

layout(constant_id = 0) const int kFoveaStage = 0;

layout(set = 0, binding = 0) uniform sampler2D uInputColor;
layout(set = 0, binding = 1) uniform sampler2D uCurHistory;

layout(location = 0) out vec4 outDisplayColor;

layout(push_constant) uniform Sgsr2CompositePush {
    int   texW;
    int   texH;
    int   subX;
    int   subY;
    int   subW;
    int   subH;
    int   outW;
    int   outH;
    float jitterX;
    float jitterY;
    int   modeFlags;     // bit 4 (16): hud | bit 9 (512): isSplit | bit 11 (2048): srgbOut | bit 14 (16384): eyeTracked
    float roiHalfTan;
    float tanL;
    float tanR;
    float tanY0;
    float tanY1;
    float r00; float r01; float r02;
    float r10; float r11; float r12;
    float r20; float r21; float r22;
    float gazeHeadTanX;
    float gazeHeadTanY;
} pc;

vec3 fromPercep(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return ((pc.modeFlags & 2048) != 0) ? (c * c) : c;
}

vec2 computeHeadTan(vec2 hruv) {
    vec3 dEye = vec3(mix(pc.tanL, pc.tanR, hruv.x), mix(pc.tanY0, pc.tanY1, hruv.y), -1.0);
    vec3 dHead = vec3(
        dot(vec3(pc.r00, pc.r01, pc.r02), dEye),
        dot(vec3(pc.r10, pc.r11, pc.r12), dEye),
        dot(vec3(pc.r20, pc.r21, pc.r22), dEye)
    );
    return dHead.xy / max(-dHead.z, 1e-4);
}

void main() {
    vec2 outputSize = vec2(float(pc.outW), float(pc.outH));
    vec2 hruv = gl_FragCoord.xy / outputSize;
    bool hudOn   = (pc.modeFlags & 16) != 0;
    bool isSplit = (pc.modeFlags & 512) != 0;

    if (kFoveaStage == 0) {
        if (hudOn && isSplit) {
            vec2 headTan = computeHeadTan(hruv);
            if (abs(headTan.x) <= 0.0025) {
                outDisplayColor = vec4(fromPercep(vec3(0.15, 0.95, 0.55)), 1.0);
                return;
            }
        }
        vec2 renderSize = vec2(float(pc.subW), float(pc.subH));
        vec2 eyeUv = clamp(hruv + vec2(pc.jitterX, pc.jitterY) / renderSize, vec2(0.0), vec2(1.0));
        vec2 invTex = 1.0 / vec2(float(pc.texW), float(pc.texH));
        vec2 uvLo = (vec2(float(pc.subX), float(pc.subY)) + vec2(0.5)) * invTex;
        vec2 uvHi = (vec2(float(pc.subX + pc.subW), float(pc.subY + pc.subH)) - vec2(0.5)) * invTex;
        vec2 srcUv = clamp((vec2(float(pc.subX), float(pc.subY)) + eyeUv * renderSize) * invTex, uvLo, uvHi);
        outDisplayColor = vec4(textureLod(uInputColor, srcUv, 0.0).rgb, 1.0);
        return;
    }

    if (hudOn) {
        vec2 headTan = computeHeadTan(hruv);
        vec2 gazeDelta = headTan - vec2(pc.gazeHeadTanX, pc.gazeHeadTanY);
        float r = length(gazeDelta);
        float rOuter = pc.roiHalfTan * 1.24;
        if (isSplit && abs(headTan.x) <= 0.0025) {
            outDisplayColor = vec4(fromPercep(vec3(0.15, 0.95, 0.55)), 1.0);
            return;
        }
        if (rOuter > 0.0 && abs(r - rOuter) <= 0.0055) {
            outDisplayColor = vec4(fromPercep(vec3(0.15, 0.85, 1.00)), 1.0);
            return;
        }
        if ((pc.modeFlags & 16384) != 0) {
            bool gazeRing = abs(r - 0.035) <= 0.0022;
            bool gazeTick = (abs(gazeDelta.x) <= 0.0018 && abs(gazeDelta.y) >= 0.035 && abs(gazeDelta.y) <= 0.052) ||
                            (abs(gazeDelta.y) <= 0.0018 && abs(gazeDelta.x) >= 0.035 && abs(gazeDelta.x) <= 0.052);
            if (gazeRing || gazeTick) {
                outDisplayColor = vec4(fromPercep(vec3(0.20, 1.00, 0.45)), 1.0);
                return;
            }
        }
    }

    vec3 percep = texelFetch(uCurHistory, ivec2(gl_FragCoord.xy), 0).rgb;
    outDisplayColor = vec4(fromPercep(percep), 1.0);
}
