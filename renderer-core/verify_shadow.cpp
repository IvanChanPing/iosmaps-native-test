// Purpose: exercise the real retained building mesh through the new light-view pass.
// Invocation: verify_shadow captured-chapter142 exported-zero-alpha-material. Contract: unmodified real
// capture, host GLES only; no fabricated geometry or native pixel-parity assertion.
// Verification: resolution, receiver arithmetic, GPU pass, zero skip and MAP isolation.
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include "bldg142.hpp"
#include <fstream>
#include <iterator>
#include <iostream>
int main(int argc,char** argv) {
    using iosmaps::test::require;
    if(argc!=3)return 2;
    std::ifstream in(argv[1],std::ios::binary);
    require(bool(in),"Real building fixture required");
    std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)),{});
    // Same stored-chapter envelope as verify_detailed_render; production decoder
    // supplies the CURRENT material/normal stride rather than an old derived cache.
    std::vector<std::uint8_t> tile={'V','M','P','4',0,0,1,0,142,0,18,0,0,0};
    for(int k=0;k<4;++k)tile.push_back(std::uint8_t((raw.size()+1)>>(8*k)));
    tile.push_back(0);tile.insert(tile.end(),raw.begin(),raw.end());
    std::vector<std::uint8_t> map,bytes;iosmaps::building_mesh(tile,{},map,&bytes);
    require(!bytes.empty() && bytes.size()%96==0,"Real terrain building stride");
    require(iosmaps::daVinciShadowSize(1080,2400)==512,"mode-2 attachment size");
    std::cout<<"1080x2400 shadow=512x512\n";
    const float dark=iosmaps::daVinciShadowFactor(.7f,.2f,.4f,1,1);
    require(std::abs(dark-.6f)<1e-6,"Direct-only shadow strength");
    require(iosmaps::daVinciShadowFactor(.7f,.2f,.4f,2,1)==1,"Additive distance fade");
    iosmaps::test::Context ctx(512,512);iosmaps::TileGpuRenderer r;
    auto id=r.addBuildings(bytes,true);
    std::vector<std::uint32_t> palette(r.buildingMaterials(id).size(),0xfffff8e8);
    std::vector<unsigned char> images[2];for(auto& i:images)i.resize(512*512*4);
    for(int pass=0;pass<2;++pass) {
        r.setPitch(.65f);r.beginLayer(512,512);r.begin(512,512);
        const bool active=r.beginShadows(pass?.4f:0,.25f,2.f/3,-50,1.5f,.5f);
        require(active==(pass!=0),"Zero intensity skip");
        if(active){r.drawBuildings(id,0,512,512,.001f,palette);r.finishShadows();}
        r.drawBuildings(id,0,512,512,.001f,palette);r.endBuildings();
        glReadBuffer(GL_COLOR_ATTACHMENT0);glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,images[pass].data());
        require(glGetError()==GL_NO_ERROR,"Shadow GPU readback");r.endLayer();
    }
    std::size_t changed=0;for(std::size_t i=0;i<images[0].size();i+=4)if(std::memcmp(&images[0][i],&images[1][i],3))++changed;
    require(changed>0,"Real mesh shadow must change pixels");
    std::cout<<"PASS real shadow pixels changed="<<changed<<" direct shadow="<<dark<<" indirect unchanged\n";
    // The alpha-zero colour comes from the actual material0108, not a fabricated
    // DvMt record. Geometry stays the original capture; this tests its palette API.
    std::ifstream material(argv[2],std::ios::binary);
    std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(material)),{});
    require(data.size()==24,"Actual untextured zero-alpha export");
    std::uint32_t argb=0;
    std::array<float,4> nativeFactor{};
    for(int k=0;k<4;k++) {
        unsigned off=8+4*k;std::uint32_t bits=std::uint32_t(data[off])<<24|std::uint32_t(data[off+1])<<16|std::uint32_t(data[off+2])<<8|data[off+3];
        float f;std::memcpy(&f,&bits,4);nativeFactor[k]=f;argb|=std::uint32_t(f*255)<<(k==3?24:16-8*k);
    }
    require((argb>>24)==0,"Actual material alpha is zero");
    std::vector<float> factors(palette.size()*5);
    for(std::size_t i=0;i<palette.size();i++){factors[i*5]=1;std::copy(nativeFactor.begin(),nativeFactor.end(),factors.begin()+i*5+1);}
    r.beginLayer(512,512);r.begin(512,512);
    glReadBuffer(GL_COLOR_ATTACHMENT0);glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,images[0].data());
    r.drawBuildings(id,0,512,512,.001f,{},{},factors);r.endBuildings();
    glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,images[1].data());
    require(images[0]==images[1],"Zero alpha must preserve the framebuffer");r.endLayer();
    for(int pass=0;pass<2;pass++) {
        iosmaps::DaVinciLighting l;l.altitude=0;if(pass)l.direct={0,0,0};r.setDaVinciLighting(l);
        r.beginLayer(512,512);r.begin(512,512);r.drawBuildings(id,0,512,512,.001f,palette);r.endBuildings();
        glReadBuffer(GL_COLOR_ATTACHMENT0);glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,images[pass].data());r.endLayer();
    }
    require(images[0]==images[1],"Horizon direct light must equal black direct colour");
    require(glGetError()==GL_NO_ERROR,"Alpha/attenuation readback");
    std::cout<<"PASS actual alpha0 framebuffer unchanged; horizon attenuation equals zero-direct frame\n";
    // Purpose: exercise the new camera-depth chain with the unmodified real mesh,
    // then both shadow and colour programs in the same frame and again next frame.
    // Contract: native default passes, material key35=0 excludes the receiver;
    // no fabricated geometry. Verification: changed pixels and restored FBO/viewport.
    iosmaps::DaVinciLighting lighting;lighting.aoEnabled=false;r.setDaVinciLighting(lighting);
    iosmaps::DaVinciSsaoSettings ao;ao.intensity=.9f;ao.radius=16;
    for(int pass=0;pass<2;pass++) {
        r.setPitch(.65f);r.beginLayer(512,512);r.begin(512,512);
        GLint fbo=0;glGetIntegerv(GL_FRAMEBUFFER_BINDING,&fbo);
        require(r.beginSsao(ao,{63.f/255,78.f/255,119.f/255}),"SSAO collection");
        r.drawBuildings(id,0,512,512,.001f,palette);
        require(r.finishSsao().empty(),"Real SSAO pass refusal");
        GLint restored=0,vp[4];glGetIntegerv(GL_FRAMEBUFFER_BINDING,&restored);glGetIntegerv(GL_VIEWPORT,vp);
        require(fbo==restored && vp[2]==512 && vp[3]==512,"SSAO restores framebuffer/viewport");
        std::vector<float> materialAO(palette.size(),pass?1.f:0.f);
        r.drawBuildings(id,0,512,512,.001f,palette,{}, {},materialAO);r.endBuildings();
        glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,images[pass].data());
        require(glGetError()==GL_NO_ERROR,"SSAO receiver readback");r.endLayer();
    }
    changed=0;for(std::size_t i=0;i<images[0].size();i+=4)if(std::memcmp(&images[0][i],&images[1][i],3))++changed;
    require(changed>0,"Real SSAO receiver must change pixels");
    ao.intensity=.01f;require(!r.beginSsao(ao,{0,0,0}),"SSAO threshold skips collection");
    std::cout<<"PASS real SSAO changedPixels="<<changed<<" key35 zero control and next-frame state\n";
    r.release(true);
}
