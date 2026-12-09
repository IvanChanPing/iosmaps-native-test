// Purpose: canonical shared GL-camera to Vulkan clip conversion for flat/path families.
// Invocation: both vertex shaders. Contract: one Y flip and one depth remap; no style logic.
// Verification: exact camera and oriented real-GPU image matrix.
vec4 mapPosition(vec2 tile, mat4 camera, vec4 transform) {
    vec4 clipPosition = camera * vec4(tile * transform.xy + transform.zw, 0.0, 1.0);
    return vec4(clipPosition.x, -clipPosition.y, (clipPosition.z + clipPosition.w) * 0.5, clipPosition.w);
}
