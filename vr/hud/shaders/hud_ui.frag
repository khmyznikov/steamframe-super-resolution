#version 450
// Analytic anti-aliased SDF shapes + SDF font atlas. Coverage is computed in exact screen pixels, so
// every edge stays crisp at any panel scale without MSAA.

layout(location = 0) in vec2 vPos;
layout(location = 1) in vec2 vUv;
layout(location = 2) flat in vec4 vRect;
layout(location = 3) flat in vec4 vShape;
layout(location = 4) flat in vec4 vColor;
layout(location = 5) flat in vec4 vColor2;
layout(location = 6) flat in vec4 vParams;
layout(location = 7) flat in vec4 vClip;

layout(set = 0, binding = 0) uniform sampler2D uFont;

layout(location = 0) out vec4 oColor;

const int KIND_RRECT = 0;
const int KIND_RRECT_STROKE = 1;
const int KIND_GLYPH = 2;
const int KIND_CAPSULE = 3;
const int KIND_ARC = 4;

float sdRoundBox(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

float sdSegment(vec2 p, vec2 a, vec2 b) {
    vec2 pa = p - a;
    vec2 ba = b - a;
    float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-6), 0.0, 1.0);
    return length(pa - ba * h);
}

float coverage(float d, float soft) {
    return soft > 0.5 ? 1.0 - smoothstep(-soft, soft, d) : clamp(0.5 - d, 0.0, 1.0);
}

void main() {
    vec2 p = vPos;
    if (p.x < vClip.x || p.y < vClip.y || p.x > vClip.z || p.y > vClip.w) discard;

    int kind = int(vParams.x + 0.5);
    vec4 col = vColor;
    float a = 0.0;

    if (kind == KIND_RRECT || kind == KIND_RRECT_STROKE) {
        vec2 hb = vRect.zw * 0.5;
        vec2 c = vRect.xy + hb;
        float r = min(vParams.y, min(hb.x, hb.y));
        float d = sdRoundBox(p - c, hb, r);
        if (kind == KIND_RRECT_STROKE) {
            float w = vParams.z;
            d = abs(d + w * 0.5) - w * 0.5;
        } else {
            float t = clamp((p.y - vRect.y) / max(vRect.w, 1.0), 0.0, 1.0);
            col = mix(vColor, vColor2, t);
        }
        a = coverage(d, vParams.w);
    } else if (kind == KIND_GLYPH) {
        float s = texture(uFont, vUv).r * 255.0;
        // stb_truetype SDF: 128 = edge, `pixelDistScale` value units per atlas pixel.
        float atlasDist = (s - 128.0) / vParams.y;
        float screenDist = atlasDist * vParams.z + vParams.w;
        a = clamp(screenDist + 0.5, 0.0, 1.0);
    } else if (kind == KIND_CAPSULE) {
        float d = sdSegment(p, vShape.xy, vShape.zw) - vParams.y;
        a = clamp(0.5 - d, 0.0, 1.0);
    } else if (kind == KIND_ARC) {
        vec2 c = vShape.xy;
        float r = vShape.z;
        float ht = vShape.w;
        float a0 = vColor2.x;
        float a1 = vColor2.y;
        vec2 dp = p - c;
        float ang = atan(dp.y, dp.x);
        float rel = mod(ang - a0, 6.28318530718);
        float span = a1 - a0;
        float d;
        if (rel <= span || span >= 6.2831) {
            d = abs(length(dp) - r) - ht;
        } else {
            vec2 e0 = c + r * vec2(cos(a0), sin(a0));
            vec2 e1 = c + r * vec2(cos(a1), sin(a1));
            d = min(length(p - e0), length(p - e1)) - ht;
        }
        a = clamp(0.5 - d, 0.0, 1.0);
    }

    a *= col.a;
    if (a <= 0.0005) discard;
    oColor = vec4(col.rgb, a);
}
