#version 450
#extension GL_GOOGLE_include_directive : require
#include "flat_push.glsl"
// Purpose: port the exact TileGpuRenderer flat geometry transform to Vulkan.
// Invocation: opaque triangle fill/indexed stroke pipeline. Contract: one Y flip and
// GL -1..1 depth to Vulkan 0..1 conversion, preserving local XY/offset interpolation.
// Verification: offline SPIR-V checks and real-data flat/pitch/bearing readback.
layout(location = 0) in vec2 position;
layout(location = 1) in vec2 offset;
layout(location = 2) in uint disk;
layout(location = 0) out vec2 tile;
layout(location = 1) out vec2 expansion;
layout(location = 2) flat out uint analyticDisk;
void main() {
    tile = position + offset * push.parameters.x;
    expansion = offset;
    analyticDisk = disk;
    vec4 clipPosition = push.camera * vec4(tile * push.transform.xy + push.transform.zw, 0.0, 1.0);
    gl_Position = vec4(clipPosition.x, -clipPosition.y, (clipPosition.z + clipPosition.w) * 0.5, clipPosition.w);
}
