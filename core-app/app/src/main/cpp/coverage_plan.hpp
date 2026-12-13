#pragma once
#include "camera.hpp"
#include <algorithm>
#include <array>
#include <bitset>
#include <vector>

namespace iosmaps::core {
constexpr std::size_t coverageLayers = 5;
using CoverageMask = std::bitset<coverageLayers>;
struct CoverageSource {
    std::uint8_t layer;
    TileKey key;
    bool operator==(const CoverageSource& other) const { return layer == other.layer && key == other.key; }
};
struct CoveragePiece { CoverageSource source; TileKey region, family; };
struct CoverageGap { TileKey region; CoverageMask requiredMissing; };
struct CoveragePlan { std::vector<CoveragePiece> pieces; std::vector<CoverageGap> missing; };
inline bool coverageContains(const TileKey& outer, const TileKey& inner) {
    return inner.z >= outer.z && (inner.x >> (inner.z - outer.z)) == outer.x &&
           (inner.y >> (inner.z - outer.z)) == outer.y;
}

// Purpose: select resident resources with VectorKit24B156's fallback traversal.
// Invocation: regional admission, once per manifest-mapped resource demand.
// Contract: exact first; alternate two ancestors and one missing-child frontier, x-major/y-fast.
// Parent floor max(z,6)-5 and child depth3 come from CollectFallbackTiles0x1b6652520.
// An available ancestor ends the search, retaining children already found. Empty success is available.
// Verification: coverage_check uses actual uploaded resource identities from the Android tour.
template<class Lookup>
std::vector<TileKey> residentFallback(const CoverageSource& wanted, Lookup resident) {
    if (resident(wanted)) return {wanted.key};
    std::vector<TileKey> found, frontier{wanted.key};
    auto parent = wanted.key;
    const int floor = std::max(wanted.key.z, 6) - 5;
    for (int depth = 1; !frontier.empty(); ++depth) {
        for (int probe = 0; probe < 2 && parent.z > floor; ++probe) {
            parent = parent.parent();
            if (resident({wanted.layer, parent})) { found.push_back(parent); return found; }
        }
        if (depth > 3) break;
        std::vector<TileKey> next;
        for (const auto& cell : frontier) for (std::uint32_t q = 0; q < 4; ++q) {
            const TileKey child{cell.z + 1, cell.x * 2 + (q >> 1), cell.y * 2 + (q & 1)};
            if (resident({wanted.layer, child})) found.push_back(child);
            else next.push_back(child);
        }
        frontier = std::move(next);
    }
    return found;
}

// Purpose: admit regional required geometry without waiting for unrelated optional resources.
// Invocation: core addPlaceItems after uploads, with one render-thread/revision residency snapshot.
// Contract: demands are actual manifest resource keys, not native MapDataType IDs. The app adapter
// requires ground/roads, with detail/buildings/POIs optional. Each region needs its complete required
// mask; available optional pieces share its stable structural family. Exact resources outrank fallback;
// otherwise retain the finest source. Previously presented overlapping sources remain eligible for
// advertised layers only (OUR continuity policy). Partition required coverage once; refine each optional
// layer separately inside admitted regions, so optional detail cannot multiply structural draw work. Keep source
// coordinates separate from clips. No I/O, geometry rebuild, upload, delay or Java policy dependency.
// Verification: coverage_check replays real tour upload prefixes and manifest; CI exercises the UI.
template<class Lookup>
CoveragePlan planCoverage(const TileKey& requested,
                          const std::array<std::vector<TileKey>, coverageLayers>& demands,
                          CoverageMask required, Lookup resident,
                          const std::vector<CoverageSource>& retained) {
    struct Candidate { CoverageSource source; bool exact; };
    std::vector<Candidate> candidates;
    const auto add = [&](CoverageSource source, bool exact) {
        if (!coverageContains(source.key, requested) && !coverageContains(requested, source.key)) return;
        auto it = std::find_if(candidates.begin(), candidates.end(), [&](const auto& c) { return c.source == source; });
        if (it == candidates.end()) candidates.push_back({source, exact});
        else it->exact |= exact;
    };
    for (std::uint8_t layer = 0; layer < coverageLayers; ++layer) {
        if (demands[layer].empty()) { required.reset(layer); continue; }
        for (const auto& key : demands[layer]) {
            const CoverageSource wanted{layer, key};
            for (const auto& source : residentFallback(wanted, resident)) add({layer, source}, source == key);
        }
    }
    for (const auto& source : retained)
        if (!demands[source.layer].empty() && resident(source)) add(source, false);
    CoveragePlan plan;
    const auto choose = [&](const TileKey& region) {
        std::array<const Candidate*, coverageLayers> chosen{};
        for (const auto& candidate : candidates) {
            if (!coverageContains(candidate.source.key, region)) continue;
            auto& previous = chosen[candidate.source.layer];
            if (!previous || (candidate.exact && !previous->exact) ||
                (candidate.exact == previous->exact && candidate.source.key.z > previous->source.key.z)) previous = &candidate;
        }
        return chosen;
    };
    const auto finer = [&](const TileKey& region, std::size_t layer, const Candidate* previous) {
        return std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
            return candidate.source.layer == layer && candidate.source.key.z > region.z && coverageContains(region, candidate.source.key) &&
                   (!previous || !previous->exact);
        });
    };
    const auto optional = [&](const auto& self, const TileKey& region, std::size_t layer, const TileKey& family) -> void {
        const auto* selected = choose(region)[layer];
        if (finer(region, layer, selected)) {
            for (std::uint32_t q = 0; q < 4; ++q)
                self(self, {region.z + 1, region.x * 2 + (q >> 1), region.y * 2 + (q & 1)}, layer, family);
        } else if (selected) plan.pieces.push_back({selected->source, region, family});
    };
    const auto visit = [&](const auto& self, const TileKey& region) -> void {
        const auto chosen = choose(region);
        CoverageMask ready;
        bool subdivide = false;
        for (std::size_t layer = 0; layer < coverageLayers; ++layer) if (required.test(layer)) {
            if (chosen[layer]) ready.set(layer);
            subdivide |= finer(region, layer, chosen[layer]);
        }
        if (subdivide) {
            for (std::uint32_t q = 0; q < 4; ++q)
                self(self, {region.z + 1, region.x * 2 + (q >> 1), region.y * 2 + (q & 1)});
            return;
        }
        const auto missing = required & ~ready;
        if (missing.any()) { plan.missing.push_back({region, missing}); return; }
        // Family follows actual structural resolution, not camera/requested LOD or optional arrivals.
        const TileKey* family = nullptr;
        for (std::size_t layer = 0; layer < coverageLayers; ++layer)
            if (required.test(layer) && chosen[layer] && (!family || chosen[layer]->source.key.z > family->z))
                family = &chosen[layer]->source.key;
        for (std::size_t layer = 0; layer < coverageLayers; ++layer) {
            if (required.test(layer) && chosen[layer])
                plan.pieces.push_back({chosen[layer]->source, region, *family});
            else if (!required.test(layer) && !demands[layer].empty())
                optional(optional, region, layer, family ? *family : region);
        }
    };
    visit(visit, requested);
    return plan;
}
}  // namespace iosmaps::core
