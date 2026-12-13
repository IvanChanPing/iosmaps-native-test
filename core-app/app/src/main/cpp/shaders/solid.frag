#version 450
// Purpose: opaque source building colour; invocation: solid pass. Contract: depth resolves roof/wall occlusion.
// Verification: Actions shader compilation and3D tour; no synthetic textures or additional map data.
layout(location=0) in vec4 faceColor;
layout(location=0) out vec4 outColor;
void main() { outColor=faceColor; }
