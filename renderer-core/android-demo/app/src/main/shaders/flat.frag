#version 450
#extension GL_GOOGLE_include_directive : require
#include "flat_push.glsl"
// Purpose: preserve source-local clipping, analytic round disks and opaque colour.
// Invocation: first flat Vulkan pipeline, without translucent/stencil/stripe modes.
// Contract: UNORM output with no extra gamma conversion. Verification: shader validation
// and matching real-data GLES/Vulkan pixel samples; full map layers belong to later gates.
layout(location = 0) in vec2 tile;
layout(location = 1) in vec2 expansion;
layout(location = 2) flat in uint analyticDisk;
layout(location = 0) out vec4 colour;
void main() {
    if (tile.x < push.clip.x || tile.y < push.clip.y || tile.x >= push.clip.z || tile.y >= push.clip.w) discard;
    if (analyticDisk != 0 && dot(expansion, expansion) > 1.0) discard;
    colour = push.colour;
}
