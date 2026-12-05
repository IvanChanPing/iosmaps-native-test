#pragma once
#include <array>
#include <algorithm>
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
    float lowAltitudeStart = .1f, lowAltitudeSpan = .1f, lowAltitudeScale = 10;
    bool enabled = true, aoEnabled = true;
};
// Purpose: reproduce the mode-2 shadow attachment rule and receiver arithmetic.
// Invocation: 3D shadow setup and host probes; MAP has no caller.
// Contract: truncate before float32 scaling, ceil before power-of-two rounding;
// distance fade is additive and affects direct light only. All coefficients are
// supplied by live rules at the renderer boundary. Verification: host math probe.
inline int daVinciShadowSize(int width, int height, float scale = .25f, float modeScale = 2.f/3.f) {
    auto axis = [=](int value) {
        unsigned required = static_cast<unsigned>(std::ceil(std::trunc(value * scale) * modeScale));
        unsigned size = 1;
        while (size < required && size < (1u << 30)) size <<= 1;
        return static_cast<int>(size);
    };
    return std::max(axis(width), axis(height));
}
inline float daVinciShadowFactor(float depth, float sample, float intensity, float distance,
                                 float range, float exponent = -50, float start = 1.5f, float span = .5f) {
    const auto clamp = [](float x) { return std::max(0.f, std::min(1.f, x)); };
    const float e = clamp(std::exp(exponent * (depth-sample)));
    const float fade = range > 0 && span > 0 ? clamp((distance-start*range)/(span*range)) : 0;
    return clamp(1-intensity+intensity*e+fade*(1-intensity));
}
inline constexpr unsigned char sky20Grey[] = {
#include "sky20grey.inc"
};
// Purpose: shared planar shadow projection for the producer and its receivers.
// Invocation: 3D vertex programs only. Contract: world units are flat screen pixels;
// GLES bottom-origin texture coordinates replace Metal's top-origin Y flip on BOTH
// sides. Orthographic projected Z is kept in [0,1], with no receiver depth bias.
// Verification: host GLES pass; native half rounding is not reproduced by highp.
inline constexpr const char* daVinciShadowVertex = R"(
uniform mat4 uShadowMatrix;
uniform vec2 uWorldScale;
uniform vec3 uShadowEye;
uniform highp int uShadowPass;
out highp vec3 vShadow;
out highp float vCameraDistance;
vec4 shadowPosition(vec4 world, vec4 cameraClip) {
    vec3 p = vec3(world.xy*uWorldScale,world.z);
    vShadow = (uShadowMatrix*vec4(p,1.0)).xyz;
    vCameraDistance = length(p-uShadowEye);
    return uShadowPass != 0 ? vec4(vShadow.xy,2.0*vShadow.z-1.0,1.0) : cameraClip;
}
)";
inline constexpr const char* daVinciShadowFragment = R"(
uniform highp sampler2D uShadowTexture;
uniform vec4 uShadowStyle;
uniform float uShadowExponent;
uniform highp int uShadowPass;
in highp vec3 vShadow;
in highp float vCameraDistance;
float shadowFactor() {
    if (uShadowStyle.x <= 0.0) return 1.0;
    vec2 uv = vShadow.xy*0.5+0.5;
    if (any(lessThan(uv,vec2(0.0))) || any(greaterThan(uv,vec2(1.0)))) return 1.0;
    float e = clamp(exp(uShadowExponent*(vShadow.z-texture(uShadowTexture,uv).r)),0.0,1.0);
    float f = clamp((vCameraDistance-uShadowStyle.z)/uShadowStyle.w,0.0,1.0);
    return clamp(mix(1.0,e,uShadowStyle.x)+f*(1.0-uShadowStyle.x),0.0,1.0);
}
)";
// Purpose: evaluate native direct and cube indirect light at each vertex.
// Invocation: building/ground vertex shaders. Contract: perspective interpolation
// carries both contributions; fragment AO uses interpolated normal Z without
// renormalization. No specular term exists for the selected black day light.
// Verification: real-tile GLES and cardinal-face host calculations.
inline constexpr const char* daVinciVertexShader = R"(
uniform vec3 uLightDirection, uLightColour, uAmbientColour;
uniform vec2 uSunRotation;
uniform highp int uLightingEnabled;
uniform highp samplerCube uAmbientCube;
out highp vec3 vDirect, vIndirect;
vec3 daVinciVertex(vec3 normal) {
    vec3 n = dot(normal,normal) > 0.0 ? normalize(normal) : vec3(0.0,0.0,1.0);
    vec3 rotated = vec3(uSunRotation.x*n.x-uSunRotation.y*n.y,
                        uSunRotation.y*n.x+uSunRotation.x*n.y,n.z);
    vDirect = uLightColour * clamp(dot(uLightDirection,n),0.0,1.0);
    vIndirect = uAmbientColour * textureLod(uAmbientCube,rotated,0.0).rgb;
    return n;
}
)";
inline constexpr const char* daVinciShader = R"(
uniform vec2 uGroundAO;
uniform highp int uLightingEnabled;
in highp vec3 vDirect, vIndirect;
vec3 daVinciLight(vec3 normal, float distanceFromGround) {
    if (uLightingEnabled == 0) return vec3(1.0);
    float height = uGroundAO.x > 0.0 ? distanceFromGround/uGroundAO.x : 1.0;
    float ao = mix(1.0,0.5+0.5*clamp(normal.z+height,0.0,1.0),uGroundAO.y);
    return shadowFactor()*vDirect + ao*vIndirect;
}
)";
}
