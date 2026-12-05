// Purpose: real-capture acceptance of absolute terrain/building transport and joins.
// Invocation: verify_terrain buildings.vmp4 chapter100.bin output-prefix renderer.hpp [model-tiles...].
// Contract: production decoders and retained GLES owner; baseline_building_mesh is
// compiled from the exact pre-edit source with renamed public symbols. No mock data.
// Verification: legacy byte equality, all surface records, shared XY join elevations,
// finite absolute building Z, production building/tree shader compilation and uploads.
#include "bldg142.hpp"
#include "dv3d.hpp"
#include "tile_wire.hpp"
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <iomanip>
namespace iosmaps {
void baseline_building_mesh(const std::vector<std::uint8_t>&, const MeshPlacement&, std::vector<std::uint8_t>&);
}
static std::vector<std::uint8_t> load(const char* path) {
    std::ifstream in(path, std::ios::binary);
    iosmaps::test::require(bool(in), "Missing capture");
    return {(std::istreambuf_iterator<char>(in)), {}};
}
static void save(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    iosmaps::test::require(bool(out), "Host output write");
}
int main(int argc, char** argv) {
    if (argc < 5) return 2;
    using iosmaps::test::require;
    const auto building = load(argv[1]), chapter = load(argv[2]);
    std::vector<std::uint8_t> baseline, legacy, terrain;
    iosmaps::baseline_building_mesh(building, {}, baseline);
    iosmaps::building_mesh(building, {}, legacy, &terrain);
    require(baseline == legacy, "MAP building bytes changed");
    // The 3D-only material/base/normal extension doubles the former 16-byte stride.
    require(!terrain.empty() && terrain.size()%96 == 0, "Terrain building count");
    float zlo = INFINITY, zhi = -INFINITY;
    for (std::size_t p=12;p<terrain.size();p+=32) {
        float z; std::memcpy(&z,terrain.data()+p,4);
        require(std::isfinite(z), "Nonfinite building Z");
        zlo=std::min(zlo,z); zhi=std::max(zhi,z);
    }
    save(std::string(argv[3])+".buildings",legacy);
    save(std::string(argv[3])+".terrain",terrain);
    iosmaps::TreeResult trees;
    auto meshes=iosmaps::read_surface_meshes(chapter.data(),chapter.size(),&trees);
    require(trees.error.empty(), "Tree decode error");
    float surfaceLo=INFINITY,surfaceHi=-INFINITY;
    for(const auto& m:meshes)for(float z:m.triangle_z){surfaceLo=std::min(surfaceLo,z);surfaceHi=std::max(surfaceHi,z);}
    require(!meshes.empty(),"Missing surface height range");
    const float tolerance=1.0f/meshes.front().z_div; // one metre, same datum tolerance as footprint gate
    for(const auto& t:trees.instances)
        require(t.z>=surfaceLo-tolerance && t.z<=surfaceHi+tolerance,"Model base outside captured surface height range");
    std::vector<std::uint8_t> tile={'V','M','P','4',0,0,1,0,100,0,18,0,0,0};
    for(int k=0;k<4;++k) tile.push_back(std::uint8_t((chapter.size()+1)>>(8*k)));
    tile.push_back(0);tile.insert(tile.end(),chapter.begin(),chapter.end());
    save(std::string(argv[3])+".nxyp",iosmaps::tile_geometry(tile,16));
    save(std::string(argv[3])+".trees",iosmaps::tile_trees(tile));
    for(int k=5;k<argc;++k)
        save(std::string(argv[3])+".models-"+std::to_string(k-5),iosmaps::tile_trees(load(argv[k])));
    // Measure every coincident XY, including all vertical faces. For a layered
    // bridge the nearest source-Z pair identifies a potential surface join; report
    // unmatched overlaps separately rather than hiding them or moving geometry.
    using XY=std::pair<float,float>;
    std::map<XY,std::set<double>> bridge,road;
    using XYZ=std::array<float,3>;
    std::map<XYZ,std::set<XYZ>> roadGraph;
    std::size_t vertices=0;
    for(const auto& m:meshes) {
        int mat=-1;for(auto a:m.attributes) if(a.first==100) mat=int(a.second);
        vertices+=m.triangle_z.size();
        if(mat!=0 && mat!=12) continue;
        auto& dst=mat==12?bridge:road;
        for(std::size_t p=0;p<m.triangle_z.size();++p)
            dst[{m.triangles[2*p],m.triangles[2*p+1]}].insert(double(m.triangle_z[p])*m.z_div);
        if(mat==0) for(std::size_t p=0;p<m.triangle_z.size();p+=3) {
            XYZ v[3];
            for(int k=0;k<3;++k)v[k]={m.triangles[2*(p+k)],m.triangles[2*(p+k)+1],m.triangle_z[p+k]*m.z_div};
            for(int k=0;k<3;++k){roadGraph[v[k]].insert(v[(k+1)%3]);roadGraph[v[(k+1)%3]].insert(v[k]);}
        }
    }
    std::size_t shared=0,joined=0;double worst=0,joinLo=INFINITY,joinHi=-INFINITY;
    for(const auto& [xy,zs]:bridge) {
        auto r=road.find(xy);if(r==road.end())continue;
        ++shared;double best=INFINITY,at=0;
        for(double a:zs)for(double b:r->second)if(std::abs(a-b)<best){best=std::abs(a-b);at=b;}
        worst=std::max(worst,best);
        if(best<=0.1){++joined;joinLo=std::min(joinLo,at);joinHi=std::max(joinHi,at);}
    }
    std::cout<<std::fixed<<std::setprecision(6)<<"JOIN sharedXY="<<shared<<" within0.1m="<<joined
             <<" unmatched="<<shared-joined<<" maxNearestDeltaM="<<worst<<" Zm="<<joinLo<<':'<<joinHi<<'\n';
    // Purpose: test the driving-surface ramp, not contact with its separate
    // structural shell (reference answer.md item21: material0 is PINERoadBed).
    // Contract: traverse only exactly identical XYZ junctions. A component with
    // over 10 m of source rise is the captured ramp coverage criterion; report
    // every component and structural offset, never flatten/weld or hide gaps.
    std::set<XYZ> seen;
    std::size_t rampComponents=0,exactConnections=0;
    for(const auto& [start,edges]:roadGraph) {
        if(seen.count(start))continue;
        std::vector<XYZ> pending{start};seen.insert(start);
        float low=start[2],high=low;std::size_t count=0;
        while(!pending.empty()) {
            auto v=pending.back();pending.pop_back();++count;
            low=std::min(low,v[2]);high=std::max(high,v[2]);
            for(auto n:roadGraph.at(v)) {
                ++exactConnections;
                if(seen.insert(n).second)pending.push_back(n);
            }
        }
        if(high-low>10.0f)++rampComponents;
        std::cout<<"ROAD_COMPONENT vertices="<<count<<" Zm="<<low<<':'<<high<<std::endl;
    }
    require(rampComponents>0,"No continuously connected roadbed ramp");
    std::cout<<"ROADBED_JOIN_PASS rampComponents="<<rampComponents<<" exactGraphEdges="<<exactConnections/2
             <<" junctionDeltaM=0 (structural offsets reported separately)"<<std::endl;
    iosmaps::test::Context context(512,512);
    iosmaps::TileGpuRenderer renderer;
    auto oldId=renderer.addBuildings(legacy), newId=renderer.addBuildings(terrain,true);
    std::vector<std::uint64_t> surfaces;
    for(const auto& m:meshes) {
        if(m.triangle_z.empty()) continue;
        std::vector<float> packed;
        for(std::size_t p=0;p<m.triangle_z.size();++p)
            packed.insert(packed.end(),{m.triangles[2*p],m.triangles[2*p+1],m.triangle_z[p],0,0,0});
        std::vector<std::uint8_t> bytes(packed.size()*4);std::memcpy(bytes.data(),packed.data(),bytes.size());
        surfaces.push_back(renderer.addDetailed(std::move(bytes)));
    }
    for(int pass=0;pass<2;++pass) {
        renderer.setPitch(0.65f);renderer.beginLayer(512,512);renderer.begin(512,512);
        const float clip[]={0,0,1,1},stripe[]={0,0,0,0},steep[]={0.2f,0.05f,0.3f};
        for(auto id:surfaces)renderer.drawDetailed(id,0,512,512,clip,0,0xff999999,stripe,steep);
        renderer.drawBuildings(oldId,0,512,512,0.001f);
        renderer.drawBuildings(newId,0,512,512,0.001f);
        renderer.endBuildings();
        require(glGetError()==GL_NO_ERROR,"Terrain GLES draw");
        if(pass)require(renderer.uploadedBytes==0,"Resident terrain upload");
        renderer.endLayer();
    }
    // Compile the actual tree shader strings without substituting model geometry.
    const auto sourceBytes=load(argv[4]);std::string source(sourceBytes.begin(),sourceBytes.end());
    auto pos=source.find("void ensureTreeProgram()");require(pos!=std::string::npos,"Tree shader owner");
    for(GLenum type:{GL_VERTEX_SHADER,GL_FRAGMENT_SHADER}) {
        auto start=source.find("R\"(",pos);auto end=source.find(")\";",start);
        require(start!=std::string::npos && end!=std::string::npos,"Tree shader source");
        std::string shader=source.substr(start+3,end-start-3);const char* text=shader.c_str();
        GLuint id=glCreateShader(type);glShaderSource(id,1,&text,nullptr);glCompileShader(id);
        GLint ok=0;glGetShaderiv(id,GL_COMPILE_STATUS,&ok);require(ok==GL_TRUE,"Tree shader compile");
        glDeleteShader(id);pos=end+3;
    }
    renderer.release(true);
    std::cout<<"SLICES_PASS legacyBytes="<<legacy.size()<<" terrainVertices="<<terrain.size()/32
             <<" terrainZ="<<zlo<<':'<<zhi<<" surfaceRecords="<<meshes.size()
             <<" sourceVertices="<<vertices<<" treeInstances="<<trees.instances.size()<<" GLES=pass\n";
    return 0;
}
