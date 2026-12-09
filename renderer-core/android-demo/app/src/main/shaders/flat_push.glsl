// Purpose: shared 128-byte opaque-pass ABI; Invocation: both offline Vulkan stages.
// Contract: matches VulkanFlatPush static offsets; no implicit uniforms or bindings.
// Verification: spirv-val and SPIR-V member-offset inspection.
layout(push_constant, std430) uniform FlatPush {
    mat4 camera;
    vec4 transform;
    vec4 clip;
    vec4 colour;
    vec4 parameters;
} push;
