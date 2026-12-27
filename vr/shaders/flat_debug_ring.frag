#version 450
// SteamVR Theater Eye-Tracked Foveated Rendering — Live Eye-Sight Debug Overlay (`Foveal HUD`)
// Draws a crisp 2.5px anti-aliased contour matching the exact 3D angular 1x1 foveal boundary
// (plus subtle gaze reticle dot & optional 2x2->4x4 outer boundary; dashed amber if gaze lost).

layout(set = 0, binding = 0, std140) uniform DebugRingBlock {
    vec4 uResAndCos;      // .x = invW, .y = invH, .z = cosFovea, .w = cosMid
    vec4 uGazeAndMode;    // .xy = gazeUV, .z = stateMode (0=off, 1=eyetrack, 2=fixed, 3=no_eye), .w = showMidRing
    vec4 uBaseMinusEye;   // .xyz = screenOrigin - eyeOrigin, .w = foveaRadNormH
    vec4 uAxisU;          // .xyz = screenAxisU, .w = midRadNormH
    vec4 uAxisV;          // .xyz = screenAxisV, .w = aspect (W/H)
    vec4 uGazeDir;        // .xyz = gazeDirection (unit), .w = reserved
} ubo;

layout(location = 0) out vec4 outColor;

void main() {
    float mode = ubo.uGazeAndMode.z;
    if (mode < 0.5) discard;

    vec2 uv = gl_FragCoord.xy * ubo.uResAndCos.xy;
    float alpha = 0.0;
    vec3 col = vec3(0.16, 0.94, 1.00);  // SRL signature cyan

    if (mode < 1.5) {
        // Mode 1: Live 3D eye-tracked angular cone intersection on Theater screen
        vec3 q = ubo.uBaseMinusEye.xyz + uv.x * ubo.uAxisU.xyz + uv.y * ubo.uAxisV.xyz;
        float cosAng = clamp(dot(q, ubo.uGazeDir.xyz) * inversesqrt(max(dot(q, q), 1e-8)), -1.0, 1.0);
        float ang = acos(cosAng);
        float fovAng = acos(clamp(ubo.uResAndCos.z, -1.0, 1.0));
        float dFov = abs(ang - fovAng);
        float wFov = max(fwidth(ang), 1e-4);
        float ring1 = 1.0 - smoothstep(1.35 * wFov, 2.65 * wFov, dFov);
        alpha = ring1 * 0.88;

        // Center pupil reticle dot (4.5 px radius with dark halo for contrast on bright scenes)
        vec2 dPx = (uv - ubo.uGazeAndMode.xy) / max(ubo.uResAndCos.xy, vec2(1e-6));
        float rPx = length(dPx);
        if (rPx < 6.5) {
            float dotCore = 1.0 - smoothstep(3.2, 4.6, rPx);
            float dotHalo = (1.0 - smoothstep(4.6, 6.4, rPx)) * (1.0 - dotCore);
            vec3 dotCol = mix(vec3(0.02, 0.06, 0.10), vec3(0.16, 0.94, 1.00), dotCore);
            float dotA = max(dotCore * 0.92, dotHalo * 0.65);
            col = mix(col, dotCol, step(alpha, dotA));
            alpha = max(alpha, dotA);
        }

        // Optional 2x2 -> 4x4 outer boundary in subtle SRL magenta
        if (ubo.uGazeAndMode.w > 0.5) {
            float midAng = acos(clamp(ubo.uResAndCos.w, -1.0, 1.0));
            float dMid = abs(ang - midAng);
            float ring2 = (1.0 - smoothstep(0.95 * wFov, 2.05 * wFov, dMid)) * 0.52;
            if (ring2 > alpha) {
                col = vec3(1.00, 0.28, 0.86);
                alpha = ring2;
            }
        }
    } else {
        // Mode 2 (Fixed center test) or Mode 3 (Eye tracking unavailable -> dashed amber 1x1 indicator)
        vec2 p = vec2((uv.x - 0.5) * ubo.uAxisV.w, uv.y - 0.5);
        float r = length(p);
        float wr = max(fwidth(r), 1e-4);
        float d1 = abs(r - ubo.uBaseMinusEye.w);
        float ring1 = 1.0 - smoothstep(1.25 * wr, 2.50 * wr, d1);
        if (mode > 2.5) {
            // Dashed amber ring so user immediately sees gaze is unavailable (rendering 1x1)
            float dash = step(0.0, sin(atan(p.y, p.x) * 16.0));
            col = vec3(1.00, 0.68, 0.15);
            alpha = ring1 * dash * 0.78;
        } else {
            col = vec3(0.20, 0.88, 0.96);
            alpha = ring1 * 0.82;
            if (ubo.uGazeAndMode.w > 0.5) {
                float d2 = abs(r - ubo.uAxisU.w);
                float ring2 = (1.0 - smoothstep(0.95 * wr, 2.05 * wr, d2)) * 0.50;
                if (ring2 > alpha) {
                    col = vec3(1.00, 0.28, 0.86);
                    alpha = ring2;
                }
            }
        }
    }

    if (alpha < 0.01) discard;
    outColor = vec4(col, alpha);
}
