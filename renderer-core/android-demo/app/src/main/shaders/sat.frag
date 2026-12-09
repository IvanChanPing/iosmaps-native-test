#version 450
// Purpose: SatelliteTiles' opaque raster colour: sampled RGB, alpha one (no CLUT, fade or alpha inversion).
// Verification: verify_vulkan_satellite against the GLES program.
layout(set=0, binding=0) uniform sampler2D image;
layout(location=0) in vec2 tex;
layout(location=0) out vec4 colour;
void main() { colour = vec4(texture(image, tex).rgb, 1.0); }
