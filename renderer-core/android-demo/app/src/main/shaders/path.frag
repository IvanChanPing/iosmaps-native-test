#version 450
#extension GL_GOOGLE_include_directive : require
#include "path_push.glsl"
// Purpose: preserve source-local clip, round disks and affine crosswalk stripe coverage.
// Invocation: all2D path modes. Contract: stripe only on direct/cover, never stencil mask;
// unpack full ARGB exactly once with no gamma conversion. Verification: real GLES comparison.
layout(location=0) in vec2 tile;
layout(location=1) in vec2 expansion;
layout(location=2) in float analyticDisk;
layout(location=0) out vec4 colour;
void main() {
    if (tile.x < push.clip.x || tile.y < push.clip.y || tile.x >= push.clip.z || tile.y >= push.clip.w) discard;
    if (analyticDisk > 0.5 && dot(expansion,expansion) > 1.0) discard;
    if (push.style.z != 0 && push.stripe.w != 0.0 && fract(dot(tile,push.stripe.xy)+push.stripe.z) >= 0.5) discard;
    colour = unpackUnorm4x8(push.style.x).bgra;
}
