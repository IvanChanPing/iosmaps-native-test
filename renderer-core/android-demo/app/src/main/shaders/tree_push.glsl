// Purpose: exact 112-byte C++ VulkanTreePush layout (Step 7d, Claude 2026-12-10). Invocation: both tree stages.
// Contract: GLSL450 std430 push layout; draw = (lift, camera distance, textured 0/1, height mode 0 legacy clamp /
// 1 ground-relative / 2 absolute base), light = (ambient, sun, depth clip-control 0/1, unused).
// Verification: glslc/spirv-val, C++ static_assert offsets, verify_vulkan_tree real-model pixels.
layout(push_constant) uniform TreePush {
    mat4 camera;
    vec4 transform;
    vec4 draw;
    vec4 light;
} p;
