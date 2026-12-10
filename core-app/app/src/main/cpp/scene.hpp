#pragma once
// scene — turns a decoded tile into draw-ready vertices + an ordered batch list for vk_renderer (iOS Maps Core, slice 1).
// Vertex = 4 floats: x, y (tile units, y up), nx, ny (unit normal in tile units; zero for fills).
// Fills use stencil winding (nonzero): Stencil batch = triangle fans per ring, Cover batch = the tile quad (vertices 0..5)
// drawn where the stencil is non-zero (and resets it). Lines are per-segment quads extruded in pixels by the shader.
// Colours are FIRST-TILE PLACEHOLDERS (ours), not Apple's styles; the style slice replaces them.
#include "vmp4.hpp"
#include <cstdint>
#include <vector>

namespace iosmaps::core {
struct DrawBatch {
    enum class Kind : std::uint8_t { Stencil, Cover, Line };
    Kind kind;
    std::uint32_t first, count;   // vertices
    std::uint32_t argb;           // Cover / Line colour
    float halfWidthPx;            // Line only
};
struct SceneGeometry {
    std::vector<float> vertices;
    std::vector<DrawBatch> batches;
    std::uint32_t background = 0;
    std::size_t polygonRings = 0, lineSegments = 0;
};
SceneGeometry buildFirstTileScene(const VectorTile& tile);
}  // namespace iosmaps::core
