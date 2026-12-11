#pragma once
// scene — turns a decoded tile into draw-ready vertices + an ordered batch list for vk_renderer (iOS Maps Core, slice 1).
// Vertex = 4 floats: x, y (tile units, y up), nx, ny (unit normal in tile units; zero for fills).
// Fills use stencil winding (nonzero): Stencil batch = triangle fans per ring, Cover batch = the tile quad (vertices 0..5)
// drawn where the stencil is non-zero (and resets it). Lines are per-segment quads extruded in pixels by the shader.
// Slice 2: colours, widths and draw order come from Apple's stylesheet (style.hpp); see buildStyledScene.
#include "style.hpp"
#include "vmp4.hpp"
#include <array>
#include <string>
#include <cstdint>
#include <vector>

namespace iosmaps::core {
struct DrawBatch {
    enum class Kind : std::uint8_t { Stencil, Cover, Line, LineMask, LineCover };
    Kind kind;
    std::uint32_t first, count;   // vertices
    std::uint32_t argb;           // Cover / Line colour
    float halfWidthPt;            // Line / LineMask / LineCover: half width in points, multiplied by screen density
    // Slice 3: draw order across tiles. pass 0 = areas, 1 = road casing, 2 = road fill; order = Apple's PID 104 of the
    // batch's first feature. The renderer stable-sorts each road pass over ALL drawn tiles by order (iOS sorts render items
    // per pass, ggl::CommandBuffer::stableSortRenderItems); areas never overlap across tiles so they draw tile by tile.
    std::uint32_t order = 0;
    std::uint8_t pass = 0;
    // Flat detail uses passes 3 surface / 4 lane / 5 crosswalk, with terrain in pass 0 below base polygons.
    // Purpose: carry source-local paint mapping and metre-derived widths to the existing Vulkan draw owner.
    // Contract: defaults preserve base/road batches; neither field changes or uploads geometry. Actions detail check.
    std::array<float, 4> stripe{};
    bool widthInTileUnits = false;
    // Purpose: bound each building's stencil/cover/outline raster work to its own extent, including cache reload.
    // Invocation: kind3 style batches -> physicalScissor. Contract: tile XY, CPU metadata only; GPU stays8-byte/UInt16.
    // Verification: Actions courtyard/cache bounds plus full-content software-Vulkan tour.
    std::array<float,4> bounds{};
    bool bounded = false;
};
struct SceneGeometry {
    std::vector<float> vertices;
    std::vector<DrawBatch> batches;
    std::uint32_t background = 0;
    std::size_t polygonRings = 0, lineSegments = 0;
};
struct SceneStats {
    std::size_t polygonFeatures = 0, polygonUnmatched = 0, polygonInvisible = 0;
    std::size_t roadFeatures = 0, roadUnmatched = 0, roadInvisible = 0, baseLinesSkipped = 0;
    std::vector<std::string> roadClasses;   // "class=<attr 1> features=<n> fill=#rrggbb casing=#rrggbb z16 fill=... casing=..."
    std::vector<std::string> unmatchedPolygons;   // attribute list of every area feature no style matched (not drawn)
};
// base = style-1 tile (land/water/land-cover polygons and lines), roads = style-20 tile of the same key.
// zoom = integer style zoom (the tile zoom until the camera slice). Unmatched / fully transparent features are skipped and
// counted. Areas: PID 92 colour in PID 104 order, nonzero stencil fill. Roads: casing pass (PID 93, width 94 + 2 x 97) then
// fill pass (PID 92, width 94), both in PID 104 order; widths are points (JOURNAL "SLICE 2 design", assumption labelled).
SceneGeometry buildStyledScene(const VectorTile& base, const VectorTile& roads, const style::Sheet& sheet, int zoom,
                               SceneStats& stats);
// Slice 3: one tile per layer, because the base (style 1) and road (style 20) tiles of a view can be different levels
// (style 1 has no z13: a z13 view draws the z12 base tile and z13 road tiles). Same rules as buildStyledScene's halves.
SceneGeometry buildAreaTile(const VectorTile& base, const style::Sheet& sheet, int zoom, SceneStats& stats);
SceneGeometry buildRoadTile(const VectorTile& roads, const style::Sheet& sheet, int zoom, SceneStats& stats);
}  // namespace iosmaps::core
