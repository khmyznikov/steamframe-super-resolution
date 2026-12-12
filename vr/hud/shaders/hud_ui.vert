#version 450
// Instanced SDF widget quads: each instance expands to 6 vertices covering its shape in pixel space.

layout(location = 0) in vec4 iRect;    // x, y, w, h (shape rect; capsule/arc: padded bbox)
layout(location = 1) in vec4 iUv;      // glyph uv rect | capsule endpoints | arc (cx, cy, r, halfThickness)
layout(location = 2) in vec4 iColor;   // straight-alpha sRGB colour (top colour for gradients)
layout(location = 3) in vec4 iColor2;  // bottom gradient colour | arc (a0, a1) radians
layout(location = 4) in vec4 iParams;  // kind, radius / pixelDistScale / halfThickness, stroke / glyphScale, softness / weight
layout(location = 5) in vec4 iClip;    // x0, y0, x1, y1

layout(push_constant) uniform Push { vec2 viewport; } pc;

layout(location = 0) out vec2 vPos;
layout(location = 1) out vec2 vUv;
layout(location = 2) flat out vec4 vRect;
layout(location = 3) flat out vec4 vShape;
layout(location = 4) flat out vec4 vColor;
layout(location = 5) flat out vec4 vColor2;
layout(location = 6) flat out vec4 vParams;
layout(location = 7) flat out vec4 vClip;

const vec2 kCorners[6] = vec2[](vec2(0, 0), vec2(1, 0), vec2(1, 1), vec2(0, 0), vec2(1, 1), vec2(0, 1));

void main() {
    vec2 corner = kCorners[gl_VertexIndex % 6];
    int kind = int(iParams.x + 0.5);
    float pad = (kind <= 1) ? (1.0 + iParams.w) : 0.0;
    vec2 pos = iRect.xy - vec2(pad) + corner * (iRect.zw + vec2(2.0 * pad));
    vPos = pos;
    vUv = mix(iUv.xy, iUv.zw, corner);
    vRect = iRect;
    vShape = iUv;
    vColor = iColor;
    vColor2 = iColor2;
    vParams = iParams;
    vClip = iClip;
    gl_Position = vec4(pos / pc.viewport * 2.0 - 1.0, 0.0, 1.0);
}
