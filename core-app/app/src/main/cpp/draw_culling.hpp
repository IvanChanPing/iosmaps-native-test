#pragma once
#include "scene.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace iosmaps::core {
using CullRect = std::array<float, 4>;

// Purpose: refine native quarter-tile candidates before per-batch projection/scissor work.
// Invocation: flat building pass and real-source host verifier. Contract: use the conservatively
// padded inverse view; invalid/unbounded metadata remains drawable. Inclusive edges preserve order.
// Verification: compare against full real-batch bounds traversal; final pixel scissor remains authoritative.
inline bool buildingIntersects(const DrawBatch& batch,const CullRect& view){
    const auto& r=batch.bounds;
    return !batch.bounded||r[0]>r[2]||r[1]>r[3]||
        !std::all_of(r.begin(),r.end(),[](float v){return std::isfinite(v);})||
        !(r[0]>view[2]||r[2]<view[0]||r[1]>view[3]||r[3]<view[1]);
}

// Purpose: select the same quarter-tile cells as VectorKit's flat-building view test.
// Invocation: retained building batches on upload/restyle, then each acquired map frame.
// Contract: 4x4 grid from24B156 CullingGrid::intersectedCellsForView,0x1b67ec868;
// cell bits follow its observed winding. Inclusive edges conservatively keep touching geometry.
// Invalid/out-of-tile features stay in the unconditional list. Selection preserves every original
// batch index exactly once, including stencil/cover/outline order; geometry and disk bytes never change.
// Verification: content_check compares selected real/synthetic batches with the original linear path.
class DrawCullingGrid {
    std::array<std::vector<std::size_t>, 16> cells_;
    std::vector<std::size_t> unconditional_;
    std::vector<std::uint16_t> masks_;
    float halfWidth_ = 0;
    static bool valid(const CullRect& r) {
        return std::all_of(r.begin(), r.end(), [](float v) { return std::isfinite(v); }) &&
               r[0] <= r[2] && r[1] <= r[3];
    }
public:
    static std::uint16_t cellsForRect(const CullRect& view) {
        if (!valid(view)) return 0xffff;
        constexpr unsigned bits[4][4] = {{0, 1, 4, 5}, {3, 2, 7, 6}, {12, 13, 8, 9}, {15, 14, 11, 10}};
        std::uint16_t mask = 0;
        for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x)
            if (view[0] <= (x + 1) / 4.f && view[2] >= x / 4.f &&
                view[1] <= (y + 1) / 4.f && view[3] >= y / 4.f)
                mask |= std::uint16_t(1u << bits[y][x]);
        return mask;
    }
    void build(const std::vector<DrawBatch>& batches) {
        for (auto& cell : cells_) cell.clear();
        unconditional_.clear(); masks_.clear(); masks_.reserve(batches.size()); halfWidth_ = 0;
        for (std::size_t i = 0; i < batches.size(); ++i) {
            const auto& b = batches[i];
            halfWidth_ = std::isfinite(b.halfWidthPt) ? std::max(halfWidth_, b.halfWidthPt) :
                         std::numeric_limits<float>::infinity();
            const auto& r = b.bounds;
            const bool outside = !b.bounded || !valid(r) || r[0] < 0 || r[1] < 0 || r[2] > 1 || r[3] > 1;
            const auto mask = outside ? std::uint16_t{0xffff} : cellsForRect(r);
            masks_.push_back(mask);
            if (mask == 0xffff) { unconditional_.push_back(i); continue; }
            for (unsigned cell = 0; cell < 16; ++cell) if (mask & (1u << cell)) cells_[cell].push_back(i);
        }
    }
    std::size_t size() const { return masks_.size(); }
    float halfWidth() const { return halfWidth_; }
    template<class Draw> void each(const CullRect& view, std::vector<std::size_t>& scratch, Draw&& draw) const {
        const auto mask = cellsForRect(view);
        // Broad views use the compact masks directly; avoid collecting/sorting most of the tile.
        // Sparse views visit only intersected cells. Scratch belongs to the renderer and keeps its capacity.
        if (mask == 0xffff || __builtin_popcount(unsigned(mask)) > 8) {
            for (std::size_t i = 0; i < masks_.size(); ++i)
                if (masks_[i] == 0xffff || (masks_[i] & mask)) draw(i);
            return;
        }
        scratch.assign(unconditional_.begin(), unconditional_.end());
        for (unsigned cell = 0; cell < 16; ++cell) if (mask & (1u << cell))
            scratch.insert(scratch.end(), cells_[cell].begin(), cells_[cell].end());
        std::sort(scratch.begin(), scratch.end());
        scratch.erase(std::unique(scratch.begin(), scratch.end()), scratch.end());
        for (auto index : scratch) draw(index);
    }
};

