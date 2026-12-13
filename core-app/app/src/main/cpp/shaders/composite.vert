#version 450
// Purpose: cover the existing physical framebuffer without new geometry buffers or a second rotation.
// Invocation: completed tile-cohort composition. Contract: one full-screen triangle; fragment uses pixel coordinates.
// Verification: host Vulkan clip/extent pixel checks; Android surface rotation retains physicalScissor ownership.
void main() {
    vec2 p=vec2((gl_VertexIndex<<1)&2,gl_VertexIndex&2);
    gl_Position=vec4(p*2.0-1.0,0.0,1.0);
}
