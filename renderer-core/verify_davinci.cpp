// Purpose: real-tile material identity, MAP-byte and shared GLES lighting checks.
// Invocation: verify_davinci chapter142.raw buildings.vmp4.
// Contract: baseline object is compiled from preserved pre-edit bldg142.cpp with
// its three public functions renamed; no fabricated mesh or changed input data.
// Cardinal-face numbers use fetched010c/1772 z17 factors and actual cube pixels at
// face centres, evaluated at the building base (AO=.75 on walls,1 on roofs).
// Verification: host GLES only, not Android UI or an observed native iOS frame.
#include "bldg142.hpp"
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <iomanip>
namespace iosmaps {
void baseline_building_mesh(const std::vector<std::uint8_t>&,const MeshPlacement&,
                           std::vector<std::uint8_t>&,std::vector<std::uint8_t>*);
}
static std::vector<std::uint8_t> read(const char* path) {
    std::ifstream in(path,std::ios::binary);
    iosmaps::test::require(bool(in),"Missing real fixture");
    return {(std::istreambuf_iterator<char>(in)),{}};
}
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    using iosmaps::test::require;
    auto raw=read(argv[1]),tile=read(argv[2]);
    auto topo=iosmaps::building_topology(raw.data(),raw.size());
    require(topo.materialIds==std::vector<std::uint64_t>{1225542048598196492ull,1225542048598202226ull},"Native material table");
    require(topo.buildingMaterials.size()==topo.rgb.size()/3,"Building material count");
    for(const auto& binding:topo.materialBindings)
        require(binding.attributes.at(5)==19 && binding.attributes.at(100)==5,"Actual chapter material attrs retained");
    std::vector<std::uint8_t> boundMap,boundTerrain;
    std::vector<iosmaps::BuildingMaterialBinding> bindings;
    iosmaps::building_mesh_bound(tile,{},boundMap,&boundTerrain,&bindings);
    for(std::size_t p=20;p<boundTerrain.size();p+=32) {
        std::uint64_t index;std::memcpy(&index,boundTerrain.data()+p,8);
        require(index<bindings.size() && bindings[index].attributes.at(5)==19,"Bound geometry table index");
    }
    std::vector<std::uint8_t> old,map,terrain;
    iosmaps::baseline_building_mesh(tile,{},old,nullptr);
    iosmaps::building_mesh(tile,{},map,&terrain);
    require(old==map,"MAP bytes changed");
    require(!terrain.empty() && terrain.size()%96==0,"3D metadata stride");
    iosmaps::test::Context ctx(512,512);
    iosmaps::TileGpuRenderer renderer;
    auto id=renderer.addBuildings(terrain,true);
    std::vector<std::uint32_t> palette;
    for(auto m:renderer.buildingMaterials(id))
        palette.push_back(m==1225542048598196492ull?0xfff7f7f1u:0xfffff8e8u);
    std::vector<unsigned char> unlit(512*512*4),lit(unlit.size());
    iosmaps::DaVinciLighting light;light.aoRadius=.07f/topo.zDiv*(.125f*17-.875f)*250;
    for(int pass=0;pass<2;++pass) {
        light.enabled=pass!=0;renderer.setDaVinciLighting(light);
        renderer.setPitch(.65f);renderer.beginLayer(512,512);renderer.begin(512,512);
        renderer.drawBuildings(id,0,512,512,.001f,palette);renderer.endBuildings();
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,(pass?lit:unlit).data());
        require(glGetError()==GL_NO_ERROR,"Building shading readback");
        if(pass)require(renderer.uploadedBytes==0,"Material draw reuploaded geometry");
        renderer.endLayer();
    }
    std::size_t changed=0;for(std::size_t i=0;i<lit.size();i+=4)if(std::memcmp(lit.data()+i,unlit.data()+i,3))++changed;
    require(changed>0,"Lighting did not change real mesh pixels");
    const auto material=topo.buildingMaterials.front();
    const std::uint32_t colour=material==1225542048598196492ull?0xfff7f7f1u:0xfffff8e8u;
    const char* names[]={"roof","south","east","west"};
    const int faces[]={4,1,3,2};
    const float lambert[]={std::sin(70.f*3.14159265359f/180),0,0,std::cos(70.f*3.14159265359f/180)};
    std::cout<<std::fixed<<std::setprecision(6);
    for(int f=0;f<4;++f){
        std::cout<<"material="<<material<<" z17 "<<names[f]<<" base-distance=0 RGB=";
        for(int k=0;k<3;++k){
            float cube=0;for(int y:{3,4})for(int x:{3,4})cube+=iosmaps::sky20Grey[faces[f]*256+(y*8+x)*4+k]/(4.f*255);
            float albedo=((colour>>(16-8*k))&255)/255.f;
            float value=albedo*(222.f/255*lambert[f]+(f==0?1.f:.75f)*180.f/255*cube);
            std::cout<<(k?",":"")<<value;
        }
        std::cout<<" shadowRGB=";
        for(int k=0;k<3;++k){
            float cube=0;for(int y:{3,4})for(int x:{3,4})cube+=iosmaps::sky20Grey[faces[f]*256+(y*8+x)*4+k]/(4.f*255);
            float albedo=((colour>>(16-8*k))&255)/255.f;
            std::cout<<(k?",":"")<<albedo*(iosmaps::daVinciShadowFactor(.7f,.2f,.4f,1,1)*222.f/255*lambert[f]+(f==0?1.f:.75f)*180.f/255*cube);
        }
        std::cout<<'\n';
    }
    renderer.release(true);
    std::cout<<"PASS MAPbytes="<<map.size()<<" materials="<<topo.materialIds.size()
             <<" buildings="<<topo.buildingMaterials.size()<<" 3Dvertices="<<terrain.size()/32
             <<" changedPixels="<<changed<<" residentUpload=0\n";
}
