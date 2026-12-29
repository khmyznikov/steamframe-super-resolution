#version 450
// Minimal fullscreen triangle vertex shader matching vrcompositor's DrawOverlays fsharp_2d interface
// (location 0 = perspective outUv, scaled to [0..0.2]^2 so a 640x360 source texture magnifies ~2x across 256x256).

layout(location = 0) out vec2 outUv;

void main() {
    vec2 pos = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    outUv = pos * 0.2;
    gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}