// Purpose: inverse-project the visible ground rectangle before the native-size cell query.
// Invocation: VkRenderer's flat-building pass. Contract: same miter, pixel and packed-position padding
// as its final batch scissor; fallback clip is in unprojected logical pixels, groundCos expands the
// oblique view. Outward rounding prevents border loss; invalid transforms conservatively select all.
// Verification: content_check varies view size, signs, pan, scale, density, clipping and ground projection.
inline CullRect buildingView(const float transform[4], const float quant[4], const float* clip,
                             float width, float height, float density, float groundCos, float halfWidth) {
    const auto all = [] { const auto v = std::numeric_limits<float>::infinity(); return CullRect{-v, -v, v, v}; };
    if (!(width > 0 && height > 0 && density > 0 && groundCos > 0) ||
        !std::isfinite(halfWidth) || !transform[0] || !transform[1]) return all();
    for (unsigned i = 0; i < 4; ++i) if (!std::isfinite(transform[i]) || !std::isfinite(quant[i])) return all();
    double x0 = 0, x1 = width, y0 = (height - height / double(groundCos)) / 2,
           y1 = (height + height / double(groundCos)) / 2;
    if (clip) {
        x0 = std::max(x0, double(clip[0])); y0 = std::max(y0, double(clip[1]));
        x1 = std::min(x1, double(clip[2])); y1 = std::min(y1, double(clip[3]));
    }
    const double pad = 2 * double(halfWidth) * density + 1 +
        std::max(std::abs(double(transform[0]) * quant[0]) * width,
                 std::abs(double(transform[1]) * quant[1]) * height) / 65534;
    const double a = (2 * (x0 - pad) / width - 1 - transform[2]) / transform[0];
    const double b = (2 * (x1 + pad) / width - 1 - transform[2]) / transform[0];
    const double c = (2 * (y0 - pad) / height - 1 - transform[3]) / transform[1];
    const double d = (2 * (y1 + pad) / height - 1 - transform[3]) / transform[1];
    const float inf = std::numeric_limits<float>::infinity();
    return {std::nextafter(float(std::min(a, b)), -inf), std::nextafter(float(std::min(c, d)), -inf),
            std::nextafter(float(std::max(a, b)), inf), std::nextafter(float(std::max(c, d)), inf)};
}

// Purpose: bind the visibility index to the exact styled-batch generation that produced it.
// Invocation: both initial upload and setStyle, including cache reload and nearest-zoom fallback.
// Contract: move/replace/prune batches and index together; never retain pointers into a replaced vector.
// Verification: content_check restyles and replacement selection; source review of both renderer entry points.
struct PreparedBatches {
    std::vector<DrawBatch> batches;
    DrawCullingGrid visibility;
    PreparedBatches() = default;
    PreparedBatches(std::vector<DrawBatch> input, bool buildings) : batches(std::move(input)) {
        if (buildings) visibility.build(batches);
    }
};
// Purpose: share identical draw ranges, bounds and their culling index across retained style zooms.
// Invocation: upload/restyle on render thread; Contract: compare every semantic field, never struct padding.
// No cross-tile interning or global cache; existing nearest-four-zoom pruning owns lifetime.
// Verification: real source building/style checks and exact field equality; geometry/disk format unchanged.
inline std::shared_ptr<const PreparedBatches> sharePreparedBatches(std::vector<DrawBatch> input,bool buildings,
        const std::map<int,std::shared_ptr<const PreparedBatches>>& retained){
    const auto fields=[](const DrawBatch& b){return std::tie(b.kind,b.first,b.count,b.argb,b.halfWidthPt,b.order,
        b.pass,b.stripe,b.widthInTileUnits,b.bounds,b.bounded);};
    for(const auto& entry:retained){const auto& old=entry.second->batches;
        if(input.size()==old.size()&&std::equal(input.begin(),input.end(),old.begin(),
                [&](const auto& a,const auto& b){return fields(a)==fields(b);}))return entry.second;}
    return std::make_shared<const PreparedBatches>(std::move(input),buildings);
}
}
