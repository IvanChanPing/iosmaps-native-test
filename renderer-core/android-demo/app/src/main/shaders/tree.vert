#version 450
#extension GL_GOOGLE_include_directive : require
#include "tree_push.glsl"
// Purpose: TileGpuRenderer::ensureTreeProgram vertex equations unchanged (iOS 3D trees, instanced library models).
// Invocation: tree pipeline, binding 0 = 28-byte mesh vertices, binding 1 = 28-byte instances (per instance).
// Contract: yaw rotation + per-axis scale in tile units, height k from the pass lift, our fixed light (ambient + Lambert
// toward (-0.35, 0.45, 0.82)), then the shared GL camera with one Y flip and one depth remap (or the clip-control viewport).
// Verification: verify_vulkan_tree against the unchanged GLES drawTrees on real DVas models and Central Park instances.
layout(location=0) in vec3 aPos;      // model units, z up
layout(location=1) in vec4 aNormal;   // snorm8, w = textured flag
layout(location=2) in vec4 aColour;   // unorm8 rgb
layout(location=3) in vec2 iXY;       // tile units, y up
layout(location=4) in vec4 iYawScale; // yaw radians, sx, sy, sz (tile units)
layout(location=5) in vec2 aUV;       // atlas uv (TreeAssets.atlas)
layout(location=6) in float iZ;       // source absolute base, tile units
layout(location=0) out vec3 vColour;
layout(location=1) out vec2 vUV;
layout(location=2) out float vTex;
void main() {
    float c = cos(iYawScale.x), s = sin(iYawScale.x);
    vec2 q = aPos.xy * iYawScale.yz;
    vec2 tile = iXY + vec2(c * q.x - s * q.y, s * q.x + c * q.y);
    vec2 ndc = tile * p.transform.xy + p.transform.zw;
    int terrain = int(p.draw.w + 0.5);
    float base = terrain == 2 ? iZ : 0.0;
    float k = terrain != 0 ? (base + aPos.z * iYawScale.w) * p.draw.x : min(aPos.z * iYawScale.w * p.draw.x, 0.9);
    vec3 n = normalize(vec3(c * aNormal.x - s * aNormal.y, s * aNormal.x + c * aNormal.y, aNormal.z));
    float light = p.light.x + p.light.y * max(dot(n, normalize(vec3(-0.35, 0.45, 0.82))), 0.0);
    vColour = aColour.rgb * light;
    vUV = aUV; vTex = aNormal.w;
    vec4 clip = p.camera * vec4(ndc, k * p.draw.y, 1.0);
    float depth = p.light.z != 0.0 ? clip.z : (clip.z + clip.w) * 0.5;
    gl_Position = vec4(clip.x, -clip.y, depth, clip.w);
}
