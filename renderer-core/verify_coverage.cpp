#include "native_coverage.hpp"
#include "native_subtile_mask.hpp"
#include "coverage_plan.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>

// Purpose: exercise the production coverage selector using unchanged captured Apple
// VMP4 payloads, with cold, ancestor-resident and descendant-resident cache states.
// Invocation: host executable <project>/codex-review/tile-data. No Android build.
// Contract: validates all five actual fixtures; owns its local cache and query log.
// Empty caches and eviction are tested states, not fabricated tile responses.
// Verification: fails on wrong lookup order, candidates, duplicate probes or lifetime.
// This is algorithm evidence only: no rendering, networking or frame-time assertion.
namespace {
using Payload = std::vector<std::uint8_t>;
using Key = iosmaps::CoverageKey;
using Cache = std::map<Key, std::shared_ptr<const Payload>>;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::shared_ptr<const Payload> read_tile(const std::filesystem::path& root, Key key) {
    const auto name = "native-standard-z" + std::to_string(key.z) + "-" +
                      std::to_string(key.x) + "-" + std::to_string(key.y) + ".bin";
    std::ifstream input(root / name, std::ios::binary);
    require(input.good(), "Required real fixture is missing");
    auto data = std::make_shared<Payload>(std::istreambuf_iterator<char>(input),
                                          std::istreambuf_iterator<char>());
    require(data->size() >= 4 && (*data)[0] == 'V' && (*data)[1] == 'M' &&
                (*data)[2] == 'P' && (*data)[3] == '4', "Fixture is not VMP4");
    return data;
}
}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "Pass the retained native tile-data directory");
        const Key coarse{10, 301, 384}, middle{12, 1205, 1539};
        const Key north{12, 1205, 1538}, east{12, 1206, 1539}, fine{14, 4821, 6157};
        Cache original;
        for (const auto key : {coarse, middle, north, east, fine}) {
            original.emplace(key, read_tile(argv[1], key));
        }
        Cache resident;
        std::vector<Key> probes;
        auto lookup = [&](Key key) -> std::shared_ptr<const Payload> {
            probes.push_back(key);
            const auto it = resident.find(key);
            return it == resident.end() ? nullptr : it->second;
        };
        resident.emplace(middle, original.at(middle));
        auto result = iosmaps::select_fallback<Payload>(fine, lookup);
        require(result.size() == 1 && result[0].key == middle, "Nearest resident ancestor lost");
        require(probes == std::vector<Key>{{13, 2410, 3078}, middle}, "Ancestor batch order differs");
        const auto retained = result[0].payload;
        resident.clear();
        original.erase(middle);
        require(retained->size() == 46434, "Eviction invalidated retained real payload");

        resident.emplace(coarse, original.at(coarse));
        probes.clear();
        result = iosmaps::select_fallback<Payload>(fine, lookup);
        require(result.size() == 1 && result[0].key == coarse, "Deeper ancestor lost");
        require(probes.size() == 8 && probes[2].z == 15 && probes[6].z == 11 &&
                    probes[7] == coarse, "Two-ancestor/one-descendant interleave differs");

        resident.clear();
        resident.emplace(north, original.at(north));
        resident.emplace(east, original.at(east));
        probes.clear();
        result = iosmaps::select_fallback<Payload>(coarse, lookup);
        require(result.size() == 2 && result[0].key == north && result[1].key == east,
                "Available real descendants were not collected");
        require(std::set<Key>(probes.begin(), probes.end()).size() == probes.size(),
                "A resident-cache key was probed twice");
        for (const auto key : probes) require(key.z >= 5 && key.z <= 13, "Search exceeded native bounds");

        resident.clear();
        probes.clear();
        result = iosmaps::select_fallback<Payload>(coarse, lookup);
        require(result.empty(), "Cold cache manufactured fallback coverage");
        require(probes.size() == 89, "Cold-cache bounded search changed");
        iosmaps::SubtileMask mask(coarse);
        mask.mark(middle);
        require(mask.resolution() == 4 && mask.visible_cells() == 1 && mask.visible(1, 3),
                "Native X-major subtile mapping differs");
        mask.mark(fine);
        require(mask.resolution() == 16 && mask.visible_cells() == 16 &&
                    mask.visible(5, 13) && !mask.visible(0, 0),
                "Refinement erased earlier visible coverage");
        mask.mark(north);
        mask.mark(east);
        mask.mark(east);
        require(mask.resolution() == 16 && mask.visible_cells() == 48,
                "Coarser-region marking or duplicate marking changed coverage");
        auto plan = iosmaps::coverage_plan({middle}, {coarse});
        require(plan == std::vector<int>{0, 0, 1, 3, 2, 4, 4}, "Parent source clip differs");
        plan = iosmaps::coverage_plan({middle}, {coarse, middle, fine});
        require(plan == std::vector<int>{0, 1, 0, 0, 1, 1, 1}, "Exact tile did not replace fallback");
        plan = iosmaps::coverage_plan({coarse}, {north, east});
        require(plan == std::vector<int>{0, 0, 0, 0, 1, 1, 1, 0, 1, 0, 0, 1, 1, 1},
                "Disjoint children were not exposed to the host");
        require(iosmaps::coverage_plan({middle}, {}).empty(), "Empty scene invented geometry");
        std::cout << "5 real VMP4 fixtures; ancestor, descendant, interleave, bounds, "
                     "cold-cache, retained-payload, subtile-mask and integration-plan checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
