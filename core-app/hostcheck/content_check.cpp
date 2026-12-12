// Purpose: exercise the exact source footprint and road-letter/collision owners used by the app.
// Invocation: Actions only, live.styl real-style73.vmp4 output.imc real-style20.vmp4. Contract: real topology/road eligibility;
// no mocked renderer, unchanged packed geometry across zoom/cache reload. Verification: assertions below, pixels by tour.
#include "mesh.hpp"
#include "label_layout.hpp"
#include "caption_policy.hpp"
#include "label_draw.hpp"
#include <tuple>
#include <algorithm>
#include <limits>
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
    require(loaded.style->bounds==m.style->bounds&&loaded.style->bounds.size()==m.style->features.size(),"footprint raster bounds lost");
    require(std::memcmp(m.vertices.data(),loaded.vertices.data(),m.vertices.size()*sizeof(MeshVertex))==0,"footprint disk vertices");
    const auto indices=m.indices;
    for(int z:{12,16,19,14,19}){const auto a=styleMesh(*m.style,z),b=styleMesh(*loaded.style,z);require(a.batches.size()==b.batches.size(),"footprint disk styles");}
    require(indices==m.indices&&m.gpuBytes()==m.solidOffset()+m.solid.vertices.size()*12+m.solid.indices.size()*2,"building zoom rebuilt or expanded");
    require(loaded.solid.indices==m.solid.indices&&loaded.solid.heightScale==m.solid.heightScale&&loaded.solid.vertices.size()==m.solid.vertices.size(),"solid cache dimensions");
    require(std::memcmp(loaded.solid.vertices.data(),m.solid.vertices.data(),m.solid.vertices.size()*12)==0,"solid cache bytes");
    require(loaded.solid.runs.size()==m.solid.runs.size(),"solid materials lost");
    for(std::size_t i=0;i<m.solid.runs.size();++i)require(loaded.solid.runs[i].material==m.solid.runs[i].material,"solid material identity changed");
}
}
int main(int argc,char** argv){try{
    require(argc==7,"usage: content_check live.styl style73 output style20 style13 shield-style20");
    const auto sheetBytes=bytes(argv[1]);std::shared_ptr<const style::Sheet> sheet=style::Sheet::parse(sheetBytes.data(),sheetBytes.size());
    iosmaps::BuildingTopology source;source.xyScaleBits=15;source.zScaleBits=8;source.zMin=0;source.zMax=128;
    source.stream={1,0,0,0,0,0, 1,0,100,0, 4,0,0,10,16384,0,10,16384,16384,10,0,16384,10,
                   4,4096,4096,10,12288,4096,10,12288,12288,10,4096,12288,10};
    const auto mesh=buildFootprintMesh(source,sheet);
    require(mesh.rings==2&&mesh.segments==8&&mesh.style->features.size()==2,"courtyard rings or outline missing");
    require(mesh.vertices.size()==32&&mesh.indices.size()==66,"footprint compact topology expanded");
    require(!mesh.solid.indices.empty()&&std::abs(mesh.solid.heightScale-90)<0.001,"physical building height missing");
    double roofArea=0;
    for(const auto& chunk:mesh.solid.chunks)for(unsigned i=chunk.first;i<chunk.first+chunk.count;i+=3){
        const auto& a=mesh.solid.vertices[chunk.vertexOffset+mesh.solid.indices[i]];
        const auto& b=mesh.solid.vertices[chunk.vertexOffset+mesh.solid.indices[i+1]];
        const auto& c=mesh.solid.vertices[chunk.vertexOffset+mesh.solid.indices[i+2]];
        if(a.nx==0&&a.ny==0&&b.nx==0&&b.ny==0&&c.nx==0&&c.ny==0)
            roofArea+=std::abs((double(b.x)-a.x)*(double(c.y)-a.y)-(double(c.x)-a.x)*(double(b.y)-a.y))*mesh.quant[0]*mesh.quant[1]/(2*32767.0*32767.0);
    }
    require(std::abs(roofArea-0.75)<0.0001,"solid roof courtyard filled");
    // Same building's upper part must retain its elevation above the common ground, not reset to a short block.
    auto tier=source;tier.stream[0]=2;tier.buildingMaterials={12345};
    tier.stream.insert(tier.stream.end(),{0,0,140,0,4,4096,4096,100,12288,4096,100,12288,12288,100,4096,12288,100});
    const auto tiers=buildFootprintMesh(tier,sheet);
    require(std::abs(tiers.solid.heightScale-130)<0.001&&tiers.solid.runs.front().material==12345,"upper tier datum/material lost");
    roundtrip(tiers,argv[3]);
    double area=0;const auto& roof=mesh.style->features.front();
    for(unsigned i=roof.firstIndex;i<roof.firstIndex+roof.indexCount;i+=3){double x[3],y[3];
        for(unsigned j=0;j<3;++j){const auto& v=mesh.vertices[mesh.indices[i+j]];x[j]=v.x/32767.0*mesh.quant[0]+mesh.quant[2];y[j]=v.y/32767.0*mesh.quant[1]+mesh.quant[3];}
        area+=((x[1]-x[0])*(y[2]-y[0])-(x[2]-x[0])*(y[1]-y[0]))/2;}
    require(std::abs(area-0.75)<0.0001,"courtyard winding lost");roundtrip(mesh,argv[3]);
    const auto raw=bytes(argv[2]);const auto chapter=readTileChapter(raw.data(),raw.size(),142);require(!chapter.empty(),"real building chapter missing");
    const auto topology=iosmaps::building_topology(chapter.data(),chapter.size());const auto real=buildFootprintMesh(topology,sheet);
    require(real.rings>0&&real.segments>0,"real footprint content missing");roundtrip(real,argv[3]);
    // Actual source roads must pass the native absent=true/interval/component-rank owner used by label workers.
    const auto roadBytes=bytes(argv[4]);const auto roadSource=decodeVectorTile(roadBytes.data(),roadBytes.size(),15);
    const auto roadMesh=buildRoadMesh(roadSource,sheet,15);unsigned eligible=0;
    for(const auto& label:roadMesh.style->labels){if(label.isShield)continue;const auto bounds=sheet->labelBounds(label.style,roadMesh.style->attrs[label.attrs]);
        if(label.language<=1&&bounds[0]<=15&&15<bounds[1])++eligible;}
    require(eligible>0,"all real road names hidden by native eligibility");
    // Real Apple point source exercises metadata-only tile allocation and the exact durable label extension.
    // Invocation: this runner's source13 fixture; no hand-seeded POIs or alternate category art.
    const auto poiBytes=bytes(argv[5]);const auto poiSource=decodeVectorTile(poiBytes.data(),poiBytes.size(),15);
    const auto poiMesh=buildPointMesh(poiSource,sheet);require(!poiMesh.style->labels.empty(),"real POI source lost");
    require(poiMesh.gpuBytes()==0&&poiMesh.style->kind==4,"per-point tile GPU expansion");
    std::string poiError;TileMesh poiCache;
    require(writeMesh(argv[3],poiMesh,poiError)&&readMesh(argv[3],4,sheet,poiCache,poiError),"POI cache reload");
    require(poiCache.style->labels.size()==poiMesh.style->labels.size()&&poiCache.style->labelPoints.size()==poiMesh.style->labelPoints.size(),"POI source cache count");
    for(std::size_t i=0;i<poiMesh.style->labels.size();++i){const auto& a=poiMesh.style->labels[i];const auto& b=poiCache.style->labels[i];
        require(a.type==b.type&&a.text==b.text&&a.attrs==b.attrs&&a.path.start==b.path.start,"POI mapping/cache changed");}
    // Real tag31 references preserve full kind/presence/caption/path through the production disk extension.
    const auto shieldBytes=bytes(argv[6]);const auto shieldSource=decodeVectorTile(shieldBytes.data(),shieldBytes.size(),12);
    const auto shieldMesh=buildRoadMesh(shieldSource,sheet,12);TileMesh shieldCache;unsigned shields=0;
    require(writeMesh(argv[3],shieldMesh,poiError)&&readMesh(argv[3],1,sheet,shieldCache,poiError),"shield cache reload");
    require(shieldMesh.style->labels.size()==shieldCache.style->labels.size(),"shield cache count");
    for(std::size_t i=0;i<shieldMesh.style->labels.size();++i){const auto& a=shieldMesh.style->labels[i];const auto& b=shieldCache.style->labels[i];
        if(a.isShield){++shields;require(a.shield==b.shield&&b.isShield&&a.text==b.text&&a.path.start==b.path.start&&a.path.count==b.path.count,"shield source identity lost");}}
    require(shields>0,"real shield references absent");
    // Distinguish an explicit numerical kind0 reference from ordinary names, and preserve every uint64 bit.
    auto edge=shieldMesh;auto edgeStyle=std::make_shared<MeshStyle>(*shieldMesh.style);edge.style=edgeStyle;
    auto reference=std::find_if(edgeStyle->labels.begin(),edgeStyle->labels.end(),[](const auto& label){return label.isShield;});
    require(reference!=edgeStyle->labels.end(),"edge fixture has no shield");
    const auto index=std::size_t(reference-edgeStyle->labels.begin());
    for(auto kind:{std::uint64_t{0},std::numeric_limits<std::uint64_t>::max()}){
        reference->shield=kind;reference->text.clear();
        require(writeMesh(argv[3],edge,poiError)&&readMesh(argv[3],1,sheet,shieldCache,poiError),"full-width shield cache");
        require(shieldCache.style->labels[index].isShield&&shieldCache.style->labels[index].shield==kind,"zero/full-width kind lost");
    }
    const std::uint8_t maximum[]={255,255,255,255,255,255,255,255,255,1};
    BitReader reader(maximum,sizeof maximum);require(reader.varuint64()==std::numeric_limits<std::uint64_t>::max(),"shield ULEB64 truncated");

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
    // Production draw owner must preserve every ordered index/material across holes and mixed atlas/style state.
    std::array<LabelBatch,9> quads{};
    for(unsigned i=0;i<quads.size();++i)quads[i]={i*6,6,0,0xff333333,0xccffffff,false,.5f};
    quads[3].page=1;quads[4].artwork=true;quads[5].fill=0xff112233;quads[6].halo=0xff445566;
    quads[7].haloEdge=quads[8].haloEdge=.25f;
    const std::vector<unsigned> slots={0,1,2,3,4,7,8,5,6};
    using Submitted=std::tuple<unsigned,unsigned,std::uint32_t,std::uint32_t,bool,float>;
    std::vector<Submitted> before,after;
    const auto expand=[](const LabelBatch& b,std::vector<Submitted>& output){
        for(unsigned i=0;i<b.count;++i)output.emplace_back(b.first+i,b.page,b.fill,b.halo,b.artwork,b.haloEdge);};
    for(auto slot:slots)expand(quads[slot],before);
    const auto drawCalls=drawLabelRanges(slots,[&](unsigned slot)->const LabelBatch&{return quads[slot];},
        [&](const LabelBatch& b){expand(b,after);});
    require(drawCalls==6&&before==after,"label batching changed indices/material/order or did not merge");
    require(drawLabelRanges(std::vector<unsigned>{},[&](unsigned slot)->const LabelBatch&{return quads[slot];},
        [&](const LabelBatch&){throw std::runtime_error("empty label submitted");})==0,"empty label draw count");
    // The full shipped preferred tables are checked through the native policy, including their exclusions.
    CaptionPolicy captions;captions.current={1,1,9};captions.primaryPosition=9;captions.allowed=0x1ff;
    const auto horizontal=captionAlternates(captions);
    const std::uint8_t expectedHorizontal[]={8,6,0,4,2,1,7,5,3}; // position9 has no occupied bit
    require(horizontal.count==9,"horizontal caption count");
    for(unsigned i=0;i<9;++i)require(horizontal.values[i].position==expectedHorizontal[i],"horizontal caption order");
    captions.current.orientation=captions.primaryOrientation=4;
    const auto upward=captionAlternates(captions);const std::uint8_t expectedUp[]={8,1,5,0,2,4,6};
    require(upward.count==7,"upward caption anchor filter");
    for(unsigned i=0;i<7;++i)require(upward.values[i].position==expectedUp[i],"upward caption order");
    captions.current.orientation=captions.primaryOrientation=8;
    const auto downward=captionAlternates(captions);const std::uint8_t expectedDown[]={8,7,3,0,6,4,2};
    require(downward.count==7,"downward caption anchor filter");
    for(unsigned i=0;i<7;++i)require(downward.values[i].position==expectedDown[i],"downward caption order");
    captions.current.orientation=captions.primaryOrientation=1;captions.rtl=true;
    const auto mirrored=captionAlternates(captions);const std::uint8_t expectedMirror[]={8,6,4,0,2,3,5,7,1};
    require(mirrored.count==9,"mirrored caption count");
    for(unsigned i=0;i<9;++i)require(mirrored.values[i].position==expectedMirror[i],"mirrored caption order");
    captions.rtl=false;captions.allowed=0x8000;captions.current.position=captions.primaryPosition=0;
    require(captionAlternates(captions).count==0,"default caption mask requires icon or alternate mode");
    captions.hasIcon=true;require(captionAlternates(captions).count==7,"default caption icon mask");
    captions.current.position=captions.primaryPosition=1;captions.hasIcon=false;
    const auto diagonalOnly=captionAlternates(captions);
    require(diagonalOnly.count==3&&diagonalOnly.values[0].position==7&&diagonalOnly.values[1].position==5&&diagonalOnly.values[2].position==3,"default diagonal caption mask");
    std::remove(argv[3]);std::cout<<"content: source footprints rings="<<real.rings<<" vertices="<<real.vertices.size()<<" gpu_bytes="<<real.gpuBytes()<<" eligible_roads="<<eligible<<"; courtyard/cache/layout/collision passed\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
