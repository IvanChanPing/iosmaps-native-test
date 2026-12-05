#pragma once
#include <array>
#include <cmath>

namespace iosmaps {
// Purpose: one DaVinci diffuse/AO contract shared by building and ground shaders.
// Invocation: 3D draw uniforms; MAP never calls this lighting path. Contract:
// native light direction is (sin az cos alt, cos az cos alt, sin alt); sun-matrix
// rotates the normal by +az (SetupCommonDataTask 0x1b64ed3d8–0x1b64ed444).
// AO radius is supplied in the same tile units as distanceFromGround. Zero radius
// disables its distance ramp safely. Specular is not supplied without material
// specularity (key14; native setter 0x1b6da762c, getter 0x1b668d7d4). Both sample
// building parents and the crosswalk omit key14, so their default has no specular
// term. Verification: native assembly/Metal IR and real-material host tests.
struct DaVinciLighting {
    float azimuth = 270, altitude = 70;
    std::array<float, 3> direct{222.f/255,222.f/255,222.f/255};
    std::array<float, 3> ambient{180.f/255,180.f/255,180.f/255};
    float aoRadius = 0, aoIntensity = 0.5f;
    bool enabled = true, aoEnabled = true;
};
inline constexpr unsigned char sky20Grey[] = {
#include "sky20grey.inc"
};
inline constexpr const char* daVinciShader = R"(
uniform vec3 uLightDirection, uLightColour, uAmbientColour;
uniform vec2 uSunRotation, uGroundAO;
uniform int uLightingEnabled;
uniform highp samplerCube uAmbientCube;
vec3 daVinciLight(vec3 normal, float distanceFromGround) {
    if (uLightingEnabled == 0) return vec3(1.0);
    vec3 n = dot(normal,normal) > 0.0 ? normalize(normal) : vec3(0.0,0.0,1.0);
    vec3 rotated = vec3(uSunRotation.x*n.x-uSunRotation.y*n.y,
                        uSunRotation.y*n.x+uSunRotation.x*n.y,n.z);
    vec3 direct = uLightColour * clamp(dot(uLightDirection,n),0.0,1.0);
    vec3 indirect = uAmbientColour * texture(uAmbientCube,rotated).rgb;
    float height = uGroundAO.x > 0.0 ? distanceFromGround/uGroundAO.x : 1.0;
    float ao = mix(1.0,0.5+0.5*clamp(n.z+height,0.0,1.0),uGroundAO.y);
    return direct + ao*indirect;
}
)";
}
