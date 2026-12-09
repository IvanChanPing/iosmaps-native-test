#version 450
#extension GL_GOOGLE_include_directive : require
#include "sat_push.glsl"
// Purpose: SatelliteTiles' gl_VertexID unit quad (triangle strip, 4 vertices) under the shared map camera.
// Contract: same p/tex/position math as the GLES string; GL clip -> Vulkan clip once (y flip, z (z+w)/2).
// Verification: verify_vulkan_satellite against the GLES program.
layout(location=0) out vec2 tex;
void main() {
    vec2 p = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1));
    tex = push.uv.xy + p * push.uv.zw;
    vec4 c = push.camera * vec4(push.tile.xy + vec2(p.x, -p.y) * push.tile.z, 0.0, 1.0);
    gl_Position = vec4(c.x, -c.y, (c.z + c.w) * 0.5, c.w);
}
