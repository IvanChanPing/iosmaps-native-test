#pragma once
// Purpose: reuse the existing real Vulkan/GLES target, camera and byte/guard verifier.
// Invocation: verify_vulkan_path fixture-directory. Contract: keep every opaque check intact;
// extend the same target with a real stencil attachment and actual path-family commands.
// Verification: complete colour/alpha comparison and deliberate missing-interior controls.
#define main verify_opaque_flat_entry
#include "verify_vulkan_flat.cpp"
#undef main
#include "vulkan_path.hpp"

namespace {
// Purpose: retire the isolated host target before releasing path-family objects on failures.
// Invocation: every path test scope exit. Contract: host-only idle, no app wait policy change;
// cleanup precedes the reused Target's device destruction. Verification: matrix failure exits.
struct PathTarget {
    Target& target;
    VulkanPathPass pass;
    ~PathTarget() {
        target.api.vkDeviceWaitIdle(target.device);
        if (target.pool) target.api.vkResetCommandPool(target.device,target.pool,0);
        pass.shutdown();
    }
};
// Purpose: one stroke drawn in a compared frame, so its external edges can prove partial coverage.
// Invocation: comparePath callers list each stroke they drew with the radius they pushed for it
// (tile units: VulkanMapDraw::radius = TileGpuRenderer uRadius). Contract: indexed stroke fixture, not owned.
struct EdgeStroke { const VulkanFlatGeometry* geometry; float radius; };

// Purpose: boundaryEvidence's projection (verify_vulkan_flat.cpp), reused for stroke evidence.
std::array<double,2> projectEvidence(const VulkanFlatPush& push, double u, double v) {
    double input[] = {u * push.transform[0] + push.transform[2], v * push.transform[1] + push.transform[3], 0, 1};
    double clip[4]{};
    for (int row = 0; row < 4; ++row) for (int k = 0; k < 4; ++k) clip[row] += push.camera[k * 4 + row] * input[k];
    require(clip[3] > 0, "stroke evidence probe behind camera");
    return {(clip[0] / clip[3] + 1) * size / 2, (1 - clip[1] / clip[3]) * size / 2};
}

// Purpose: projected EXTERNAL triangle edges of one drawn stroke, built once per comparison.
// Contract: vertices expanded exactly as path.vert and TileGpuRenderer's stroke program (position +
// snorm8 offset * radius in float, snorm8 = max(c/127,-1); layout = vulkan_path_pipeline.hpp attributes).
// An edge used by two triangles (same expanded float bits) is internal and proves nothing, as for the
// fill. Round-cap disks and dashes are fragment-shader boundaries: not modelled, so they get no evidence.
std::vector<std::array<double,4>> strokeExternalEdges(const EdgeStroke& stroke, const VulkanFlatPush& push) {
    const VulkanFlatGeometry& g = *stroke.geometry;
    require(g.stroke && !g.indices.empty(), "edge evidence needs an indexed stroke");
    const size_t indexSize = g.wide ? 4 : 2, count = g.indices.size() / indexSize;
    auto expanded = [&](size_t n, bool& disk) {
        uint32_t index = 0; std::memcpy(&index, g.indices.data() + n * indexSize, indexSize);   // little-endian host
        require((size_t(index) + 1) * VulkanFlatGeometry::stride <= g.vertices.size(), "edge evidence index");
        const uint8_t* v = g.vertices.data() + size_t(index) * VulkanFlatGeometry::stride;
        disk = disk || v[10] != 0; // interpolated disk flag: any marked vertex can cause discard
        float position[2]; std::memcpy(position, v, sizeof(position));
        std::array<float,2> tile;
        for (int k = 0; k < 2; ++k)
            tile[k] = position[k] + std::max(static_cast<int8_t>(v[8 + k]) / 127.f, -1.f) * stroke.radius;
        return tile;
    };
    struct Edge { std::array<double,2> a, b; size_t count = 0; bool disk = false; };
    std::map<std::array<uint32_t,4>, Edge> edges;
    for (size_t t = 0; t + 2 < count; t += 3) {
        std::array<float,2> tiles[3]; std::array<uint32_t,2> keys[3];
        bool disk = false;
        for (int i = 0; i < 3; ++i) { tiles[i] = expanded(t + i, disk); std::memcpy(keys[i].data(), tiles[i].data(), 8); }
        for (int i = 0; i < 3; ++i) {
            int j = (i + 1) % 3, first = keys[i] < keys[j] ? i : j, second = first == i ? j : i;
            auto& edge = edges[{keys[first][0], keys[first][1], keys[second][0], keys[second][1]}];
            edge.a = projectEvidence(push, tiles[first][0], tiles[first][1]);
            edge.b = projectEvidence(push, tiles[second][0], tiles[second][1]);
            // Count every triangle so discarding cap evidence cannot expose a shared internal edge.
            edge.count++; edge.disk = edge.disk || disk;
        }
    }
    std::vector<std::array<double,4>> out;
    for (const auto& pair : edges) if (pair.second.count == 1 && !pair.second.disk)
        out.push_back({pair.second.a[0], pair.second.a[1], pair.second.b[0], pair.second.b[1]});
    return out;
}

// Purpose: CTS calculateTriangleCoverage floor/ceil vertex alternatives for one pixel centre against
// projected external stroke edges, with boundaryEvidence's raster grid and clip rule (centre inside the
// clip and more than one grid step from its border; clip borders themselves never prove anything).
bool strokeRoundingAmbiguous(const std::vector<std::array<double,4>>& edges, const VulkanFlatPush& push,
        double x, double y, uint32_t vkBits, GLint glBits) {
    require(vkBits >= 4 && vkBits <= 16 && glBits >= 4 && glBits <= 16, "unsupported raster precision proof");
    const double grid = std::ldexp(1.0, -std::min(vkBits, static_cast<uint32_t>(glBits)));
    using Point = std::array<double,2>;
    auto alternatives = [&](Point p) {
        double loX = std::floor(p[0] / grid) * grid, hiX = std::ceil(p[0] / grid) * grid;
        double loY = std::floor(p[1] / grid) * grid, hiY = std::ceil(p[1] / grid) * grid;
        return std::array<Point,4>{Point{loX,loY}, Point{hiX,loY}, Point{hiX,hiY}, Point{loX,hiY}};
    };
    bool ambiguous = false;
    for (const auto& e : edges) {
        auto a = alternatives({e[0], e[1]}), b = alternatives({e[2], e[3]});
        double low = std::numeric_limits<double>::infinity(), high = -low, minX = low, minY = low, maxX = high, maxY = high;
        for (Point pa : a) for (Point pb : b) {
            double cross = (pb[0]-pa[0])*(y-pa[1]) - (pb[1]-pa[1])*(x-pa[0]);
            low = std::min(low, cross); high = std::max(high, cross);
            minX = std::min({minX,pa[0],pb[0]}); minY = std::min({minY,pa[1],pb[1]});
            maxX = std::max({maxX,pa[0],pb[0]}); maxY = std::max({maxY,pa[1],pb[1]});
        }
        if (low <= 0 && high >= 0 && x >= minX && x <= maxX && y >= minY && y <= maxY) { ambiguous = true; break; }
    }
    if (!ambiguous) return false;
    Point corners[] = {projectEvidence(push,push.clip[0],push.clip[1]), projectEvidence(push,push.clip[2],push.clip[1]),
        projectEvidence(push,push.clip[2],push.clip[3]), projectEvidence(push,push.clip[0],push.clip[3])};
    bool clipPositive = true, clipNegative = true; double clip = std::numeric_limits<double>::infinity();
    for (int i = 0; i < 4; ++i) {
        Point a = corners[i], b = corners[(i+1)%4];
        double dx = b[0]-a[0], dy = b[1]-a[1], length = dx*dx + dy*dy;
        double t = length == 0 ? 0 : std::clamp(((x-a[0])*dx + (y-a[1])*dy) / length, 0.0, 1.0);
        clip = std::min(clip, std::hypot(x - a[0] - t*dx, y - a[1] - t*dy));
        double cross = dx*(y-a[1]) - dy*(x-a[0]);
        clipPositive = clipPositive && cross >= 0; clipNegative = clipNegative && cross <= 0;
    }
    return (clipPositive || clipNegative) && clip > grid;
}

// Purpose: the colour the other side of an ambiguous edge produced, looked up in the GLES oracle
// within one pixel (dEQP GLES2 functional.rasterization: "a deviation of 1 pixel in position is allowed").
bool colourWithinOnePixel(const std::vector<uint8_t>& actual, const std::vector<uint8_t>& expected, size_t i) {
    const int px = static_cast<int>((i/4)%size), py = static_cast<int>((i/4)/size);
    for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
        const int nx = px+dx, ny = py+dy;
        if ((dx || dy) && nx >= 0 && ny >= 0 && nx < static_cast<int>(size) && ny < static_cast<int>(size) &&
                !std::memcmp(actual.data()+i, expected.data()+(static_cast<size_t>(ny)*size+nx)*4, 4)) return true;
    }
    return false;
}

