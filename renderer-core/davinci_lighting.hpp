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
    bool fogEnabled = false;
    // Purpose: overall light exposure. <0 = auto (an upward face shows exactly its albedo,
    // never brighter); 1 = raw iOS sum (can exceed 1 and clip to white). Live key
    // TESTAPP_LIGHT_EXPOSURE (user 2026-12-05: buildings light but not pure white, roads visible).
    float exposure = 1;
    float fogRangeK = 1.0309277772903442f;
    float worldMetresPerPixel=1;
    std::array<float,3> skyTop{}, skyBottom{};
};
// Purpose: native flat-plane ground/far-clip boundary and forward-depth fog range.
// Invocation: 3D receiver uniforms and host camera probes. Contract: consistent
// near/far/eye units; pitch from nadir, zero pitch is the off limiting case.
// Verification: sol.md final arithmetic; GLES depth is already forward [0,1].
inline float daVinciFogBoundary(float pitch, float verticalFov, float farPlane, float eyeHeight) {
    if (pitch == 0) return INFINITY;
    return .5f+(farPlane*std::cos(pitch)-eyeHeight)/(2*farPlane*std::sin(pitch)*std::tan(verticalFov*.5f));
}
inline float daVinciFogStart(float nearPlane, float farPlane, float k) {
    return (k/farPlane-1/nearPlane)/(1/farPlane-1/nearPlane);
}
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
// Purpose: resolve DaVinciLighting::exposure. Auto = 1/max channel of the lit sum on an
// upward face (direct*lowAltitude*sin(alt) + ambient*cube top centre), capped at 1 so it
// only prevents blow-out and never brightens. Same face-4 centre texels as the CPU oracle.
inline float daVinciExposure(const DaVinciLighting& l) {
    if (l.exposure >= 0) return l.exposure;
    const float alt = l.altitude * 0.017453292519943295f;
    const float att = l.lowAltitudeScale*std::clamp(alt-l.lowAltitudeStart,0.f,l.lowAltitudeSpan);
    float peak = 0;
    for (int k = 0; k < 3; k++) {
        float cube = 0; for (int y : {3,4}) for (int x : {3,4}) cube += sky20Grey[4*256+(y*8+x)*4+k]/(4.f*255);
        peak = std::max(peak, l.direct[k]*att*std::max(0.f,std::sin(alt)) + l.ambient[k]*cube);
    }
    return peak > 1 ? 1/peak : 1;
}
// Purpose: shared planar shadow projection for the producer and its receivers.
// Invocation: 3D vertex programs only. Contract: world units are flat screen pixels;
// GLES bottom-origin texture coordinates replace Metal's top-origin Y flip on BOTH
// sides. Orthographic projected Z is kept in [0,1], with no receiver depth bias.
// Verification: host GLES pass and explicit half boundaries. Camera distance and
// fade styles convert back to native Mercator metres before binary16 rounding.
inline constexpr const char* daVinciShadowVertex = R"(
uniform mat4 uShadowMatrix;
uniform vec2 uWorldScale;
uniform vec3 uShadowEye;
uniform highp int uShadowPass;
uniform highp float uCameraFar;
uniform highp float uShadowMetric;
out highp vec3 vShadow;
out highp vec2 vShadowUV;
out highp float vCameraDistance;
out highp float vLinearDepth;
vec4 shadowPosition(vec4 world, vec4 cameraClip) {
    // Producer specialization: no receiver coordinates, distance or lighting.
    vLinearDepth = cameraClip.w/uCameraFar;
    if(uShadowPass==2){vShadow=vec3(0);vShadowUV=vec2(0);vCameraDistance=0.0;return cameraClip;}
    vec3 p = vec3(world.xy*uWorldScale,world.z);
    vShadow = (uShadowMatrix*vec4(p,1.0)).xyz;
    if(uShadowPass==1){vShadowUV=vec2(0);vCameraDistance=0.0;return vec4(vShadow.xy,2.0*vShadow.z-1.0,1.0);}
    vec2 nativeUV=unpackHalf2x16(packHalf2x16(vec2(vShadow.x*.5+.5,1.0-(vShadow.y*.5+.5))));
    vShadowUV=vec2(nativeUV.x,1.0-nativeUV.y);
    vCameraDistance = unpackHalf2x16(packHalf2x16(vec2(length(p-uShadowEye)*uShadowMetric,0))).x;
    return cameraClip;
}
)";
inline constexpr const char* daVinciShadowFragment = R"(
uniform highp sampler2D uShadowTexture;
uniform vec4 uShadowStyle;
uniform float uShadowExponent;
uniform highp int uShadowPass;
in highp vec3 vShadow;
in highp vec2 vShadowUV;
in highp float vCameraDistance;
in highp float vLinearDepth;
float shadowFactor() {
    if (uShadowStyle.x <= 0.0) return 1.0;
    vec2 uv = vShadowUV;
    if (any(lessThan(uv,vec2(0.0))) || any(greaterThan(uv,vec2(1.0)))) return 1.0;
    float depth=unpackHalf2x16(packHalf2x16(vec2(vShadow.z,0))).x;
    float exponent=unpackHalf2x16(packHalf2x16(vec2(uShadowExponent,0))).x;
    float e = clamp(exp(exponent*(depth-texture(uShadowTexture,uv).r)),0.0,1.0);
    float f = uShadowStyle.w>0.0?clamp((vCameraDistance-uShadowStyle.z)/uShadowStyle.w,0.0,1.0):0.0;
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
    if(uLightingEnabled==0){vDirect=vec3(0);vIndirect=vec3(0);return n;}
    vec3 rotated = vec3(uSunRotation.x*n.x-uSunRotation.y*n.y,
                        uSunRotation.y*n.x+uSunRotation.x*n.y,n.z);
    vDirect = uLightColour * clamp(dot(uLightDirection,n),0.0,1.0);
    vIndirect = uAmbientColour * textureLod(uAmbientCube,rotated,0.0).rgb;
    return n;
}
)";
inline constexpr const char* daVinciShader = R"(
uniform vec2 uGroundAO;
uniform highp sampler2D uSSAO;
uniform highp vec2 uRenderSize;
uniform highp vec3 uSSAOTint;
uniform highp float uMaterialSSAO;
uniform highp int uSSAOEnabled;
uniform highp vec3 uFog; // boundary height (top-origin), forward-depth z, target height
uniform highp vec3 uSkyTop, uSkyBottom;
uniform highp int uLightingEnabled;
uniform highp float uExposure;
in highp vec3 vDirect, vIndirect;
float dvHalf(float x) { return unpackHalf2x16(packHalf2x16(vec2(x,0))).x; }
vec3 dvHalf3(vec3 x) { return vec3(unpackHalf2x16(packHalf2x16(x.xy)),dvHalf(x.z)); }
// Purpose: fog after albedo/light, preserving alpha; no planar atmosphere term.
// Invocation: ground/building fragment only. Contract: convert GLES Y to top-origin;
// disabled boundary is zero. Verification: host GLES and camera range probes.
vec4 daVinciFog(vec4 lit) {
    if (uFog.x <= 0.0) return lit;
    float sky = clamp(dvHalf(dvHalf(uFog.z-gl_FragCoord.y)/dvHalf(dvHalf(uFog.x)*dvHalf(uFog.z))),0.0,1.0);
    float z=dvHalf(uFog.y);
    float amount = dvHalf(clamp((1.0+z)*gl_FragCoord.z-z,0.0,1.0));
    return vec4(mix(lit.rgb,dvHalf3(mix(dvHalf3(uSkyTop),dvHalf3(uSkyBottom),sky)),amount),lit.a);
}
vec3 daVinciLight(vec3 normal, float distanceFromGround) {
    if (uLightingEnabled == 0) return vec3(1.0);
    float height = uGroundAO.x > 0.0 ? distanceFromGround/uGroundAO.x : 1.0;
    float ao = mix(1.0,0.5+0.5*clamp(normal.z+height,0.0,1.0),uGroundAO.y);
    vec3 indirect=ao*vIndirect;
    if(uGroundAO.y<=0.0 && uSSAOEnabled!=0 && uMaterialSSAO>0.01) {
        float s=dvHalf(texture(uSSAO,gl_FragCoord.xy/uRenderSize).r);
        indirect=dvHalf3(mix(dvHalf3(uSSAOTint),dvHalf3(vIndirect),dvHalf(1.0-dvHalf(dvHalf(1.0-s)*dvHalf(uMaterialSSAO)))));
    }
    return (shadowFactor()*vDirect + indirect)*uExposure;
}
)";
}
