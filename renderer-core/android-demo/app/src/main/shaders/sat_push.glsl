// Purpose: satellite quad ABI (GLES SatelliteTiles uniforms camera/tile/uv). Invocation: sat vertex shader.
// Contract: camera = the oriented GL pixel->clip matrix (TileGpuRenderer::cameraPx, centred logical px, y up);
// tile = (x, y, span, 0) top-left corner in those px; uv = (u, v, du, dv) ancestor crop. 96 bytes, vertex stage only.
// Verification: verify_vulkan_satellite against the GLES program strings.
layout(push_constant, std430) uniform SatPush { mat4 camera; vec4 tile; vec4 uv; } push;
