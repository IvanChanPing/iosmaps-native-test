#version 450
// Purpose: sample the same physical framebuffer pixel in the separate fade layer.
// Invocation: screen-space composite. Contract: unit square, matching Vulkan image/UV origin;
// map-camera Y conversion already happened while painting. Verification: rotated fade images.
layout(location=0) in vec2 position;
layout(location=0) out vec2 uv;
void main() { uv = position; gl_Position = vec4(position*2.0-1.0,0.0,1.0); }
