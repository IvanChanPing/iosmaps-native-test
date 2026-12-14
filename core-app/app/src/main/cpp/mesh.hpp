#pragma once
// mesh — build-once tile geometry for iOS Maps Core (2026-12-10, user: "build the tile once and store it so it never has to
// be built again"; "never convert it into anything more than" iOS's compact form).
//
// What it is: one decoded Apple tile (style 1 areas/lines or style 20 roads) turned ONCE into a compact GPU form that never depends
// on the zoom it is shown at:
//  - 8-byte vertex: position as two signed 16-bit normalized integers (R16G16_SNORM, mandatory vertex format in Vulkan,
//    spec "Mandatory Format Support: 16-bit Components") over the tile's own bounding box, plus a 16-bit normalized
//    direction for road width (zero for areas). iOS road vertices are 16 bytes with 2-byte positions (REA 24B156, DaVinci
//    RibbonVbo / ggl::Ribbon::DefaultVbo); this flat map needs no texture or elevation fields, so 8 bytes.
//  - roads: exactly 2 vertices per road point (left/right), shared through an index list, 6 indices per segment
//    (the iOS DaVinci ribbon contract), apart from shared boundary points duplicated between UInt16 chunks;
//    joins use the miter direction stored per point (limit 2 = scale 1/cos <= 2).
//  - areas: each ring's points once, triangle-fan indices for the nonzero stencil fill (unchanged drawing method).
//  - EVERY feature the stylesheet matches is kept, visible at the build zoom or not, so a later zoom can show it.
// What changes with zoom (colour, width, casing, order, visibility) is NOT in the geometry: styleMesh() turns the small
// per-feature table into a draw-batch list for one style zoom. iOS does the same kind of split: VectorKit updates styles on
// tile data it already holds (md::PolygonRenderLayer<...>::updateStyles(PolygonTileData const*, ...), REA 2026-12-10).
// Disk: writeMesh/readMesh store the built tile so a revisit, a zoom back or a new surface never decodes or builds again.
#include "scene.hpp"
#include "style.hpp"
#include "vmp4.hpp"
#include "../../../../../renderer-core/dv3d.hpp"
#include "../../../../../renderer-core/bldg142.hpp"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace iosmaps::core {
struct LabelData;
inline constexpr std::size_t kMeshLayers = 5;
inline constexpr const char* kMeshLayerNames[kMeshLayers] = {"base", "roads", "detail", "buildings", "pois"};
struct MeshVertex { std::int16_t x, y, nx, ny; };
static_assert(sizeof(MeshVertex) == 8, "8-byte vertex");

