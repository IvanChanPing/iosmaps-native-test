// Purpose: real crosswalk material/UV upload and receiver readback, not synthetic stripes.
// Invocation: verify_ground_gpu chapter100 exported-selected-material output.nxyp.
// Contract: production decoder/wire/GLES; export is the actual DvMt PNG via ImageIO.
// Verification: mapped-texture pixels, all28 bound records, cache fixture emission.
#include "dv3d.hpp"
#include "tile_wire.hpp"
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <fstream>
#include <iterator>
#include <iostream>
static std::vector<std::uint8_t> read(const char* p) {
    std::ifstream in(p,std::ios::binary);iosmaps::test::require(bool(in),"Missing actual fixture");
    return {(std::istreambuf_iterator<char>(in)),{}};
}
int main(int argc,char** argv) {
    if(argc!=4)return 2;using iosmaps::test::require;
    auto raw=read(argv[1]),material=read(argv[2]);
    auto be=[&](unsigned p){return std::uint32_t(material[p])<<24|std::uint32_t(material[p+1])<<16|std::uint32_t(material[p+2])<<8|material[p+3];};
    require(material.size()>=24,"Selected image header");int w=be(0),h=be(4);float factor[4];
    for(int k=0;k<4;k++){auto bits=be(8+k*4);std::memcpy(factor+k,&bits,4);}
    std::vector<std::uint8_t> pixels(material.begin()+24,material.end());
    require(w==60&&h==32&&pixels.size()==7680,"Real PNG dimensions");
    auto meshes=iosmaps::read_surface_meshes(raw.data(),raw.size());require(meshes.size()==28,"All28 bindings");
    std::vector<std::uint8_t> tile={'V','M','P','4',0,0,1,0,100,0,18,0,0,0};
    for(int k=0;k<4;k++)tile.push_back(std::uint8_t((raw.size()+1)>>(8*k)));
    tile.push_back(0);tile.insert(tile.end(),raw.begin(),raw.end());
    auto wire=iosmaps::tile_geometry(tile,17);std::ofstream out(argv[3],std::ios::binary);out.write(reinterpret_cast<const char*>(wire.data()),wire.size());out.close();
    iosmaps::test::Context ctx(512,512);iosmaps::TileGpuRenderer r;std::vector<std::uint64_t> ids;
    for(const auto& m:meshes){
        std::cout<<"BOUND "<<std::hex<<m.material_id<<std::dec<<" corners="<<m.triangle_z.size()<<" uv="<<m.triangle_uv.size()/2<<" lanes="<<m.lines.size()<<'\n';
        if(m.material_id!=0x11020000000000fdULL)continue;
        std::vector<float> v;for(std::size_t p=0;p<m.triangle_z.size();p++)v.insert(v.end(),{m.triangles[2*p],m.triangles[2*p+1],m.triangle_z[p],0,0,0});
        std::vector<std::uint8_t> b(v.size()*4);std::memcpy(b.data(),v.data(),b.size());
        ids.push_back(r.addDetailed(std::move(b),m.triangle_uv));
    }
    require(ids.size()==14,"All14 actual crosswalks");
    std::vector<unsigned char> images[2];for(auto& x:images)x.resize(512*512*4);
    const float clip[4]={0,0,1,1},zero[4]={};
    for(int pass=0;pass<2;pass++) {
        r.beginLayer(512,512);r.begin(512,512);
        for(auto id:ids){r.surfaceMaterial(id,factor,pass?pixels:std::vector<std::uint8_t>{},w,h);r.drawDetailed(id,0,512,512,clip,0,0xffffffff,zero,zero);}
        glReadBuffer(GL_COLOR_ATTACHMENT0);glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,images[pass].data());
        require(glGetError()==GL_NO_ERROR,"Native texture readback");r.endLayer();
    }
    int changed=0;for(std::size_t p=0;p<images[0].size();p+=4)if(std::memcmp(&images[0][p],&images[1][p],3))changed++;
    require(changed>0,"Actual texture must change mapped pixels");
    require(r.materialTextureBytes()==pixels.size(),"Shared image charged once across 14 bindings");
    r.beginLayer(512,512);r.begin(512,512);
    for(auto id:ids)r.surfaceMaterial(id,factor,pixels,w,h);
    require(r.uploadedBytes==0,"Unchanged image uniform update must not reupload");
    require(r.beginShadows(.4f,.25f,2.f/3,-50,1.5f,.5f),"Ground shadow collection");
    for(auto id:ids)r.drawDetailed(id,0,512,512,clip,0,0xffffffff,zero,zero);
    r.finishShadows();
    for(auto id:ids)r.drawDetailed(id,0,512,512,clip,0,0xffffffff,zero,zero);
    require(glGetError()==GL_NO_ERROR,"Textured ground caster/receiver state");r.endLayer();
    for(std::size_t i=0;i<ids.size();i++) {
        r.remove(ids[i]);require(r.materialTextureBytes()==(i+1==ids.size()?0:pixels.size()),"Last image reference releases budget");
    }
    r.release(true);
    std::cout<<"PASS native texture changedPixels="<<changed<<" NXYP="<<wire.size()<<'\n';
}
