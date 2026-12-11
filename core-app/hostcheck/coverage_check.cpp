// Purpose: exercise the production selector on delayed/out-of-order resident arrivals.
// Invocation: core-app.yml on GitHub Actions only. Contract: synthetic residency, real selector;
// disjoint coverage, no stationary loss. Verification: distant parents, mixed descendants,
// valid-empty success, zoom reversals and layer isolation are asserted below.
#include "coverage_plan.hpp"
#include <array>
#include <iostream>
#include <set>
#include <stdexcept>
using namespace iosmaps::core;
namespace {
void require(bool ok, const char* text) { if (!ok) throw std::runtime_error(text); }
TileKey child(TileKey k, unsigned q) { return {k.z + 1, k.x * 2 + (q & 1), k.y * 2 + (q >> 1)}; }
using Cells = std::array<unsigned, 64 * 64>;
Cells cells(const TileKey& root, const CoveragePlan& plan) {
    Cells out{};
    for (const auto& p : plan.pieces) {
        const unsigned scale = 1u << (p.region.z - root.z);
        const unsigned x = p.region.x - root.x * scale, y = p.region.y - root.y * scale;
        for (unsigned ix = x * 64 / scale; ix < (x + 1) * 64 / scale; ++ix)
            for (unsigned iy = y * 64 / scale; iy < (y + 1) * 64 / scale; ++iy) {
                require(ix < 64 && iy < 64, "clip escaped requested region");
                require(++out[ix * 64 + iy] == 1, "overlapping vector fallback");
            }
    }
    return out;
}
}
int main() {
    try {
        const TileKey root{14, 4823, 6158};
        std::set<TileKey> resident;
        const auto on = [&](const TileKey& k) { return resident.count(k) != 0; };
        std::vector<TileKey> retained;
        require(planCoverage(root, on, retained).pieces.empty(), "missing must not count as empty success");
        auto distant = root;
        for (int n = 0; n < 5; ++n) distant = distant.parent();
        resident.insert(distant);
        auto plan = planCoverage(root, on, retained);
        require(plan.missing.empty() && plan.pieces.front().source == distant, "Apple five-level ancestor search");
        resident.clear();
        const auto deep = child(child(root, 0), 3);
        resident.insert(deep);
        plan = planCoverage(root, on, {});
        auto before = cells(root, plan);
        for (const auto& p : plan.pieces) retained.push_back(p.source);
        resident.insert(child(root, 1));
        plan = planCoverage(root, on, retained);
        auto after = cells(root, plan);
        for (std::size_t i = 0; i < before.size(); ++i) require(after[i] >= before[i], "stationary child arrival lost coverage");
        retained.clear();
        for (const auto& p : plan.pieces) retained.push_back(p.source);
        resident.insert(root.parent());
        plan = planCoverage(root, on, retained);
        after = cells(root, plan);
        for (auto v : after) require(v == 1, "parent must fill all remaining holes");
        require(std::any_of(plan.pieces.begin(), plan.pieces.end(), [&](const auto& p) { return p.source == deep; }),
                "parent arrival erased committed detail");
        resident.insert(root); // includes valid empty data: residency is successful content, not nonzero geometry
        plan = planCoverage(root, on, retained);
        require(plan.pieces.size() == 1 && plan.pieces[0].source == root && plan.missing.empty(), "exact empty is ready");
        const auto otherLayer = [](const TileKey&) { return false; };
        require(planCoverage(root, otherLayer, retained).pieces.empty(), "layer/revision lookup isolation");
        resident.clear(); resident.insert(deep);
        plan = planCoverage(root.parent().parent(), on, {deep});
        require(plan.pieces.size() == 1 && plan.pieces[0].source == deep, "zoom-out discarded committed fine coverage");
        // Joint lookup: base/road/detail arrive in any order, but an incomplete family never replaces complete coverage.
        // Invocation: same production selector with complete-family residency; valid-empty siblings count as ready.
        // Verification: every intermediate arrival keeps exactly one full cover and commits together on the final bit.
        std::array<std::set<TileKey>,3> layers;
        for(auto& layer:layers)layer.insert(root.parent());
        const auto together=[&](const TileKey& k){return std::all_of(layers.begin(),layers.end(),[&](const auto& layer){return layer.count(k)!=0;});};
        for(unsigned i=0;i<3;++i){layers[i].insert(root);const auto family=planCoverage(root,together,{root.parent()});
            require(family.missing.empty()&&family.pieces.size()==1,"joint family lost complete fallback");
            require(family.pieces[0].source==(i==2?root:root.parent()),"partial sibling arrival reached screen");}
        // Invocation: production family filter. Contract: fallback cannot introduce an unrequested layer.
        // Verification: source73's Apple minimum12, including both sides and an empty demand.
        struct Source { unsigned layer;TileKey key; };
        const TileKey coarse{11,602,769},fine=child(coarse,0);
        const std::vector<Source> wanted={{0,coarse},{1,coarse},{2,coarse},{4,coarse}};
        const std::vector<Source> fineIds={{0,fine},{1,fine},{2,fine},{3,fine},{4,fine}};
        const auto filtered=requestedFamily(fineIds,wanted);
        require(filtered.size()==4&&std::none_of(filtered.begin(),filtered.end(),[](auto id){return id.layer==3;}),
                "unrequested building source survived below its advertised zoom");
        require(requestedFamily(fineIds,fineIds).size()==5,"available building sibling was removed");
        require(requestedFamily(fineIds,std::vector<Source>{}).empty(),"empty demand gained fallback content");
        std::cout << "coverage: mixed arrivals, five-level parent, empty, isolation, zoom-out and source availability passed\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
