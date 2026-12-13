// Purpose: exercise retained draw sharing and precise culling using an unmodified captured Apple building tile.
// Invocation: retained_work_check live.styl style73.vmp4. Contract: source bounds supply every query;
// no fabricated geometry, mocked renderer or new cache representation. Comparison preserves ordered batch IDs.
// Verification: prints actual source cases, broad/refined visits and distinct retained payload bytes.
#include "draw_culling.hpp"
#include "mesh.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>
using namespace iosmaps::core;
static std::vector<std::uint8_t> read(const char* path){
    std::ifstream input(path,std::ios::binary);
    if(!input)throw std::runtime_error("missing captured input");
    return {std::istreambuf_iterator<char>(input),{}};
}
int main(int argc,char** argv){try{
    if(argc!=3)throw std::runtime_error("usage: retained_work_check live.styl style73.vmp4");
    const auto sheetBytes=read(argv[1]),tileBytes=read(argv[2]);
    std::shared_ptr<const style::Sheet> sheet=style::Sheet::parse(sheetBytes.data(),sheetBytes.size());
    const auto chapter=readTileChapter(tileBytes.data(),tileBytes.size(),142);
    if(chapter.empty())throw std::runtime_error("real building chapter missing");
    const auto topology=iosmaps::building_topology(chapter.data(),chapter.size());
    const auto mesh=buildFootprintMesh(topology,sheet);
    std::map<int,std::shared_ptr<const PreparedBatches>> retained;
    std::size_t cases=0,broad=0,refined=0,logicalBytes=0,uniqueBytes=0,shared=0;
    std::set<const PreparedBatches*> owners;
    std::vector<std::size_t> scratch,expected,actual;
    for(int zoom=0;zoom<24;++zoom){
        auto styled=styleMesh(*mesh.style,zoom);
        auto prepared=sharePreparedBatches(styled.batches,true,retained);
        for(const auto& old:retained)if(old.second==prepared){++shared;break;}
        retained[zoom]=prepared;
        while(retained.size()>4)retained.erase(retained.begin());
        if(prepared->batches.size()!=styled.batches.size())throw std::runtime_error("shared range count changed");
        // Every real batch supplies an actual geographic query, including repeated stencil/cover bounds.
        for(const auto& region:styled.batches){if(!region.bounded)continue;
            const auto view=region.bounds;expected.clear();actual.clear();
            for(std::size_t i=0;i<styled.batches.size();++i){const auto& b=styled.batches[i];const auto& r=b.bounds;
                if(!b.bounded||!(r[2]<view[0]||r[0]>view[2]||r[3]<view[1]||r[1]>view[3]))expected.push_back(i);}
            prepared->visibility.each(view,scratch,[&](std::size_t i){++broad;
                if(buildingIntersects(prepared->batches[i],view)){actual.push_back(i);++refined;}});
            if(actual!=expected)throw std::runtime_error("precise selection dropped/reordered a real batch");
            ++cases;
        }
    }
    for(const auto& entry:retained){logicalBytes+=entry.second->batches.size()*sizeof(DrawBatch);
        if(owners.insert(entry.second.get()).second)uniqueBytes+=entry.second->batches.size()*sizeof(DrawBatch);}
    if(!cases||!shared||refined>=broad||uniqueBytes>logicalBytes)throw std::runtime_error("real workload did not exercise optimization");
    std::cout<<"real cases="<<cases<<" broad="<<broad<<" refined="<<refined<<" shared_zoom_rows="<<shared
             <<" retained_logical_bytes="<<logicalBytes<<" unique_payload_bytes="<<uniqueBytes<<" PASS\n";
    return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