struct MeshFeature {
    std::uint32_t firstIndex = 0, indexCount = 0;   // range in the index list
    std::int32_t style = -1;                        // matched style index in MeshStyle::sheet
    std::uint32_t attrs = 0;                        // index into MeshStyle::attrs
    std::uint32_t source = 0;                       // feature number in the decoded tile (logs)
    std::uint32_t rings = 0;                        // positive = area rings; zero = line geometry (including base lines)
};
// Purpose: persist source lettering and its path once, independently of zoom/style placement.
// Invocation: tile builders, atomic cache, renderer. Contract: 4-byte XY points use TileMesh::quant;
// attrs index the shared table, language/text/type stay source-authored; point distinguishes category-zero points from roads.
// Verification: Actions label round trip/restyle immutability; no glyph raster or GPU payload lives here.
struct LabelPoint { std::int16_t x, y; };
static_assert(sizeof(LabelPoint) == 4, "two-byte label positions");
struct MeshLabel {
    std::string text;
    std::uint32_t language = 0, attrs = 0, type = 0, rank = 99, minZoom = 0, point = 0;
    std::int32_t style = -1;
    std::uint64_t shield = 0; // original tag31 kind; isShield alone distinguishes references, including numerical kind0
    bool isShield = false; // source reference presence is distinct from the numerical kind, including0
    ShapeRange path;  // range in MeshStyle::labelPoints; multilingual refs share the same source shape
};
// The zoom-independent description styleMesh needs. Kept with the GPU tile after the vertices are uploaded.
struct MeshStyle {
    std::uint8_t kind = 0;                          // 0 = base, 1 = roads, 2 = flat style-58 detail, 3 = footprints, 4 = source13 points
    std::shared_ptr<const style::Sheet> sheet;      // the sheet the style indices belong to
    std::vector<MeshFeature> features;              // in index-list order
    std::vector<style::Attrs> attrs;                // distinct attribute lists, client attributes merged
    std::vector<std::uint32_t> roadClass;           // per attrs entry: value of attribute 1 (0 = none); for logs
    // Purpose: retain the legacy flat detail material contract independently of camera zoom.
    // Invocation: buildDetailMesh, disk reload and styleMesh; no geometry or texture rebuilding during styling.
    // Contract: kind 2 only, one affine stripe mapping per feature; widths use this tile's ground metres.
    // Verification: Actions detail fixture and real style-58 captures. Elevated rendering is a separate content path.
    std::vector<std::array<float, 4>> stripes;
    float tileMetres = 1;
    std::vector<std::array<float,4>> bounds; // kind3 only: one immutable tile-space bounding box per feature
    std::vector<MeshLabel> labels;
    std::vector<LabelPoint> labelPoints;
    // Purpose: publish optional platform lettering after drawable geometry, without a shared-field race.
    // Invocation: core's text result queue; only the render thread reads/writes these two members.
    // Contract: workers read immutable source metadata and return LabelData; no worker mutates this slot.
    // Verification: actual upload-before-text trace gate and Android surface/recovery/tour checks.
    mutable std::shared_ptr<const LabelData> text;
    mutable bool textFailed = false;
};
// Purpose: address arbitrarily large tiles with only UInt16 GPU indices.
// Invocation: mesh construction partitions triangles once; disk and renderer retain these ranges.
// Contract: index ranges are contiguous; each index addresses vertexOffset + local index.
// Verification: CI oversized mesh and disk round-trip checks reconstruct every triangle.
struct MeshChunk { std::uint32_t first = 0, count = 0, vertexOffset = 0; };
// Purpose: retain Apple heights/tiers in the same immutable tile as flat footprints.
// Invocation: source73 worker/cache/Vulkan. Contract: 12-byte vertices, two-byte XYZ, shared UInt16 domains;
// normal(0,0) identifies roofs, other normals are vertical walls. RGB alpha0 selects native standard-map colour.
// Verification: Actions courtyard/height/cache assertions and actual 3D tour captures; no display-time mesh work.
struct SolidVertex { std::int16_t x,y,z; std::int8_t nx,ny; std::uint8_t r,g,b,a; };
static_assert(sizeof(SolidVertex)==12,"compact building vertex");
struct SolidRun { std::uint32_t first=0,count=0; std::uint64_t material=0; };
struct SolidMesh {
    std::vector<SolidVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<MeshChunk> chunks;
    std::vector<SolidRun> runs;
    float heightScale=1; // metres = signed normalized Z * scale, common tile domain
};
struct TileMesh {
    std::shared_ptr<const MeshStyle> style;
    float quant[4] = {1, 1, 0, 0};                  // tile unit = q * quant[0|1] + quant[2|3], q = int16 / 32767
    std::vector<MeshVertex> vertices;
    std::vector<std::uint32_t> indices;             // widened CPU storage of chunk-local UInt16 values
    std::vector<MeshChunk> chunks;
    SolidMesh solid;
    // Build evidence (logged once; stored on disk).
    std::uint32_t featuresIn = 0, unmatched = 0, rings = 0, segments = 0;
    std::vector<std::string> unmatchedAttrs;        // per unmatched feature "k:v,k:v" (not stored on disk)
    // Build-only base-line evidence, separate from the existing polygon counters; geometry/attrs/rings persist normally.
    std::uint32_t baseLineFeatures = 0, baseLineUnmatched = 0;
    std::vector<std::string> unmatchedBaseLines;
    bool smallIndices() const { return true; }       // partitioned at build time, never widened on the GPU
    std::size_t flatBytes() const { return vertices.size()*sizeof(MeshVertex)+indices.size()*2; }
    std::size_t solidOffset() const { return solid.vertices.empty()?flatBytes():(flatBytes()+15)&~std::size_t{15}; }
    std::size_t gpuBytes() const { return solidOffset()+solid.vertices.size()*sizeof(SolidVertex)+solid.indices.size()*2; }
};
void partitionMesh(TileMesh& mesh);
void partitionMesh(SolidMesh& mesh);
SolidMesh buildSolidMesh(const iosmaps::BuildingTopology&,const float quant[4]);
// Purpose: drop only the zero-height sliver parts seen in Central Park (s73 15/9651/12312: five 3-point parts, outline 32 raw
// units^2 = 4.8e-7 tile^2, roof 61 m), never real buildings whose ring heights are all 0: sea-level Virginia tiles
// (15/9451/12770, 15/9450/12771) carry 948 such parts, smallest outline 1133 raw^2 = 1.7e-5 tile^2, 3-26 m tall. The old rule
// (drop every part with all ring z == 0) removed all of them (owner report 2026-12-14, "Not loadin buildins").
// OUR rule from that data (area sliver test, as GIS sliver checks use area), not an iOS-confirmed rule.
// Invocation: buildFootprintMesh and buildSolidMesh per part. Contract: outerAreaTiles = |outer ring area| in tile units^2.
inline bool buildingSliver(bool anyZ,double outerAreaTiles){return !anyZ&&outerAreaTiles<=1e-6;}

