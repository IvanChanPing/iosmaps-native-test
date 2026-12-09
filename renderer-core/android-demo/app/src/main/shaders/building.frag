#version 450
#extension GL_GOOGLE_include_directive : require
#include "building_push.glsl"
// Purpose: same daVinciShader diffuse/cube/AO and flat-look equations as the GLES building owner.
// Invocation: building fragments; exact sky20Grey cube and frame-safe std140 lighting descriptor.
// Contract: zero material colour preserves packed vertex RGB; nonzero colour uses lighting,
// matching GLES palette resolution. Alpha remains1. Verification: real material/lighting cases.
#include "davinci_lighting.glsl"
layout(location=0) in vec3 vColour;
layout(location=1) in vec3 vNormal;
layout(location=2) in float vGroundDistance;
layout(location=0) out vec4 colour;
void main() {
    vec3 n = dot(vNormal,vNormal) > 0.0 ? normalize(vNormal) : vec3(0.0,0.0,1.0);
    vec3 lit = light.flatLook.x > 0.5 && light.directionEnabled.w != 0.0
        ? vec3(light.flatLook.y + light.flatLook.z * clamp(dot(light.directionEnabled.xyz,n),0.0,1.0))
        : daVinciLight(vNormal,vGroundDistance,p.drawLight.x);
    uint c = p.style.z;
    vec3 albedo = vec3(float((c >> 16) & 255u), float((c >> 8) & 255u), float(c & 255u)) / 255.0;
    colour = vec4(c != 0u ? albedo * lit : vColour, 1.0);
}
