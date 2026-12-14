// Purpose: build Apple chapter142 roofs/courtyard walls once, before the existing atomic tile save.
// Invocation: buildFootprintMesh on local workers. Contract: common building ground retains upper tiers;
// libtess2 NONZERO preserves holes/intersections, meshoptimizer shares full 12-byte vertices, UInt16 chunks retain order.
// Verification: Actions real source and courtyard/tier/cache checks; no UI/render-thread tessellation.
#include "mesh.hpp"
#include "third_party/libtess2/Include/tesselator.h"
#include "third_party/meshoptimizer/meshoptimizer.h"
#include <algorithm>
#include <cmath>
#include <climits>
#include <cstring>
#include <memory>
#include <vector>

namespace iosmaps::core {
namespace {
// Purpose: give libtess2 one reusable memory pool per local worker. libtess2 builds fresh edge/vertex/face/dict/region
// buckets (about 0.2 MB) for every tessTesselate and frees them after, which was 2.7-4.9 GB of malloc churn per tour.
// VectorKit 24B156 triangulates roofs with geo::Triangulator nodes from a geo::Pool slab allocator for the same reason;
// we keep libtess2's NONZERO output and only route its memory through a pool (libtess2 Example/example.c's USE_POOL
// pattern: free does nothing, the pool is reset between polygons). Blocks are kept and reused, never returned.
// Invocation: buildSolidMesh on each local worker thread (thread_local). Contract: reset only when no tesselator is live.
// Verification: Actions mesh/content/style checks (same roofs), heapprofd tour (CreateBucket churn gone).
class TessPool {
public:
    TESSalloc alloc() { TESSalloc a{};a.memalloc=&TessPool::take;a.memrealloc=&TessPool::grow;a.memfree=&TessPool::drop;a.userData=this;return a; }
    void reset() { block_=0;used_=0; }
private:
    static constexpr std::size_t kHeader=16,kBlock=256*1024;
    struct Block { std::unique_ptr<unsigned char[]> data;std::size_t size; };
    std::vector<Block> blocks_;std::size_t block_=0,used_=0;
    void* allocate(std::size_t size) {
        const std::size_t need=kHeader+((size+15)&~std::size_t{15});
        while(block_<blocks_.size()&&used_+need>blocks_[block_].size){++block_;used_=0;}
        if(block_==blocks_.size()){const auto bytes=std::max(kBlock,need);blocks_.push_back({std::unique_ptr<unsigned char[]>(new unsigned char[bytes]),bytes});used_=0;}
        auto* at=blocks_[block_].data.get()+used_;used_+=need;
        std::memcpy(at,&size,sizeof size);return at+kHeader;
    }
    static void* take(void* self,unsigned int size) { return static_cast<TessPool*>(self)->allocate(size); }
    static void* grow(void* self,void* old,unsigned int size) {
        void* fresh=static_cast<TessPool*>(self)->allocate(size);
        if(old){std::size_t before;std::memcpy(&before,static_cast<unsigned char*>(old)-kHeader,sizeof before);std::memcpy(fresh,old,std::min<std::size_t>(before,size));}
        return fresh;
    }
    static void drop(void*,void*) {}
};
}
SolidMesh buildSolidMesh(const iosmaps::BuildingTopology& t,const float quant[4]) {
    SolidMesh out;if(t.stream.empty())return out;
    if(t.xyScaleBits<1||t.xyScaleBits>32||t.zScaleBits<1||t.zScaleBits>32||t.zMax<=t.zMin)
        throw DecodeError("solid coordinate domain");
    const double xy=1.0/double(std::uint64_t{1}<<(t.xyScaleBits-1));
    const double metres=double(t.zMax-t.zMin)/double(std::uint64_t{1}<<(t.zScaleBits-1));
    struct Point {float x,y;std::int32_t z;};
    struct Part {std::int32_t roof,ground=INT32_MAX;std::vector<std::vector<Point>> rings;bool anyZ=false;double outerArea=0;};
    struct Building {std::vector<Part> parts;std::int32_t ground=INT32_MAX;std::uint64_t material=0;std::uint8_t rgb[4]{};};
    std::vector<Building> buildings;std::size_t at=0,number=0;
    auto need=[&](std::size_t n){if(n>t.stream.size()-at)throw DecodeError("solid topology truncated");};
    double maximum=0;
    while(at<t.stream.size()) {
        need(6);const auto parts=t.stream[at];at+=6;Building b;
        if(number<t.buildingMaterials.size())b.material=t.buildingMaterials[number];
        if(number*3+2<t.rgb.size()) {const auto* c=t.rgb.data()+number*3;
            if(c[0]!=0||c[1]!=0||c[2]!=1){std::copy(c,c+3,b.rgb);b.rgb[3]=255;}}
        ++number;
        for(std::uint32_t p=0;p<parts;++p) {
            need(4);const auto holes=t.stream[at];Part part;part.roof=static_cast<std::int32_t>(t.stream[at+2]);at+=4;
            for(std::uint32_t r=0;r<=holes;++r) {
                need(1);const auto count=t.stream[at++];need(std::size_t{count}*3);std::vector<Point> ring;ring.reserve(count);
                for(std::uint32_t v=0;v<count;++v) {
                    const auto x=static_cast<std::int32_t>(t.stream[at++]),y=static_cast<std::int32_t>(t.stream[at++]),z=static_cast<std::int32_t>(t.stream[at++]);
                    Point q{float((t.xyOffset+double(x))*xy),float((t.xyOffset+double(y))*xy),z};
                    if(!std::isfinite(q.x)||!std::isfinite(q.y)||std::abs(q.x)>TESS_MAX_VALID_INPUT_VALUE||std::abs(q.y)>TESS_MAX_VALID_INPUT_VALUE)
                        throw DecodeError("solid coordinate invalid");
                    b.ground=std::min(b.ground,z);part.ground=std::min(part.ground,z);part.anyZ=part.anyZ||z!=0;ring.push_back(q);
                }
                if(ring.size()>1&&ring.front().x==ring.back().x&&ring.front().y==ring.back().y)ring.pop_back();
                double area=0;for(std::size_t v=0;v<ring.size();++v){const auto& a=ring[v];const auto& c=ring[(v+1)%ring.size()];area+=double(a.x)*c.y-double(c.x)*a.y;}
                if(r==0)part.outerArea=std::abs(area)/2;
                if((r==0&&area<0)||(r!=0&&area>0))std::reverse(ring.begin(),ring.end());
                part.rings.push_back(std::move(ring));
            }
            b.parts.push_back(std::move(part));
        }
        if(b.ground!=INT32_MAX)for(const auto& part:b.parts)if(!buildingSliver(part.anyZ,part.outerArea)&&part.roof>part.ground)
            maximum=std::max(maximum,(double(part.roof)-b.ground)*metres);
        buildings.push_back(std::move(b));
    }
    if(!std::isfinite(maximum)||maximum>1e7)throw DecodeError("solid height invalid");
    out.heightScale=std::max(1.f,float(maximum));
    auto q16=[](double v){return static_cast<std::int16_t>(std::lrint(std::clamp(v,-1.0,1.0)*32767));};
    auto emit=[&](const Building& b,float x,float y,double height,float nx,float ny){
        const auto n=static_cast<std::uint32_t>(out.vertices.size());
        out.vertices.push_back({q16((x-quant[2])/quant[0]),q16((y-quant[3])/quant[1]),q16(height/out.heightScale),
            static_cast<std::int8_t>(std::lrint(std::clamp(nx,-1.f,1.f)*127)),static_cast<std::int8_t>(std::lrint(std::clamp(ny,-1.f,1.f)*127)),
            b.rgb[0],b.rgb[1],b.rgb[2],b.rgb[3]});return n;
    };
    for(const auto& b:buildings) {
        const auto first=static_cast<std::uint32_t>(out.indices.size());
        for(const auto& part:b.parts) {
            if(buildingSliver(part.anyZ,part.outerArea)||part.roof<=part.ground||part.rings.empty()||part.rings.front().size()<3)continue;
            const double roof=(double(part.roof)-b.ground)*metres;
            thread_local TessPool pool;pool.reset(); // previous roof's tesselator is already deleted
            auto alloc=pool.alloc();
            std::unique_ptr<TESStesselator,decltype(&tessDeleteTess)> tess(tessNewTess(&alloc),tessDeleteTess);
            if(!tess)throw DecodeError("roof tessellator allocation");
            for(const auto& ring:part.rings)if(ring.size()>=3)tessAddContour(tess.get(),2,ring.data(),sizeof(Point),static_cast<int>(ring.size()));
            const TESSreal normal[]={0,0,1};
            if(!tessTesselate(tess.get(),TESS_WINDING_NONZERO,TESS_POLYGONS,3,2,normal))throw DecodeError("roof tessellation status "+std::to_string(tessGetStatus(tess.get())));
            const auto base=static_cast<std::uint32_t>(out.vertices.size());const auto* xyOut=tessGetVertices(tess.get());
            for(int i=0;i<tessGetVertexCount(tess.get());++i)emit(b,xyOut[i*2],xyOut[i*2+1],roof,0,0);
            const auto* elements=tessGetElements(tess.get());
            for(int i=0;i<tessGetElementCount(tess.get());++i)for(unsigned j=0;j<3;++j) {
                const auto index=elements[i*3+j];if(index==TESS_UNDEF||index<0||index>=tessGetVertexCount(tess.get()))throw DecodeError("roof output index");
                out.indices.push_back(base+static_cast<std::uint32_t>(index));
            }
            for(const auto& ring:part.rings)if(ring.size()>=3)for(std::size_t i=0;i<ring.size();++i) {
                const auto& a=ring[i];const auto& c=ring[(i+1)%ring.size()];const float dx=c.x-a.x,dy=c.y-a.y,len=std::hypot(dx,dy);if(!(len>0))continue;
                const double za=std::clamp((double(a.z)-b.ground)*metres,0.0,roof),zc=std::clamp((double(c.z)-b.ground)*metres,0.0,roof);
                const auto p=emit(b,a.x,a.y,za,dy/len,-dx/len);emit(b,c.x,c.y,zc,dy/len,-dx/len);
                emit(b,a.x,a.y,roof,dy/len,-dx/len);emit(b,c.x,c.y,roof,dy/len,-dx/len);
                for(auto index:{p,p+1,p+2,p+2,p+1,p+3})out.indices.push_back(index);
            }
        }
        const auto count=static_cast<std::uint32_t>(out.indices.size())-first;if(count)out.runs.push_back({first,count,b.material});
    }
    if(!out.indices.empty()) {
        std::vector<unsigned> remap(out.vertices.size());const auto count=meshopt_generateVertexRemap(remap.data(),out.indices.data(),out.indices.size(),out.vertices.data(),out.vertices.size(),sizeof(SolidVertex));
        std::vector<SolidVertex> shared(count);meshopt_remapVertexBuffer(shared.data(),out.vertices.data(),out.vertices.size(),sizeof(SolidVertex),remap.data());
        meshopt_remapIndexBuffer(out.indices.data(),out.indices.data(),out.indices.size(),remap.data());out.vertices=std::move(shared);
    }
    partitionMesh(out);return out;
}
}