// orderZoom: the zoom whose Apple draw order (PID 104) sorts the index list, so equal-looking neighbours stay adjacent and
// merge into one draw (the tile's own z). Throws style::StyleError like the stylesheet does.
TileMesh buildAreaMesh(const VectorTile& base, std::shared_ptr<const style::Sheet> sheet, int orderZoom);
TileMesh buildRoadMesh(const VectorTile& roads, std::shared_ptr<const style::Sheet> sheet, int orderZoom);
// Purpose: retain source13 point anchors/attrs/names once, including unnamed POIs, without a per-tile GPU allocation.
// Invocation: local worker/cache; contract:4-byte XY and shared source metadata, colored artwork is a shared atlas.
// Verification: Actions real source13/cache fixture and actual POI submission counters/screenshots.
TileMesh buildPointMesh(const VectorTile& points,std::shared_ptr<const style::Sheet> sheet);
TileMesh buildDetailMesh(const std::vector<iosmaps::SurfaceMesh>& surfaces, std::shared_ptr<const style::Sheet> sheet,
                         int orderZoom, double tileMetres);
// Purpose: project existing Apple building topology into compact roof fills/courtyard-aware outlines, once per tile.
// Invocation: style73 worker/host checks. Contract: source rings,8-byte vertices/UInt16 chunks; source4023 standard
// footprint appearance, no expanded Java/terrain32 mesh. Verification: Actions real/synthetic footprint fixture.
TileMesh buildFootprintMesh(const iosmaps::BuildingTopology& topology,std::shared_ptr<const style::Sheet> sheet,int styleIndex=4023);

struct StyledTile {
    std::vector<DrawBatch> batches;                 // first/count are INDEX ranges
    std::size_t features = 0, invisible = 0, baseLineInvisible = 0;
    std::vector<std::string> roadClasses;           // "class=<attr 1> features=<n> fill=#.. casing=#.. z16 fill=#.. casing=#.."
};
// Areas: per visible feature a Stencil batch (its fans) + a Cover batch (indices 0..5 = tile quad), stable-sorted by order.
// Lines in either source: casing pass then fill pass; opaque features with the same look and adjacent ranges share one batch;
// translucent ones get LineMask + LineCover over the same range.
StyledTile styleMesh(const MeshStyle& mesh, int zoom);

// Disk form ("IMC2", little-endian, version 2), immutable UInt16 chunks plus required LBL1 for base/road labels-v1 producers.
// Detail's existing payload stays compatible. writeMesh flushes and synchronizes the
// temporary file before rename, then synchronizes the directory before acknowledging. readMesh validates ranges; mismatch
// returns false with a reason (the caller deletes the file and fetches again). "missing" = no such file.
bool writeMesh(const std::string& path, const TileMesh& mesh, std::string& error);
bool readMesh(const std::string& path, std::uint8_t kind, std::shared_ptr<const style::Sheet> sheet, TileMesh& out,
              std::string& error);
}  // namespace iosmaps::core
