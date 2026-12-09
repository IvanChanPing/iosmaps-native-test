#pragma once

#include <array>
#include <cmath>

namespace iosmaps {
// Purpose: share the existing GLES camera calculation without importing any GPU API.
// Invocation: tile GLES owner and Vulkan flat pass, after a positive viewport check.
// Contract: column-major matrices, 30-degree FOV, original operation order and GL clip
// convention. Vulkan applies its depth/Y conversion exactly once in its vertex shader.
// Verification: camera oracle comparison and existing GLES pitch/translation checks.
constexpr float kMapFovDeg = 30.f;
struct MapCamera {
    std::array<float, 16> pixels{}, ndc{};
    float distance = 0;
};
inline void multiply_map_matrix(const float* a, const float* b, float* out) {
    for (int col = 0; col < 4; ++col) for (int row = 0; row < 4; ++row) {
        float sum = 0; for (int k = 0; k < 4; ++k) sum += a[k * 4 + row] * b[col * 4 + k];
        out[col * 4 + row] = sum;
    }
}
inline MapCamera build_map_camera(int width, int height, float pitch, float bearing) {
    MapCamera out;
    const float half = 0.5f * kMapFovDeg * 3.14159265f / 180.f, t = 1.f / std::tan(half);
    out.distance = (height * 0.5f) / std::tan(half);
    const float aspect = static_cast<float>(width) / height, n = out.distance * 0.02f, f = out.distance * 12.f;
    float P[16] = {}; P[0] = t / aspect; P[5] = t; P[10] = (f + n) / (n - f); P[11] = -1.f; P[14] = 2.f * f * n / (n - f);
    const float c = std::cos(pitch), s = std::sin(pitch);
    float T[16] = {1,0,0,0, 0,c,-s,0, 0,s,c,0, 0,0,-out.distance,1};
    const float cb = std::cos(bearing), sb = std::sin(bearing);
    const float Rz[16] = {cb,sb,0,0, -sb,cb,0,0, 0,0,1,0, 0,0,0,1};
    float V[16]; multiply_map_matrix(T, Rz, V);
    multiply_map_matrix(P, V, out.pixels.data());
    float S[16] = {width * 0.5f,0,0,0, 0,height * 0.5f,0,0, 0,0,1,0, 0,0,0,1};
    multiply_map_matrix(out.pixels.data(), S, out.ndc.data());
    return out;
}
}
