#version 450
#extension GL_GOOGLE_include_directive : require
#include "tree_push.glsl"
// Purpose: TileGpuRenderer tree fragment unchanged: textured parts = DvMt atlas texel x (material colour x our light);
// untextured parts or no ASTC support = material colour x light. Opaque, no blending.
// Verification: verify_vulkan_tree textured/untextured cases against GLES drawTrees.
layout(set=0, binding=0) uniform sampler2D atlas;
layout(location=0) in vec3 vColour;
layout(location=1) in vec2 vUV;
layout(location=2) in float vTex;
layout(location=0) out vec4 colour;
void main() {
    colour = (vTex * p.draw.z > 0.5) ? vec4(texture(atlas, vUV).rgb * vColour, 1.0) : vec4(vColour, 1.0);
}