// Purpose: preserve exact RGBA/interior checks while reusing the inspected CTS boundary proof.
// Invocation: full-image and damaged-interior comparisons. Contract (the dEQP colour-stack model,
// applied locally, 2026-12-10): a differing pixel is a partial-coverage sample only if BOTH
// (1) its centre is rounding-ambiguous for an EXTERNAL edge of a drawn primitive inside the clip —
// the fill (boundaryEvidence) or a listed stroke (strokeExternalEdges) — and (2) its exact RGBA occurs
// in the GLES oracle within one pixel, i.e. it is the colour the other side of that edge produced.
// Sources (read 2026-12-10): Vulkan primsrast — a sample on an edge shared by two polygons needs only ONE
// to cover it, no tie rule is mandated (pre-rotated frames may flip ties); VK-GL-CTS
// tcuRasterizationVerifier calculateTriangleCoverage + triangle-group colour stack (a partial pixel may
// show any colour of its contributing stack, including what lies under the primitive) and commit
// 3186d2f (shared-edge friend triangle); dEQP GLES2 functional.rasterization ("a deviation of 1 pixel
// in position is allowed"). No background colour/alpha is assumed: fade composites write alpha 207.
// Unknown colours, internal diagonals, dashes, round-cap disks, clip edges and interiors get no tolerance
// or mismatch budget. Negative controls may request only existence of a hard mismatch: stop after its
// first proof. In that mode counts describe the visited prefix only. Positive image comparisons keep the
// default full scan; the pixel predicate and boundary evidence are identical in both modes.
// Verification: every negative interior rejects and every repeated image remains byte-exact.
ImageComparison comparePath(const std::vector<uint8_t>& actual,const std::vector<uint8_t>& expected,
        const VulkanFlatGeometry& geometry,const VulkanFlatPush& push,uint32_t vkBits,GLint glBits,
        const std::vector<EdgeStroke>& strokes={},bool stopAfterHard=false) {
    require(actual.size()==expected.size(),"path image size");
    ImageComparison out;
    std::vector<std::vector<std::array<double,4>>> strokeEdges; bool projected=false;
    for (size_t i=0;i<actual.size();i+=4) {
        if (!std::memcmp(actual.data()+i,expected.data()+i,4)) continue;
        ++out.raw;
        const double x=(i/4)%size+0.5, y=(i/4)/size+0.5;
        bool partial=colourWithinOnePixel(actual,expected,i);
        if (partial) {
            bool edge=boundaryEvidence(geometry,push,x,y,vkBits,glBits,false);
            if (!edge && !strokes.empty()) {
                if (!projected) { for (const auto& s : strokes) strokeEdges.push_back(strokeExternalEdges(s,push)); projected=true; }
                for (const auto& e : strokeEdges) if (strokeRoundingAmbiguous(e,push,x,y,vkBits,glBits)) { edge=true; break; }
            }
            partial=edge;
        }
        if(partial) ++out.partial;else ++out.hard;
        if(stopAfterHard && out.hard) break;
    }
    return out;
}
}
