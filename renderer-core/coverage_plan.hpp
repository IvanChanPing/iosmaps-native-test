#pragma once

#include "native_subtile_mask.hpp"
#include <map>

namespace iosmaps {

// Purpose: adapt the recovered selector/mask to the demo's atomic decoded tiles.
// Invocation: NativeCoverage JNI supplies requested XYZ and resident snapshot keys.
// Contract: seven integers per draw: request index, resident index, x0,y0,x1,y1,
// mask resolution. Exact wins; otherwise a resident ancestor covers the request;
// only when no ancestor exists are disjoint resident descendants drawn. This is
// the test host's complete-tile policy, not Apple's unresolved per-layer grouping.
// No I/O, geometry copying, retained JNI state, or Android dependency. Parent masks
// use the original five-level limit; descendants use their entire source tile.
// Verification: verify_coverage.cpp exercises this same adapter with real tile keys.
inline std::vector<int> coverage_plan(const std::vector<CoverageKey>& requested,
                                      const std::vector<CoverageKey>& resident) {
    std::map<CoverageKey, std::shared_ptr<const int>> available;
    for (std::size_t i = 0; i < resident.size(); ++i) {
        SubtileMask validate(resident[i]);
        available.emplace(resident[i], std::make_shared<const int>(static_cast<int>(i)));
    }
    auto lookup = [&](CoverageKey key) -> std::shared_ptr<const int> {
        auto it = available.find(key);
        return it == available.end() ? nullptr : it->second;
    };
    std::vector<int> output;
    for (std::size_t i = 0; i < requested.size(); ++i) {
        const auto key = requested[i];
        SubtileMask validate(key);
        std::vector<CoverageCandidate<int>> selected;
        auto exact = lookup(key);
        if (exact) selected.push_back({key, exact});
        else selected = select_fallback<int>(key, lookup);
        auto parent = std::find_if(selected.begin(), selected.end(),
                                  [&](const auto& item) { return item.key.z < key.z; });
        if (parent != selected.end()) {
            const auto kept = *parent;
            selected.assign(1, kept);
        }
        for (const auto& item : selected) {
            int x0 = 0, y0 = 0, x1 = 1, y1 = 1, resolution = 1;
            if (item.key.z < key.z) {
                SubtileMask mask(item.key);
                mask.mark(key);
                resolution = static_cast<int>(mask.resolution());
                x0 = y0 = resolution;
                x1 = y1 = 0;
                for (int x = 0; x < resolution; ++x) {
                    for (int y = 0; y < resolution; ++y) {
                        if (!mask.visible(x, y)) continue;
                        x0 = std::min(x0, x); y0 = std::min(y0, y);
                        x1 = std::max(x1, x + 1); y1 = std::max(y1, y + 1);
                    }
                }
            }
            output.insert(output.end(), {static_cast<int>(i), *item.payload,
                                         x0, y0, x1, y1, resolution});
        }
    }
    return output;
}

}  // namespace iosmaps
