// Purpose: exercise the exact source footprint and road-letter/collision owners used by the app.
// Invocation: Actions only, live.styl real-style73.vmp4 output.imc. Contract: real Apple topology plus a courtyard fixture;
// no mocked renderer, unchanged packed geometry across zoom/cache reload. Verification: assertions below, pixels by tour.
#include "mesh.hpp"
#include "label_layout.hpp"
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
using namespace iosmaps::core;
namespace {
void require(bool v,const char* why){if(!v)throw std::runtime_error(why);}
std::vector<std::uint8_t> bytes(const char* p){std::ifstream in(p,std::ios::binary);require(bool(in),"fixture missing");return {std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>()};}
void roundtrip(const TileMesh& m,const char* path){
    std::string error;if(!writeMesh(path,m,error))throw std::runtime_error(error);
    TileMesh loaded;if(!readMesh(path,3,m.style->sheet,loaded,error))throw std::runtime_error(error);
    require(loaded.indices==m.indices&&loaded.vertices.size()==m.vertices.size(),"footprint disk dimensions");
    require(std::memcmp(m.vertices.data(),loaded.vertices.data(),m.vertices.size()*sizeof(MeshVertex))==0,"footprint disk vertices");
    const auto indices=m.indices;
    for(int z:{12,16,19,14,19}){const auto a=styleMesh(*m.style,z),b=styleMesh(*loaded.style,z);require(a.batches.size()==b.batches.size(),"footprint disk styles");}
    require(indices==m.indices&&m.gpuBytes()==m.vertices.size()*8+m.indices.size()*2,"footprint zoom rebuilt or expanded");
}
}
int main(int argc,char** argv){try{
    require(argc==4,"usage: content_check live.styl style73 output");
    const auto sheetBytes=bytes(argv[1]);std::shared_ptr<const style::Sheet> sheet=style::Sheet::parse(sheetBytes.data(),sheetBytes.size());
    iosmaps::BuildingTopology source;source.xyScaleBits=15;
    source.stream={1,0,0,0,0,0, 1,0,100,0, 4,0,0,10,16384,0,10,16384,16384,10,0,16384,10,
                   4,4096,4096,10,12288,4096,10,12288,12288,10,4096,12288,10};
    const auto mesh=buildFootprintMesh(source,sheet);
    require(mesh.rings==2&&mesh.segments==8&&mesh.style->features.size()==2,"courtyard rings or outline missing");
    require(mesh.vertices.size()==32&&mesh.indices.size()==66,"footprint compact topology expanded");
    double area=0;const auto& roof=mesh.style->features.front();
    for(unsigned i=roof.firstIndex;i<roof.firstIndex+roof.indexCount;i+=3){double x[3],y[3];
        for(unsigned j=0;j<3;++j){const auto& v=mesh.vertices[mesh.indices[i+j]];x[j]=v.x/32767.0*mesh.quant[0]+mesh.quant[2];y[j]=v.y/32767.0*mesh.quant[1]+mesh.quant[3];}
        area+=((x[1]-x[0])*(y[2]-y[0])-(x[2]-x[0])*(y[1]-y[0]))/2;}
    require(std::abs(area-0.75)<0.0001,"courtyard winding lost");roundtrip(mesh,argv[3]);
    const auto raw=bytes(argv[2]);const auto chapter=readTileChapter(raw.data(),raw.size(),142);require(!chapter.empty(),"real building chapter missing");
    const auto topology=iosmaps::building_topology(chapter.data(),chapter.size());const auto real=buildFootprintMesh(topology,sheet);
    require(real.rings>0&&real.segments>0,"real footprint content missing");roundtrip(real,argv[3]);
    // Connected same-name blocks join through the straightest branch, reverse endpoints and share languages' XY.
    // Invocation: production builder; contract: the perpendicular branch stays separate and survives disk reload.
    VectorTile roads;roads.lines.attrs={{},{{1,2}}};
    roads.lines.xy={0,0,0.4f,0, 0.8f,0,0.4f,0, 0.4f,0.4f,0.4f,0};
    roads.lines.shapes={{0,2},{2,2},{4,2}};roads.lines.shapeAttrs={1,1,1};
    for(unsigned lang:{0u,1u})for(unsigned i=0;i<3;++i)roads.roadLabels.push_back({i,1,lang,"Main Street"});
    const auto joined=buildRoadMesh(roads,sheet,15);const auto& names=joined.style->labels;
    require(names.size()==4&&names[0].path.count==3&&names[1].path.count==2,"connected road branch chains");
    require(names[0].path.start==names[2].path.start&&names[1].path.start==names[3].path.start&&
            joined.style->labelPoints.size()==5,"multilingual chain paths duplicated");
    std::string cacheError;TileMesh restored;
    require(writeMesh(argv[3],joined,cacheError)&&readMesh(argv[3],1,sheet,restored,cacheError),"chain disk reload");
    require(restored.style->labels.size()==4&&restored.style->labelPoints.size()==5,"chain cache content");
    std::vector<Letter> letters;
    require(roadLetters({{{0,0}},{{100,0}},{{200,0}}},{0,20,40},1,letters)&&letters.size()==2&&letters[0].x<letters[1].x,"straight road layout");
    require(roadLetters({{{200,0}},{{100,0}},{{0,0}}},{0,20,40},1,letters)&&letters[0].x<letters[1].x,"road reading direction");
    require(roadLetters({{{0,0}},{{200,0}}},{0,20,40},1,letters,0.25f)&&letters[0].x<50,"repeat anchor ignored");
    require(!roadLetters({{{0,0}},{{100,0}}},{0,200},1,letters),"off-path name accepted");
    require(!roadLetters({{{0,0}},{{50,0}},{{50,50}}},{0,40,80},1,letters),"sharp-bend name accepted");
    LabelCollision collision;collision.reset(12,100,100);
    require(collision.admit({0,0,10,10})&&collision.admit({10,0,20,10})&&!collision.admit({9,0,11,10}),"strict label collision");
    std::remove(argv[3]);std::cout<<"content: source footprints rings="<<real.rings<<" vertices="<<real.vertices.size()<<" gpu_bytes="<<real.gpuBytes()<<"; courtyard/cache/layout/collision passed\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
