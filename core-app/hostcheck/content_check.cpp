// Purpose: exercise the exact source footprint and road-letter/collision owners used by the app.
// Invocation: Actions only, live.styl real-style73.vmp4 output.imc real-style20.vmp4. Contract: real topology/road eligibility;
// no mocked renderer, unchanged packed geometry across zoom/cache reload. Verification: assertions below, pixels by tour.
#include "mesh.hpp"
#include "label_layout.hpp"
#include "caption_policy.hpp"
#include "label_draw.hpp"
#include "draw_culling.hpp"
#include <tuple>
#include <algorithm>
#include <limits>
#include <cmath>
#include <cstring>
#include <chrono>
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
// Purpose: pin the former road walker as an independent search-order oracle for the production optimisation.
// Invocation: real decoded road paths and edge cases below. Contract: keep the original linear segment
// search and all float operations; compare accepted/rejected output and every position/tangent bit.
// Verification: content_check runs the oracle beside the production roadLetters, never a renderer mock.
bool linearRoadLetters(const std::vector<std::array<float,2>>& path,const std::vector<float>& cuts,
                       float scale,std::vector<Letter>& letters,float fraction){
    letters.clear();
    if(path.size()<2||cuts.size()<2)return false;
    std::vector<float> cum(path.size());
    for(std::size_t i=1;i<path.size();++i)cum[i]=cum[i-1]+std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);
    const float width=cuts.back()*scale,mid=cum.back()*fraction,start=mid-width/2,end=mid+width/2;
    if(!(width>0)||start<0||end>cum.back())return false;
    auto sample=[&](float distance){
        std::size_t k=0;
        while(k+2<path.size()&&(cum[k+1]<=distance||cum[k+1]==cum[k]))++k;
        while(k&&cum[k+1]==cum[k])--k;
        const float len=cum[k+1]-cum[k];
        if(!(len>0))return Letter{path[k][0],path[k][1],0,0};
        const float t=(distance-cum[k])/len,dx=path[k+1][0]-path[k][0],dy=path[k+1][1]-path[k][1];
        return Letter{path[k][0]+dx*t,path[k][1]+dy*t,dx/len,dy/len};
    };
    const auto a=sample(start),b=sample(mid),c=sample(end);
    const float chord=std::hypot(c.x-a.x,c.y-a.y);
    if(!(chord>0))return false;
    const float dx=a.tx+b.tx+c.tx+3*(c.x-a.x)/chord,dy=a.ty+b.ty+c.ty+3*(c.y-a.y)/chord;
    if(dx==0&&dy==0)return false;
    const bool reverse=dx<0||(std::abs(dx)<0.01f&&dy>0);
    float minDot=1;
    for(std::size_t i=0;i+1<cuts.size();++i){
        const float d=(cuts[i]+cuts[i+1])*scale/2;
        auto p=sample(reverse?end-d:start+d);
        if(reverse){p.tx=-p.tx;p.ty=-p.ty;}
        if(!letters.empty())minDot=std::min(minDot,p.tx*letters.back().tx+p.ty*letters.back().ty);
        letters.push_back(p);
    }
    return std::clamp(minDot,0.f,1.f)>=(letters.size()<=3?0.8f:0.6f);
}
// Purpose: cover duplicate endpoints, plateaus, reverse reading, bends and exact arc boundaries with
// real joined road geometry, then retain a host cost comparison without a timing-dependent pass threshold.
// Invocation: content_check after buildRoadMesh. Contract: source geometry and font-independent cuts only;
// no path simplification or tolerance can conceal a changed layout. Verification: exact parity assertions.
void checkRoadSearch(const MeshStyle& roads){
    std::size_t cases=0,realPaths=0;std::vector<Letter> expected,actual;
    auto check=[&](const std::vector<std::array<float,2>>& path){
        float length=0;for(std::size_t i=1;i<path.size();++i)length+=std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);
        for(unsigned count:{1u,2u,3u,16u,64u})for(float fraction:{0.f,.25f,.5f,.75f,1.f})for(float fit:{.25f,1.f,2.f}){
            std::vector<float> cuts(count+1);for(unsigned i=0;i<=count;++i)cuts[i]=length*fit*i/count;
            const bool before=linearRoadLetters(path,cuts,1,expected,fraction),after=roadLetters(path,cuts,1,actual,fraction);
            require(before==after&&expected.size()==actual.size(),"road search acceptance changed");
            for(std::size_t i=0;i<actual.size();++i)require(std::memcmp(&actual[i],&expected[i],sizeof(Letter))==0,"road search position/tangent changed");
            ++cases;
        }
    };
    for(const auto& label:roads.labels){if(label.isShield)continue;
        std::vector<std::array<float,2>> path;
        for(unsigned i=0;i<label.path.count;++i){const auto& p=roads.labelPoints.at(label.path.start+i);path.push_back({float(p.x),float(p.y)});}
        check(path);std::reverse(path.begin(),path.end());check(path);++realPaths;
    }
    require(realPaths>0,"road search has no captured source paths");
    for(const auto& path:std::vector<std::vector<std::array<float,2>>>{{},{ {0,0} },{{0,0},{0,0}},
            {{0,0},{0,0},{1,0},{1,0},{2,0},{2,0}},{{0,0},{1,0},{1,1},{1,1},{2,1}}})check(path);
    std::vector<std::array<float,2>> longPath;
    for(unsigned i=0;i<4096;++i)longPath.push_back({float(i/2),float((i/2)%3)*.125f});
    check(longPath);std::reverse(longPath.begin(),longPath.end());check(longPath);
    std::vector<float> cuts(129);for(unsigned i=0;i<cuts.size();++i)cuts[i]=float(i)*4;
    auto cost=[&](bool reference){const auto start=std::chrono::steady_clock::now();std::size_t accepted=0;
        for(unsigned i=0;i<1000;++i){const float fraction=.25f+float(i%101)/202;
            accepted+=reference?linearRoadLetters(longPath,cuts,1,expected,fraction):roadLetters(longPath,cuts,1,actual,fraction);}
        require(accepted>0,"road search benchmark has no accepted labels");
        return std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count();};
    const auto before=cost(true),after=cost(false);
    std::cout<<"road search: real_paths="<<realPaths<<" parity_cases="<<cases<<" linear_us="<<before<<" production_us="<<after<<"; exact output preserved\n";
}
// Purpose: compare the production grid against the former per-batch screen-bound rejection on real buildings.
// Invocation: content_check below, alongside cache checks and across style changes. Contract: unchanged batch identity/order,
// conservative stroke/quantization padding and oblique/fallback clips; no substitute geometry or Vulkan mock.
// Verification: every reference-visible index must survive selection; candidate visits are counted independently.
void checkBuildingVisibility(const TileMesh& mesh,bool requireReduction) {
    std::size_t total=0,visited=0,cases=0;
    double linearUs=0,gridUs=0;
    std::vector<std::size_t> scratch,expected,actual;
    for(int zoom:{12,16,19}) {
        PreparedBatches prepared(styleMesh(*mesh.style,zoom).batches,true);
        require(prepared.visibility.size()==prepared.batches.size(),"building index generation mismatch");
        for(float scale:{0.5f,2.f,8.f,32.f})for(float pan:{-1.6f,-.2f,.3f,1.5f})
        for(float density:{1.f,3.5f})for(float groundCos:{1.f,.70710677f})for(bool clipped:{false,true})
        for(const auto size:{std::array<float,2>{582,1280},std::array<float,2>{1280,582}})
        for(float signX:{-1.f,1.f})for(float signY:{-1.f,1.f}) {
            const float width=size[0],height=size[1],transform[]={scale*signX,scale*signY,pan,-pan};
            const float clip[]={width*.15f,height*.2f,width*.7f,height*.85f};
            // Independent former-draw oracle: transform each feature, then intersect its expanded rectangle
            // with the fallback clip and physically visible ground. No grid/cell code participates here.
            const auto visible=[&](const DrawBatch& b) {
                if(!b.bounded)return true;
                const float x0=(b.bounds[0]*transform[0]+transform[2]+1)*width/2;
                const float x1=(b.bounds[2]*transform[0]+transform[2]+1)*width/2;
                const float y0=(b.bounds[1]*transform[1]+transform[3]+1)*height/2;
                const float y1=(b.bounds[3]*transform[1]+transform[3]+1)*height/2;
                const float pad=2*b.halfWidthPt*density+1+std::max(std::abs(transform[0]*mesh.quant[0])*width,
                    std::abs(transform[1]*mesh.quant[1])*height)/65534.f;
                float a=std::min(x0,x1)-pad,bx=std::max(x0,x1)+pad,c=std::min(y0,y1)-pad,d=std::max(y0,y1)+pad;
                if(clipped){a=std::max(a,clip[0]);c=std::max(c,clip[1]);bx=std::min(bx,clip[2]);d=std::min(d,clip[3]);}
                return a<bx&&c<d&&bx>0&&a<width&&(d-height/2)*groundCos+height/2>0&&
                       (c-height/2)*groundCos+height/2<height;
            };
            expected.clear();actual.clear();
            const auto before=std::chrono::steady_clock::now();
            for(std::size_t i=0;i<prepared.batches.size();++i)if(visible(prepared.batches[i]))expected.push_back(i);
            const auto middle=std::chrono::steady_clock::now();
            const auto view=buildingView(transform,mesh.quant,clipped?clip:nullptr,width,height,density,
                                         groundCos,prepared.visibility.halfWidth());
            prepared.visibility.each(view,scratch,[&](std::size_t i){++visited;if(visible(prepared.batches[i]))actual.push_back(i);});
            const auto after=std::chrono::steady_clock::now();
            linearUs+=std::chrono::duration<double,std::micro>(middle-before).count();
            gridUs+=std::chrono::duration<double,std::micro>(after-middle).count();
            require(actual==expected,"grid dropped/reordered visible stencil, fill or outline");
            total+=prepared.batches.size();++cases;
        }
    }
    if(requireReduction)require(visited<total,"building grid did not eliminate any per-feature preparation");
    // Native cell bit winding, shared-edge conservatism, out-of-tile retention and generation replacement.
    require(DrawCullingGrid::cellsForRect({.01f,.01f,.24f,.24f})==1,"native first cell bit");
    require(DrawCullingGrid::cellsForRect({.76f,.76f,.99f,.99f})==0x400,"native last cell bit");
    require(DrawCullingGrid::cellsForRect({.25f,.01f,.25f,.24f})==3,"grid edge lost neighbour");
    DrawBatch edge{DrawBatch::Kind::Line,0,6,0xff000000,1};edge.bounded=true;edge.bounds={-.1f,.1f,.1f,.2f};
    PreparedBatches replacement({edge},true);unsigned retained=0;
    replacement.visibility.each({-2,-2,-1,-1},scratch,[&](std::size_t){++retained;});
    require(retained==1,"out-of-tile geometry culled");
    replacement=PreparedBatches({},true);retained=0;
    replacement.visibility.each({0,0,1,1},scratch,[&](std::size_t){++retained;});
    require(retained==0,"replaced style retained old grid indices");
    std::cout<<"building visibility: cases="<<cases<<" candidate_batches="<<visited<<" linear_batches="<<total
             <<" linear_us="<<linearUs<<" grid_us="<<gridUs<<"; exact visible order preserved\n";
}
}
int main(int argc,char** argv){try{
    require(argc==8,"usage: content_check live.styl style73 output style20 style68 shield-style20 sea-level-style73");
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
    checkBuildingVisibility(mesh,false);checkBuildingVisibility(real,true);
    // Sea-level source (all ring heights 0, 2026-12-14 owner report): real buildings must survive buildingSliver; the old
    // all-z-zero rule dropped every one of its 641 parts. Data can change server-side, so only a floor is required.
    {const auto low=bytes(argv[7]);const auto ch=readTileChapter(low.data(),low.size(),142);require(!ch.empty(),"sea-level building chapter missing");
     const auto lowMesh=buildFootprintMesh(iosmaps::building_topology(ch.data(),ch.size()),sheet);
     require(lowMesh.rings>=100&&!lowMesh.solid.indices.empty(),"sea-level zero-height buildings dropped");
     std::cout<<"content: sea-level zero-height buildings rings="<<lowMesh.rings<<" solid indices="<<lowMesh.solid.indices.size()<<"\n";}
    // Actual source roads must pass the native absent=true/interval/component-rank owner used by label workers.
    const auto roadBytes=bytes(argv[4]);const auto roadSource=decodeVectorTile(roadBytes.data(),roadBytes.size(),15);
    const auto roadMesh=buildRoadMesh(roadSource,sheet,15);unsigned eligible=0;
    for(const auto& label:roadMesh.style->labels){if(label.isShield)continue;const auto bounds=sheet->labelBounds(label.style,roadMesh.style->attrs[label.attrs]);
        if(label.language<=1&&bounds[0]<=15&&15<bounds[1])++eligible;}
    require(eligible>0,"all real road names hidden by native eligibility");
    checkRoadSearch(*roadMesh.style);
    // Real Apple point source exercises metadata-only tile allocation and the exact durable label extension.
    // Invocation: this runner's source68 (VECTOR_POI_V2) fixture; no hand-seeded POIs or alternate category art.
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
