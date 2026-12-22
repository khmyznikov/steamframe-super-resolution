#version 450
// Minimal fullscreen triangle vertex shader matching vrcompositor's DrawSceneFoveated interface
// (location 0 = inUv, location 1 = inAlpha radial foveal weight, location 2 = flat inTexIndex)
// used exclusively by vr/tests/compositor_layer_test.cpp.

layout(location = 0) noperspective out vec2  outUv;
layout(location = 1) noperspective out float outAlpha;
layout(location = 2) flat          out uint  outTexIndex;

void main() {
    vec2 pos = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    outUv = pos;
    // Linearly sweeps inAlpha = u + v: [0.06..0.14] near top-left corner triggers HUD contour,
    // and >= 1.0 across (96,32) + diagonal [64..127] gives 100% opaque SRC_ALPHA!
    outAlpha = pos.x + pos.y;
    outTexIndex = 0u;
    gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}
