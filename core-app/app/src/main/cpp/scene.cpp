// scene.cpp — see scene.hpp. Since 2026-12-10 (build-once change) the app itself draws TileMesh (mesh.hpp): geometry built
// once, styled per zoom by styleMesh. This file keeps the older expanded SceneGeometry API ONLY for the CI host checks
// (hostcheck/style_check.cpp, hostcheck/scene_bench.cpp). It is built from the SAME buildAreaMesh/buildRoadMesh + styleMesh
// code the app runs, so those checks keep testing the real styling path (matching, zoom, colours, widths, batch merging).
#include "scene.hpp"
#include "mesh.hpp"

namespace iosmaps::core {
namespace {
// Land under everything: dominant colour of Apple's land texture (palette.json of the SHA-1-verified texture downloads,
// 2026-11-30). The stylesheet has no "land" fill for the tile background.
constexpr std::uint32_t kLand = 0xFFF9F5ED;

std::shared_ptr<const style::Sheet> borrow(const style::Sheet& s) { return {&s, [](const style::Sheet*) {}}; }

// Appends a styled mesh as plain float vertices in index order (de-indexed); batch index ranges become vertex ranges.
void append(const TileMesh& mesh, const StyledTile& styled, SceneGeometry& out) {
    const auto base = static_cast<std::uint32_t>(out.vertices.size() / 4);
    // Chunks preserve index order; add their base before expanding for the legacy host-check API.
    for (const auto& chunk : mesh.chunks) for (std::size_t j = chunk.first; j < chunk.first + chunk.count; ++j) {
        const MeshVertex& v = mesh.vertices[chunk.vertexOffset + mesh.indices[j]];
        out.vertices.push_back(v.x / 32767.f * mesh.quant[0] + mesh.quant[2]);
        out.vertices.push_back(v.y / 32767.f * mesh.quant[1] + mesh.quant[3]);
        out.vertices.push_back(v.nx / 32767.f * 2);
        out.vertices.push_back(v.ny / 32767.f * 2);
    }
    for (auto b : styled.batches) { b.first += base; out.batches.push_back(b); }
}

// Areas and lines of a style-1 tile. The first 6 indices remain the cover quad at expanded vertices 0..5.
void appendAreas(const VectorTile& base, const style::Sheet& sheet, int zoom, SceneGeometry& out, SceneStats& stats) {
    const TileMesh mesh = buildAreaMesh(base, borrow(sheet), zoom);
    const StyledTile styled = styleMesh(*mesh.style, zoom);
    append(mesh, styled, out);
    stats.polygonFeatures = mesh.featuresIn;
    stats.polygonUnmatched = mesh.unmatched;
    stats.polygonInvisible = styled.invisible;
    stats.unmatchedPolygons = mesh.unmatchedAttrs;
    stats.baseLinesSkipped = 0;   // buildAreaMesh now retains this chapter through the canonical stroke builder
    out.polygonRings += mesh.rings;
    out.lineSegments += mesh.segments;
}

// Road casing then fill of a style-20 tile.
void appendRoads(const VectorTile& roads, const style::Sheet& sheet, int zoom, SceneGeometry& out, SceneStats& stats) {
    const TileMesh mesh = buildRoadMesh(roads, borrow(sheet), zoom);
    const StyledTile styled = styleMesh(*mesh.style, zoom);
    append(mesh, styled, out);
    stats.roadFeatures = mesh.featuresIn;
    stats.roadUnmatched = mesh.unmatched;
    stats.roadInvisible = styled.invisible;
    stats.roadClasses = styled.roadClasses;
    out.lineSegments += mesh.segments;
}
}  // namespace

SceneGeometry buildStyledScene(const VectorTile& base, const VectorTile& roads, const style::Sheet& sheet, int zoom,
                               SceneStats& stats) {
    SceneGeometry out;
    out.background = kLand;
    appendAreas(base, sheet, zoom, out, stats);
    appendRoads(roads, sheet, zoom, out, stats);
    return out;
}

SceneGeometry buildAreaTile(const VectorTile& base, const style::Sheet& sheet, int zoom, SceneStats& stats) {
    SceneGeometry out;
    out.background = kLand;
    appendAreas(base, sheet, zoom, out, stats);
    return out;
}

SceneGeometry buildRoadTile(const VectorTile& roads, const style::Sheet& sheet, int zoom, SceneStats& stats) {
    SceneGeometry out;
    out.background = kLand;
    appendRoads(roads, sheet, zoom, out, stats);
    return out;
}
}  // namespace iosmaps::core
