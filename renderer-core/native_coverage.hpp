#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace iosmaps {

// Purpose: canonical Mercator tile identity for the native coverage selector.
// Invocation: callers normalize world wrapping before querying resident layer data.
// Contract: one source/layer/revision per lookup; coordinates are unsigned XYZ.
// Verification: verify_coverage.cpp uses retained native VMP4 tile identities.
struct CoverageKey {
    unsigned z;
    std::uint32_t x;
    std::uint32_t y;

    bool operator==(const CoverageKey& other) const {
        return z == other.z && x == other.x && y == other.y;
    }
    bool operator<(const CoverageKey& other) const {
        if (z != other.z) return z < other.z;
        if (x != other.x) return x < other.x;
        return y < other.y;
    }
};

// Purpose: keep original data alive while a later scene assembler consumes fallback.
// Invocation: select_fallback returns these resident candidates in discovery order.
// Contract: shared immutable payload; not a draw list or a statement of full coverage.
// The scene assembler must apply its layer policy and non-overlapping clip masks.
// Verification: host check clears its resident cache while retaining the result.
template <class Payload>
struct CoverageCandidate {
    CoverageKey key;
    std::shared_ptr<const Payload> payload;
};

// Purpose: port the bounded ancestor/descendant lookup from original VectorKit
// TileAdjustmentHelpers::getFallbackDataForTile, entry 0x1b6652520, iOS24B156.
// Invocation: only after the requested tile is unavailable; lookup reads resident
// data without starting I/O. Caller supplies one consistent layer/revision snapshot.
// Contract: try two ancestors, then one breadth-first descendant level, repeating.
// Ancestor floor=max(requested.z,6)-5; descendants stop at requested.z+3. Return on
// the first resident ancestor or once every descendant frontier cell is covered.
// Resident child nodes are retained but never expanded. Candidate overlap is
// deliberate: Apple's separate FallbackCollector/scene clipping resolves it.
// Safety adaptation: reject noncanonical XYZ and stop at zoom30, matching the
// current host manifest admission limit. This does not assert behavior for Apple's
// unsupported zooms, other projections, missing layers, or scene publication.
// Verification: original pseudocode ev_e2c1638504a7373d362d9175f1d1b63c83deafd4ce6c3fa76b3d3eb45eb6f18e;
// assembly ev_80cc10c2f47ecaf4a6e67a6d7dde9dac710049bf1e060179b12f596f0ac4270f.
// Real-payload host tests are in verify_coverage.cpp; Android integration is separate.
template <class Payload, class Lookup>
std::vector<CoverageCandidate<Payload>> select_fallback(CoverageKey requested,
                                                       Lookup lookup) {
    constexpr unsigned max_coordinate_zoom = 30;
    constexpr unsigned ancestor_floor_origin = 6;
    constexpr unsigned ancestor_depth = 5;
    constexpr unsigned descendant_depth = 3;
    constexpr unsigned ancestor_batch = 2;
    if (requested.z > max_coordinate_zoom ||
        requested.x >= (std::uint64_t{1} << requested.z) ||
        requested.y >= (std::uint64_t{1} << requested.z)) {
        throw std::invalid_argument("Coverage requires canonical Mercator XYZ");
    }
    const unsigned minimum = std::max(requested.z, ancestor_floor_origin) - ancestor_depth;
    const unsigned maximum = std::min(max_coordinate_zoom, requested.z + descendant_depth);
    unsigned ancestor = requested.z;
    unsigned descendant = requested.z;
    std::vector<CoverageKey> frontier{requested};
    std::vector<CoverageCandidate<Payload>> result;
    while (!frontier.empty() && (ancestor > minimum || descendant < maximum)) {
        const unsigned stop = std::max(minimum, ancestor > ancestor_batch
                                                  ? ancestor - ancestor_batch : 0U);
        while (ancestor > stop) {
            --ancestor;
            const unsigned shift = requested.z - ancestor;
            CoverageKey key{ancestor, requested.x >> shift, requested.y >> shift};
            auto payload = lookup(key);
            if (payload) {
                result.push_back({key, std::move(payload)});
                return result;
            }
        }
        if (descendant < maximum) {
            std::vector<CoverageKey> missing;
            missing.reserve(frontier.size() * 4);
            for (const auto& parent : frontier) {
                for (unsigned quadrant = 0; quadrant < 4; ++quadrant) {
                    CoverageKey child{parent.z + 1, parent.x * 2 + quadrant / 2,
                                      parent.y * 2 + quadrant % 2};
                    auto payload = lookup(child);
                    if (payload) result.push_back({child, std::move(payload)});
                    else missing.push_back(child);
                }
            }
            frontier = std::move(missing);
            ++descendant;
        }
    }
    return result;
}

}  // namespace iosmaps
