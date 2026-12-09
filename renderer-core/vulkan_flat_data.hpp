#pragma once

#include "map_camera.hpp"
#include "third_party/volk/volk.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>

namespace iosmaps {
// Purpose: the exact existing TilePath compact ABI for the first opaque Vulkan draws.
// Invocation: JNI after immutable worker preparation, and real-data host checks.
// Contract: no new triangulation/packing; XY float32, offsets SNORM8, disk U8, pad,
// total stride12. Opaque triangle fills and indexed strokes only; stencil fans and
// translucent paths belong to the next gate. Reject malformed/oversize data before
// allocating GPU memory. Byte copies are real copies and are charged as such.
// Verification: real TilePath exports, index16/index32 and corrupted-boundary tests.
struct VulkanFlatGeometry {
    static constexpr size_t stride = 12, maxBytes = 8 * 1024 * 1024;
    std::vector<uint8_t> vertices, indices;
    bool wide = false, stroke = false;
    uint32_t count() const {
        return static_cast<uint32_t>(indices.empty() ? vertices.size() / stride : indices.size() / (wide ? 4 : 2));
    }
    void validate() const {
        if (vertices.empty() || vertices.size() % stride || vertices.size() > maxBytes ||
                indices.size() > maxBytes - vertices.size()) throw std::invalid_argument("flat_vertex_bytes");
        const size_t n = vertices.size() / stride, indexSize = wide ? 4 : 2;
        if (indices.size() % indexSize || count() % 3 || (stroke && indices.empty()) ||
                count() > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            throw std::invalid_argument("flat_index_bytes");
        for (size_t i = 0; i < n; ++i) {
            float xy[2]; std::memcpy(xy, vertices.data() + i * stride, sizeof(xy));
            if (!std::isfinite(xy[0]) || !std::isfinite(xy[1]) || vertices[i * stride + 10] > 1)
                throw std::invalid_argument("flat_vertex_value");
        }
        for (size_t i = 0; i < indices.size(); i += indexSize) {
            uint32_t index = 0;
            if (wide) std::memcpy(&index, indices.data() + i, 4);
            else { uint16_t small; std::memcpy(&small, indices.data() + i, 2); index = small; }
            if (index >= n) throw std::invalid_argument("flat_index_bounds");
        }
    }
};

// Purpose: one shared CPU/GLSL std430 push layout within Vulkan's guaranteed 128 bytes.
// Invocation: each opaque flat draw, after native camera construction. Contract: matrix64,
// transform16, clip16, colour16, parameters16; only radius uses parameters.x. GLSL flips Y
// and maps depth once; no oversized style arrays are hidden in push constants.
// Verification: static offsets plus SPIR-V member-offset validation and pixel comparison.
struct alignas(16) VulkanFlatPush {
    float camera[16], transform[4], clip[4], colour[4], parameters[4]{};
};
static_assert(sizeof(VulkanFlatPush) == 128 && offsetof(VulkanFlatPush, transform) == 64 &&
    offsetof(VulkanFlatPush, clip) == 80 && offsetof(VulkanFlatPush, colour) == 96 &&
    offsetof(VulkanFlatPush, parameters) == 112, "Vulkan flat push ABI");
// Purpose: Android's explicit surface pre-rotation, including mirrored quarter turns.
// Invocation: WSI target sizing and per-frame push composition. Contract: Vulkan's clockwise
// image transform is applied after the GL-to-Vulkan Y conversion. Conjugate it here into
// the shared GL clip matrix; shader still flips Y exactly once. Quarter turns swap image axes.
// INHERIT is rejected because it has no explicit camera transform. Verification: eight-way
// rectangular projection oracle, WSI extent matrix and real GPU image orientation checks.
inline bool known_surface_transform(VkSurfaceTransformFlagBitsKHR transform) {
    switch (transform) {
        case VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR: case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR:
        case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR: case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR:
        case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR:
        case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_180_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR:
            return true;
        default: return false;
    }
}
inline bool surface_swaps_axes(VkSurfaceTransformFlagBitsKHR transform) {
    return transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR || transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR ||
        transform == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR || transform == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR;
}
inline VulkanFlatPush orient_flat_push(VulkanFlatPush out, VkSurfaceTransformFlagBitsKHR transform) {
    if (!known_surface_transform(transform)) throw std::invalid_argument("flat_surface_transform");
    bool mirror = transform == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR ||
        transform == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR ||
        transform == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_180_BIT_KHR ||
        transform == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR;
    for (int col = 0; col < 4; ++col) {
        float x = out.camera[col*4], y = out.camera[col*4+1];
        if (mirror) x = -x;
        switch (transform) {
            case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR:
                out.camera[col*4] = y; out.camera[col*4+1] = -x; break;
            case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_180_BIT_KHR:
                out.camera[col*4] = -x; out.camera[col*4+1] = -y; break;
            case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR:
                out.camera[col*4] = -y; out.camera[col*4+1] = x; break;
            default: out.camera[col*4] = x; out.camera[col*4+1] = y; break;
        }
    }
    return out;
}
inline VulkanFlatPush make_flat_push(int width, int height, float pitch, float bearing,
        float tx, float ty, float unit, const float* clip, float radius, uint32_t argb) {
    if (width <= 0 || height <= 0 || !std::isfinite(pitch) || !std::isfinite(bearing) ||
            !std::isfinite(tx) || !std::isfinite(ty) || !std::isfinite(unit) || unit <= 0 ||
            !std::isfinite(radius) || radius < 0 || (argb >> 24) != 255 || !clip)
        throw std::invalid_argument("flat_camera_or_opacity");
    for (int i = 0; i < 4; ++i) if (!std::isfinite(clip[i])) throw std::invalid_argument("flat_clip");
    if (clip[0] > clip[2] || clip[1] > clip[3]) throw std::invalid_argument("flat_clip_order");
    VulkanFlatPush out{};
    auto camera = build_map_camera(width, height, pitch, bearing);
    std::memcpy(out.camera, camera.ndc.data(), sizeof(out.camera));
    out.transform[0] = 2 * unit / width; out.transform[1] = 2 * unit / height;
    out.transform[2] = 2 * tx / width - 1; out.transform[3] = 1 - 2 * ty / height;
    std::memcpy(out.clip, clip, sizeof(out.clip));
    out.colour[0] = ((argb >> 16) & 255) / 255.f; out.colour[1] = ((argb >> 8) & 255) / 255.f;
    out.colour[2] = (argb & 255) / 255.f; out.colour[3] = 1.f; out.parameters[0] = radius;
    return out;
}
// Purpose: retain one camera publication independently of transient WSI dimensions.
// Invocation: JNI on the render owner before initialize/draw. Contract: relative offsets
// stay double until adding the actual viewport centre, matching GLES Java's rounding.
// Verification: shared camera and flat placement checks; no View data enters native code.
struct VulkanFlatView {
    float pitch = 0, bearing = 0, unit = 1, radius = 0;
    double relativeX = 0, relativeY = 0;
    std::array<float,4> clip{0,0,1,1};
    uint32_t colour = 0xff276fc0;
    VulkanFlatPush push(uint32_t width, uint32_t height, VkSurfaceTransformFlagBitsKHR transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) const {
        return orient_flat_push(make_flat_push(static_cast<int>(width),static_cast<int>(height),pitch,bearing,
            static_cast<float>(relativeX+width/2.0),static_cast<float>(relativeY+height/2.0),unit,clip.data(),radius,colour),transform);
    }
};
}
