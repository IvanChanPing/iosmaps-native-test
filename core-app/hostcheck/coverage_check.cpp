// Purpose: check production admission using real Android GPU uploads and the actual manifest.
// Invocation: coverage_check manifest.pb logcat4.txt tour-pid [--geometry-first] after the tour or on its capture.
// Contract: use the canonical session report's tour PID; require one generation and no restart. Evictions are replayed
// in log order from the per-tile "vk evict tile" lines (far/budget/trim); every counted pipeline eviction needs one.
// Replay every actual upload prefix independently at every actually uploaded road region, including
// final residency. This checks planner inputs, not reconstructed camera frames. No fabricated availability.
// Verification: source provenance, required masks, optional independence, sparse LOD, disjoint clips
// and stationary continuity. Actual presentation remains the separate Android UI tour's responsibility.
#include "coverage_plan.hpp"
#include "apple_tiles.hpp"
#include <cmath>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>
using namespace iosmaps::core;
namespace {
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
struct Upload { CoverageSource source; std::uint64_t revision; };
struct Eviction { std::size_t before; CoverageSource source; std::uint64_t revision; };
struct Process { std::vector<Upload> uploads; std::vector<Eviction> evictions; std::array<std::set<TileKey>,coverageLayers> uploaded;
    std::size_t countedEvictions=0,trimEvictions=0; unsigned starts=0,textPrepared=0,textBeforeGeometry=0; };
double area(TileKey key) { return std::ldexp(1.0, -2 * key.z); }
std::array<std::vector<TileKey>,coverageLayers> demands(const apple::Manifest& manifest, TileKey region) {
    std::array<std::vector<TileKey>,coverageLayers> out;
    const apple::Tileset* sets[]={&manifest.base,&manifest.roads,&manifest.detail,&manifest.buildings,&manifest.pois};
    for (std::size_t layer=0;layer<coverageLayers;++layer) {
        int z;std::uint32_t x,y;
        if (apple::resourceTile(*sets[layer],region.z,region.x,region.y,z,x,y)) out[layer].push_back({z,x,y});
    }
    return out;
}
}
int main(int argc,char** argv) {
    try {
        require(argc==4||(argc==5&&std::string(argv[4])=="--geometry-first"),"usage: coverage_check manifest.pb logcat4.txt tour-pid [--geometry-first]");
        std::ifstream mf(argv[1],std::ios::binary);
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(mf)),{});
        require(!bytes.empty(),"captured manifest absent");
        const auto manifest=apple::readManifest(bytes.data(),bytes.size());
        std::ifstream log(argv[2]);require(bool(log),"real tour log absent");
        const std::map<std::string,std::uint8_t> layers={{"base",0},{"roads",1},{"detail",2},{"buildings",3},{"pois",4}};
        const std::regex prefix(R"(^\S+\s+\S+\s+(\d+)\s+\d+\s+\S+\s+iosmapscore\s*:\s*(.*)$)");
        const std::regex upload(R"(vk upload tile (\d+)/(\d+)/(\d+) (base|roads|detail|buildings|pois) .*revision=(\d+))");
        const std::regex text(R"(text tile id=(\d+)/(\d+)/(\d+) (base|roads|detail|buildings|pois) kind=)");
        const std::regex evicted(R"(evicted=([1-9][0-9]*))");
        const std::regex evictTile(R"(vk evict tile (\d+)/(\d+)/(\d+) (base|roads|detail|buildings|pois) revision=(\d+) bytes=\d+ reason=(far|budget|trim))");
        std::map<unsigned,Process> processes;
        std::string line;std::smatch match;
        while(std::getline(log,line)) if(std::regex_match(line,match,prefix)) {
            auto& process=processes[std::stoul(match[1])];const std::string body=match[2];
            if(body.find("session start ")!=std::string::npos)++process.starts;
            if(std::regex_search(body,match,evicted))process.countedEvictions+=std::stoull(match[1]);
            if(std::regex_search(body,match,evictTile)) {
                process.evictions.push_back({process.uploads.size(),{layers.at(match[4]),{std::stoi(match[1]),std::uint32_t(std::stoul(match[2])),std::uint32_t(std::stoul(match[3]))}},std::stoull(match[5])});
                if(match[6]=="trim")++process.trimEvictions;
            }
            if(std::regex_search(body,match,upload)) {
                const Upload event{{layers.at(match[4]),{std::stoi(match[1]),std::uint32_t(std::stoul(match[2])),std::uint32_t(std::stoul(match[3]))}},std::stoull(match[5])};
                process.uploads.push_back(event);process.uploaded[event.source.layer].insert(event.source.key);
            }
            if(std::regex_search(body,match,text)) {
                ++process.textPrepared;
                if(!process.uploaded[layers.at(match[4])].count({std::stoi(match[1]),std::uint32_t(std::stoul(match[2])),std::uint32_t(std::stoul(match[3]))}))++process.textBeforeGeometry;
            }
        }
        const auto chosen=processes.find(std::stoul(argv[3]));
        require(chosen!=processes.end()&&!chosen->second.uploads.empty(),"no real GPU uploads parsed");
        const auto& process=chosen->second;
        require(process.starts<=1,"trace residency needs restart reconciliation");
        require(process.evictions.size()-process.trimEvictions>=process.countedEvictions,"pipeline evictions without per-tile evict lines");
        // Purpose: catch the actual worker/publication gate that held a built coarse tile for font shaping.
        // Invocation: new-build Actions trace. Contract: real text preparations must follow their actual GPU
        // upload in the same process/generation; old captures deliberately fail this additional ordering gate.
        // Verification: Build48 capture is the red reference; the new Android run must supply the green evidence.
        if(argc==5)require(process.textPrepared>0&&process.textBeforeGeometry==0,"optional text preparation preceded drawable geometry");
        const auto revision=process.uploads.front().revision;
        std::set<TileKey> roadRegions;
        for(const auto& event:process.uploads) {
            require(event.revision==revision,"mixed generations cannot share a residency snapshot");
            if(event.source.layer==1)roadRegions.insert(event.source.key);
        }
        require(!roadRegions.empty(),"no actual road region");
        std::array<std::set<TileKey>,coverageLayers> resident;
        struct Previous { std::vector<CoverageSource> sources; double area=0; };
        std::map<TileKey,Previous> previousRegions;
        std::size_t checks=0,publishedWithoutOptional=0,mixedLod=0;
        CoverageMask required;required.set(0);required.set(1);
        const auto check=[&](TileKey region,const std::vector<CoverageSource>& previous) {
            const auto wanted=demands(manifest,region);
            const auto on=[&](const CoverageSource& source){return resident[source.layer].count(source.key)!=0;};
            auto plan=planCoverage(region,wanted,required,on,previous);
            // Purpose: catch optional refinement multiplying unchanged structural draw work.
            // Invocation: every real upload-prefix case. Contract: exact resident ground/roads covering
            // this cell each need one clip, independent of optional finer resources. Verification: real captures.
            const bool exactStructure=std::all_of(wanted.begin(),wanted.begin()+2,[&](const auto& keys){
                const auto layer=std::size_t(&keys-wanted.data());
                return keys.size()==1&&coverageContains(keys.front(),region)&&on({std::uint8_t(layer),keys.front()});});
            if(exactStructure)for(unsigned layer=0;layer<2;++layer)
                require(std::count_if(plan.pieces.begin(),plan.pieces.end(),[&](const auto& p){return p.source.layer==layer;})==1,
                        "optional refinement multiplied exact structural draw pieces");
            for(std::size_t i=0;i<plan.pieces.size();++i) {
                const auto& piece=plan.pieces[i];
                require(on(piece.source),"published source not uploaded in this process/generation");
                require(coverageContains(region,piece.region)&&coverageContains(piece.source.key,piece.region),"source/region clip escaped");
                for(std::size_t j=0;j<i;++j) if(plan.pieces[j].source.layer==piece.source.layer)
                    require(!coverageContains(piece.region,plan.pieces[j].region)&&!coverageContains(plan.pieces[j].region,piece.region),"same-layer regions overlap");
                for(unsigned layer=0;layer<2;++layer) if(!wanted[layer].empty()) {
                    const auto partner=std::find_if(plan.pieces.begin(),plan.pieces.end(),[&](const auto& p){return p.source.layer==layer&&coverageContains(p.region,piece.region);});
                    require(partner!=plan.pieces.end(),"region admitted without required geometry");
                    mixedLod+=partner->source.key.z!=piece.source.key.z;
                }
            }
            if(!plan.pieces.empty()) for(unsigned layer=2;layer<coverageLayers;++layer)
                if(!wanted[layer].empty()&&std::none_of(plan.pieces.begin(),plan.pieces.end(),[&](const auto& p){return p.source.layer==layer;}))++publishedWithoutOptional;
            ++checks;return plan;
        };
        // Purpose: replay GPU evictions between uploads (owner memory item 1 made far/over-budget tiles leave the GPU).
        // Contract: an evicted source stops being resident; a region whose previous selection used it restarts its
        // stationary-continuity baseline (the camera moved away, so losing it is intended). Verification: CI tour trace.
        std::size_t nextEviction=0,evictionsApplied=0,continuityResets=0;
        const auto applyEvictions=[&](std::size_t before) {
            while(nextEviction<process.evictions.size()&&process.evictions[nextEviction].before<=before) {
                const auto& ev=process.evictions[nextEviction++];
                require(ev.revision==revision,"eviction from another generation");
                const bool wasResident=resident[ev.source.layer].erase(ev.source.key)==1;
                require(wasResident||process.starts==0,"evicted tile was never uploaded in this process");
                for(auto& entry:previousRegions)
                    if(std::find(entry.second.sources.begin(),entry.second.sources.end(),ev.source)!=entry.second.sources.end()) {
                        entry.second.sources.clear();entry.second.area=0;++continuityResets;
                    }
                ++evictionsApplied;
            }
        };
        for(std::size_t i=0;i<process.uploads.size();++i) {
            applyEvictions(i);
            const auto& event=process.uploads[i];
            resident[event.source.layer].insert(event.source.key);
            for(const auto& region:roadRegions) {
                auto& previous=previousRegions[region];
                const auto plan=check(region,previous.sources);
                std::vector<CoverageSource> selected;
                double covered=0;
                for(const auto& piece:plan.pieces) {
                    if(piece.source.layer==0)covered+=area(piece.region);
                    if(std::find(selected.begin(),selected.end(),piece.source)==selected.end())selected.push_back(piece.source);
                }
                require(covered+area(region)*1e-10>=previous.area,"actual upload prefix lost stationary structural coverage");
                previous.sources=std::move(selected);previous.area=covered;
            }
        }
        applyEvictions(process.uploads.size());
        require(publishedWithoutOptional>0,"capture did not exercise optional-independent publication");
        require(mixedLod>0,"capture did not exercise distinct actual resource LODs");
        std::cout<<"real regional coverage: pid="<<chosen->first<<" uploads="<<process.uploads.size()<<" checks="<<checks
                 <<" road regions="<<roadRegions.size()<<" optional-independent="<<publishedWithoutOptional<<" mixed-LOD="<<mixedLod
                 <<" evictions="<<evictionsApplied<<" (trim "<<process.trimEvictions<<", counted "<<process.countedEvictions
                 <<") continuity resets="<<continuityResets<<" text prepared="<<process.textPrepared<<" text-before-geometry="<<process.textBeforeGeometry<<'\n';
        return 0;
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
