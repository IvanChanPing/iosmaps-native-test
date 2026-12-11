#pragma once
#include "camera.hpp"
#include "../../../../../renderer-core/native_coverage.hpp"
#include <algorithm>
#include <memory>
#include <vector>

namespace iosmaps::core {
struct CoveragePiece { TileKey source, region; };
struct CoveragePlan { std::vector<CoveragePiece> pieces; std::vector<TileKey> missing; };

// Purpose: adapt the canonical Apple resident search into disjoint drawable regions.
// Invocation: core frame planning and CI coverage_check use the same selector.
// Contract: lookup is one layer/revision snapshot, including successful empty tiles.
// Keep previously presented resident sources during refinement (our continuity policy),
// then partition only where finer candidates exist. No I/O, missing-cell substitution,
// geometry construction or overlapping parent/child drawing. Exact data wins.
// Verification: CI tests mixed-depth arrivals, distant ancestors and stationary loss.
template <class Lookup>
CoveragePlan planCoverage(const TileKey& requested, Lookup resident, const std::vector<TileKey>& retained) {
    CoveragePlan plan;
    if (resident(requested)) { plan.pieces.push_back({requested, requested}); return plan; }
    const auto contains = [](const TileKey& outer, const TileKey& inner) {
        return inner.z >= outer.z && (inner.x >> (inner.z - outer.z)) == outer.x &&
               (inner.y >> (inner.z - outer.z)) == outer.y;
    };
    const auto present = std::make_shared<const bool>(true);
    const auto candidates = iosmaps::select_fallback<bool>(
        {static_cast<unsigned>(requested.z), requested.x, requested.y},
        [&](const iosmaps::CoverageKey& k) {
            return resident({static_cast<int>(k.z), k.x, k.y}) ? present : std::shared_ptr<const bool>{};
        });
    std::vector<TileKey> keys;
    for (const auto& c : candidates) keys.push_back({static_cast<int>(c.key.z), c.key.x, c.key.y});
    for (const auto& k : retained)
        if ((contains(k, requested) || contains(requested, k)) && resident(k) &&
            std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
    const auto visit = [&](const auto& self, const TileKey& region) -> void {
        const TileKey* source = nullptr;
        bool finer = false;
        for (const auto& k : keys) {
            if (contains(k, region) && (!source || k.z > source->z)) source = &k;
            if (k.z > region.z && contains(region, k)) finer = true;
        }
        if (finer) {
            for (std::uint32_t q = 0; q < 4; ++q)
                self(self, {region.z + 1, region.x * 2 + (q & 1), region.y * 2 + (q >> 1)});
        } else if (source) plan.pieces.push_back({*source, region});
        else plan.missing.push_back(region);
    };
    visit(visit, requested);
    return plan;
}
}  // namespace iosmaps::core
