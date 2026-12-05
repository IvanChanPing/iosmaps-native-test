// Purpose: fault-inject optional GPU capabilities while rendering captured map geometry.
// Invocation: host EGL verifier, real chapter142 path. Contract: faults alter driver
// responses only, never fixture geometry; production renderer handles every failure.
// Verification: main-map pixels, once-only diagnostics, context disable and GL state.
#include <GLES3/gl3.h>
#include <cstring>
static bool refuseFbo=false,hideFloatLinear=false,failDraw=false;
static void drawArrays(GLenum mode,GLint first,GLsizei count) {
    if(failDraw){failDraw=false;glBindBuffer(0,0);}
    glDrawArrays(mode,first,count);
}
static GLenum framebufferStatus(GLenum target) {
    return refuseFbo?GL_FRAMEBUFFER_UNSUPPORTED:glCheckFramebufferStatus(target);
}
static const GLubyte* extensionString(GLenum target,GLuint index) {
    const auto* value=glGetStringi(target,index);
    if(hideFloatLinear && value && std::strcmp(reinterpret_cast<const char*>(value),"GL_OES_texture_float_linear")==0)
        return reinterpret_cast<const GLubyte*>("");
    return value;
}
#define glCheckFramebufferStatus framebufferStatus
#define glGetStringi extensionString
#define glDrawArrays drawArrays
#include "tile_gpu_renderer.hpp"
#undef glCheckFramebufferStatus
#undef glGetStringi
#undef glDrawArrays
#include "host_egl_context.hpp"
#include "bldg142.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
int main(int argc,char** argv) {
    using iosmaps::test::require;
    if(argc!=2)return 2;
    std::ifstream in(argv[1],std::ios::binary);require(bool(in),"Real chapter required");
    std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)),{});
    std::vector<std::uint8_t> tile={'V','M','P','4',0,0,1,0,142,0,18,0,0,0};
    for(int k=0;k<4;k++)tile.push_back((raw.size()+1)>>(8*k));
    tile.push_back(0);tile.insert(tile.end(),raw.begin(),raw.end());
    std::vector<std::uint8_t> map,terrain;iosmaps::building_mesh(tile,{},map,&terrain);
    std::vector<std::uint8_t> flat;
    for(std::size_t p=0;p<map.size();p+=12) {
        std::int16_t xy[2];std::memcpy(xy,map.data()+p,4);
        const float v[]={xy[0]/16384.f,xy[1]/16384.f,0,0,0};
        const auto* bytes=reinterpret_cast<const std::uint8_t*>(v);flat.insert(flat.end(),bytes,bytes+sizeof(v));
    }
    iosmaps::test::Context ctx(512,512);
    for(int fault=0;fault<6;fault++) {
        hideFloatLinear=fault==3;
        iosmaps::TileGpuRenderer r;auto ground=r.add(flat,false),building=r.addBuildings(terrain,true);
        r.beginLayer(512,512);r.begin(512,512);
        GLint target=0;glGetIntegerv(GL_FRAMEBUFFER_BINDING,&target);
        if(fault==0 || fault==4) {
            require(r.beginShadows(.4f,.25f,2.f/3,-50,1.5f,.5f),"Collect refused shadow");
            r.drawBuildings(building,0,512,512,.001f);refuseFbo=fault==0;failDraw=fault==4;r.finishShadows();refuseFbo=false;
            require(!r.takeShadowReport().empty() && r.takeShadowReport().empty(),"One refusal diagnostic");
            require(!r.beginShadows(.4f,.25f,2.f/3,-50,1.5f,.5f),"Refused shadow stays disabled");
        } else if(fault==5) {
            iosmaps::DaVinciLighting invalid;invalid.fogRangeK=INFINITY;
            r.setDaVinciLighting(invalid);
            require(!r.takeMaterialReport().empty(),"Invalid fog setting reported");
            r.setDaVinciLighting(invalid);require(r.takeMaterialReport().empty(),"Invalid fog reports once");
            r.saveOptionalState();glDisable(GL_BLEND);glActiveTexture(GL_TEXTURE5);r.restoreOptionalState(true);
            require(glIsEnabled(GL_BLEND),"External optional scope restores state");
        } else {
            iosmaps::DaVinciSsaoSettings ao;ao.intensity=.9f;
            if(fault==1) {
                ao.scale=0;require(!r.beginSsao(ao,{0,0,0}),"Invalid setting disabled locally");
                require(!r.finishSsao().empty() && r.finishSsao().empty(),"One setting diagnostic");
                require(!r.beginShadows(.4f,.25f,2.f/3,-50,1.5f,0),"Invalid shadow setting disabled locally");
            } else {
                require(r.beginSsao(ao,{0,0,0}),"SSAO collection");r.drawBuildings(building,0,512,512,.001f);
                refuseFbo=fault==2;auto report=r.finishSsao();refuseFbo=false;
                require(fault==2?!report.empty():report.empty(),"SSAO capability result");
                if(fault==3) {
                    iosmaps::DaVinciSsao capability;capability.beginDepth(64,64);
                    require(!capability.floatLinear(),"Missing extension selects manual bilinear");capability.release(true);
                    glBindFramebuffer(GL_FRAMEBUFFER,target);glViewport(0,0,512,512);
                }
            }
        }
        GLint restored=0,vp[4];glGetIntegerv(GL_FRAMEBUFFER_BINDING,&restored);glGetIntegerv(GL_VIEWPORT,vp);
        require(restored==target && vp[2]==512 && vp[3]==512,"Main target restored");
        require(glGetError()==GL_NO_ERROR,"No leaked effect GL error");
        const float clip[]={0,0,1,1},zero[]={0,0,0,0};
        r.begin(512,512);r.draw(ground,0,512,512,clip,0,0xff123456,zero,true);
        std::vector<unsigned char> image(512*512*4);
        glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,image.data());
        unsigned pixels=0;for(std::size_t i=0;i<image.size();i+=4)if(image[i]==0x12 && image[i+1]==0x34 && image[i+2]==0x56)pixels++;
        require(pixels>0 && glGetError()==GL_NO_ERROR,"Map draws after optional failure");
        r.begin(512,512);r.draw(ground,0,512,512,clip,0,0xff123456,zero,true);
        require(glGetError()==GL_NO_ERROR,"Following frame draws");
        r.endLayer();r.release(true);
        std::cout<<"PASS fault="<<fault<<" mapPixels="<<pixels<<" nextFrame=drawn\n";
    }
}
