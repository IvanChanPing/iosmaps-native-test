// scene.cpp — see scene.hpp.
#include "scene.hpp"
#include <cmath>

namespace iosmaps::core {
namespace {
// FIRST-TILE PLACEHOLDER colours (ours, ARGB). Water = attribute 3 == 18 (old app NativeMapGeometry.ATTR3_WATER).
constexpr std::uint32_t BACKGROUND = 0xFFF2EFE9, LAND_COVER = 0xFFDDE5D3, WATER = 0xFF9CC3EE;
constexpr std::uint32_t ROAD_CASING = 0xFFBFB9AF, ROAD_FILL = 0xFFFFFFFF;
constexpr float CASING_HALF_PX = 3.5f, FILL_HALF_PX = 2.5f;

void push(std::vector<float>& v, float x, float y, float nx, float ny) { v.push_back(x); v.push_back(y); v.push_back(nx); v.push_back(ny); }
std::uint32_t vertexCount(const std::vector<float>& v) { return static_cast<std::uint32_t>(v.size() / 4); }

// Triangle fan of every selected ring (first vertex as hub); with nonzero stencil winding the union is filled and holes
// (opposite rings of the same feature) cancel.
void ringFans(const ShapeLayer& layer, bool water, SceneGeometry& out) {
    for (std::size_t s = 0; s < layer.shapes.size(); ++s) {
        const auto* a3 = attrValue(layer.attrs[layer.shapeAttrs[s]], 3);
        if ((a3 && *a3 == 18) != water) continue;
        const auto& r = layer.shapes[s];
        if (r.count < 3) continue;
        const float* p = layer.xy.data() + 2 * std::size_t{r.start};
        for (std::uint32_t i = 1; i + 1 < r.count; ++i) {
            push(out.vertices, p[0], p[1], 0, 0);
            push(out.vertices, p[2 * i], p[2 * i + 1], 0, 0);
            push(out.vertices, p[2 * i + 2], p[2 * i + 3], 0, 0);
        }
        ++out.polygonRings;
    }
}
void fill(const ShapeLayer& layer, bool water, std::uint32_t argb, SceneGeometry& out) {
    const auto first = vertexCount(out.vertices);
    ringFans(layer, water, out);
    const auto count = vertexCount(out.vertices) - first;
    if (!count) return;
    out.batches.push_back({DrawBatch::Kind::Stencil, first, count, 0, 0});
    out.batches.push_back({DrawBatch::Kind::Cover, 0, 6, argb, 0});
}
}  // namespace

SceneGeometry buildFirstTileScene(const VectorTile& tile) {
    SceneGeometry out;
    out.background = BACKGROUND;
    // Cover quad = the tile square, vertices 0..5.
    const float quad[12] = {0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1};
    for (int i = 0; i < 6; ++i) push(out.vertices, quad[2 * i], quad[2 * i + 1], 0, 0);
    fill(tile.polygons, false, LAND_COVER, out);
    fill(tile.polygons, true, WATER, out);
    // Lines: one quad (2 triangles) per segment, normal = left of the direction.
    const auto linesFirst = vertexCount(out.vertices);
    const auto& L = tile.lines;
    for (const auto& r : L.shapes) {
        const float* p = L.xy.data() + 2 * std::size_t{r.start};
        for (std::uint32_t i = 0; i + 1 < r.count; ++i) {
            const float x0 = p[2 * i], y0 = p[2 * i + 1], x1 = p[2 * i + 2], y1 = p[2 * i + 3];
            const float dx = x1 - x0, dy = y1 - y0, len = std::sqrt(dx * dx + dy * dy);
            if (!(len > 0)) continue;
            const float nx = -dy / len, ny = dx / len;
            push(out.vertices, x0, y0, nx, ny); push(out.vertices, x0, y0, -nx, -ny); push(out.vertices, x1, y1, nx, ny);
            push(out.vertices, x1, y1, nx, ny); push(out.vertices, x0, y0, -nx, -ny); push(out.vertices, x1, y1, -nx, -ny);
            ++out.lineSegments;
        }
    }
    const auto lineCount = vertexCount(out.vertices) - linesFirst;
    if (lineCount) {
        out.batches.push_back({DrawBatch::Kind::Line, linesFirst, lineCount, ROAD_CASING, CASING_HALF_PX});
        out.batches.push_back({DrawBatch::Kind::Line, linesFirst, lineCount, ROAD_FILL, FILL_HALF_PX});
    }
    return out;
}
}  // namespace iosmaps::core
