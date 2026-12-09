#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace iosmaps {
// Purpose: share the existing GLES detailed-surface packing with the Vulkan upload owner.
// Invocation: TileGpuRenderer::addDetailed and Vulkan detailed geometry preparation, before GPU publication.
// Contract: immutable six-float XYZ/expansionXY/disk input, complete triangles; nine-float output adds the
// same face normal to all three vertices. Expansion contributes unscaled to the cross product exactly as
// in the original GLES owner. Degenerate normals stay zero; stride/nonfinite errors preserve its messages.
// No GL/Vulkan calls or render state changes. The caller retains the original byte vector.
// Verification: byte comparison against the retained pre-extraction packing on real captured chapter-100 surfaces.
inline std::vector<std::uint8_t> pack_detailed_geometry(const std::vector<std::uint8_t>& vertices) {
    if (vertices.size() % 72 != 0) throw std::invalid_argument("Detailed triangle stride");
    std::vector<std::uint8_t> packed(vertices.size() / 24 * 36);
    for (std::size_t t = 0; t < vertices.size() / 72; ++t) {
        float v[3][6]; std::memcpy(v, vertices.data() + t * 72, sizeof(v));
        for (const auto& p : v) for (float f : p)
            if (!std::isfinite(f)) throw std::invalid_argument("Nonfinite detailed vertex");
        float a[3], b[3];
        for (int k = 0; k < 3; ++k) {
            a[k] = v[1][k] - v[0][k]; b[k] = v[2][k] - v[0][k];
            if (k < 2) { a[k] += v[1][k + 3] - v[0][k + 3]; b[k] += v[2][k + 3] - v[0][k + 3]; }
        }
        float n[3] = {a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]};
        const float length = std::sqrt(n[0]*n[0]+n[1]*n[1]+n[2]*n[2]);
        if (length > 0) for (float& f : n) f /= length;
        for (int k = 0; k < 3; ++k) {
            auto* dst = packed.data() + (t * 3 + k) * 36;
            std::memcpy(dst, v[k], 24); std::memcpy(dst + 24, n, 12);
        }
    }
    return packed;
}
}
