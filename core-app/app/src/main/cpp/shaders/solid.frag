#version 450
// Purpose: opaque source building colour; invocation: solid pass. Contract: depth resolves roof/wall occlusion.
// Verification: Actions shader compilation and3D tour; no synthetic textures or additional map data.
layout(location=0) in vec4 faceColor;
layout(location=0) out vec4 outColor;
// Purpose: retain the visible building's fade at the same depth-tested pixels as its colour.
// Invocation: grouped solid pass; direct pipeline ignores location1. Verification: shaders and GPU group test.
layout(location=1) in float tileOpacity;
layout(location=1) out vec4 outOpacity;
void main() { outColor=faceColor;outOpacity=vec4(tileOpacity,0.0,0.0,faceColor.a); }
