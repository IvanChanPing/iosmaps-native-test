// Purpose: shared128-byte stripe/ARGB path ABI. Invocation: both path shader stages.
// Contract: offsets0/64/80/96/112 match VulkanPathPush; style=ARGB/radius-bits/cover/reserved.
// Verification: SPIR-V validation/member offsets and real-data images.
layout(push_constant, std430) uniform PathPush {
    mat4 camera;
    vec4 transform;
    vec4 clip;
    vec4 stripe;
    uvec4 style;
} push;
