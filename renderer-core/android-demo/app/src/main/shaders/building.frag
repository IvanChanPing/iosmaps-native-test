#version 450
#extension GL_GOOGLE_include_directive : require
#include "building_push.glsl"
// Purpose: same daVinciShader diffuse/cube/AO and flat-look equations as the GLES building owner.
// Invocation: building fragments; exact sky20Grey cube and frame-safe std140 lighting descriptor.
// Contract: zero material colour preserves packed vertex RGB; nonzero colour uses lighting,
// matching GLES palette resolution. Alpha remains1. Verification: real material/lighting cases.
layout(set=0, binding=0) uniform samplerCube ambientCube;
layout(std140, set=0, binding=1) uniform Lighting {
    vec4 directionEnabled;
    vec4 direct;
    vec4 ambient;
    vec4 sunAO;
    vec4 flatLook;
} light;
layout(location=0) in vec3 vColour;
layout(location=1) in vec3 vNormal;
layout(location=2) in float vGroundDistance;
layout(location=0) out vec4 colour;
vec3 daVinciLight(vec3 normal, float distanceFromGround) {
    if (light.directionEnabled.w == 0.0) return vec3(1.0);
    vec3 n = dot(normal,normal) > 0.0 ? normalize(normal) : vec3(0.0,0.0,1.0);
    vec3 rotated = vec3(light.sunAO.x*n.x-light.sunAO.y*n.y,
                        light.sunAO.y*n.x+light.sunAO.x*n.y,n.z);
    vec3 direct = light.direct.rgb * clamp(dot(light.directionEnabled.xyz,n),0.0,1.0);
    vec3 indirect = light.ambient.rgb * texture(ambientCube,rotated).rgb;
    float height = p.drawLight.x > 0.0 ? distanceFromGround/p.drawLight.x : 1.0;
    float ao = mix(1.0,0.5+0.5*clamp(n.z+height,0.0,1.0),light.sunAO.w);
    return direct + ao*indirect;
}
void main() {
    vec3 n = dot(vNormal,vNormal) > 0.0 ? normalize(vNormal) : vec3(0.0,0.0,1.0);
    vec3 lit = light.flatLook.x > 0.5 && light.directionEnabled.w != 0.0
        ? vec3(light.flatLook.y + light.flatLook.z * clamp(dot(light.directionEnabled.xyz,n),0.0,1.0))
        : daVinciLight(vNormal,vGroundDistance);
    uint c = p.style.z;
    vec3 albedo = vec3(float((c >> 16) & 255u), float((c >> 8) & 255u), float(c & 255u)) / 255.0;
    colour = vec4(c != 0u ? albedo * lit : vColour, 1.0);
}
