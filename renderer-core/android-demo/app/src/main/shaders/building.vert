#version 450
#extension GL_GOOGLE_include_directive : require
#include "building_push.glsl"
// Purpose: preserve TileGpuRenderer building vertex equations for both packed layouts.
// Invocation: building triangle pipelines. Contract: integer16 inputs convert exactly to float;
// unused legacy terrain attributes are ignored. One Y flip/depth conversion follows the shared
// GL camera and surface pre-rotation. Verification: legacy/terrain/ground-relative host matrix.
layout(location=0) in ivec2 position;
layout(location=1) in uint relativeHeight;
layout(location=2) in vec4 vertexColour;
layout(location=3) in float absoluteHeight;
layout(location=4) in float baseHeight;
layout(location=5) in vec4 normal;
layout(location=0) out vec3 vColour;
layout(location=1) out vec3 vNormal;
layout(location=2) out float vGroundDistance;
void main() {
    bool terrain = p.style.x != 0u;
    float h = terrain ? absoluteHeight : float(relativeHeight);
    vec2 ndc = (vec2(position) / 16384.0) * p.transform.xy + p.transform.zw;
    float k = terrain ? h * p.height.x : min(h * p.height.x, 0.9);
    vColour = vertexColour.rgb;
    vNormal = terrain ? normal.xyz : vec3(0.0, 0.0, 1.0);
    vGroundDistance = h - (terrain ? baseHeight : 0.0);
    if (p.style.y != 0u) {
        if (vertexColour.a > 0.5) { gl_Position = vec4(0.0, 0.0, 1.5, 1.0); return; }
        k = float(relativeHeight) * p.height.z;
        vGroundDistance = float(relativeHeight) * p.height.w;
    }
    vec4 clip = p.camera * vec4(ndc, k * p.height.y, 1.0);
    // Feature-enabled pipelines perform the GL depth mapping in the viewport stage.
    float depth = p.style.w != 0u ? clip.z : (clip.z + clip.w) * 0.5;
    gl_Position = vec4(clip.x, -clip.y, depth, clip.w);
}
