#version 450
#extension GL_GOOGLE_include_directive : require
#include "path_push.glsl"
#include "map_position.glsl"
// Purpose: preserve compact expansion and smooth disk interpolation for full2D paths.
// Invocation: direct, winding, union and cover pipelines. Contract: exact source attributes,
// shared camera conversion, no packing changes. Verification: shader/real-data GPU checks.
layout(location=0) in vec2 position;
layout(location=1) in vec2 offset;
layout(location=2) in uint disk;
layout(location=0) out vec2 tile;
layout(location=1) out vec2 expansion;
layout(location=2) out float analyticDisk;
void main() {
    tile = position + offset * uintBitsToFloat(push.style.y);
    expansion = offset; analyticDisk = float(disk);
    gl_Position = mapPosition(tile,push.camera,push.transform);
}
