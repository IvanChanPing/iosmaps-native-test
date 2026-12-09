// Purpose: exact128byte C++ VulkanBuildingPush layout. Invocation: both building stages.
// Contract: GLSL450 std430 push layout; no implicit oversized lighting arrays.
// Verification: glslc/spirv-val, member offsets and real building pixel comparisons.
layout(push_constant) uniform BuildingPush {
    mat4 camera;
    vec4 transform;
    vec4 height;
    uvec4 style;
    vec4 drawLight; // x: per-tile AO radius, resolved before command recording
} p;
