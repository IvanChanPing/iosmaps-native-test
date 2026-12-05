// Purpose: requested synthetic step-depth probe of the production GPU kernel,
// plus native noise/sizing and camera fog arithmetic. Invocation: host executable.
// Contract: synthetic input is explicit and user-requested; it does not establish
// device/UI or native pixel parity. All passes are the production SSAO owner.
#include "davinci_ssao.hpp"
#include "davinci_lighting.hpp"
#include "host_egl_context.hpp"
#include <iostream>
#include <cstring>
int main() {
    std::cout.setf(std::ios::unitbuf);
    using iosmaps::test::require;
    const auto noise=iosmaps::daVinciNoise();
    std::cout<<"noise 16x16 RGBA8 first texels:";
    for(int i=0;i<16;i++)std::cout<<' '<<int(noise[i]);
    std::cout<<'\n';
    const unsigned char expected[]={0,21,153,227,246,48,131,101,67,189,22,142,148,206,150,130};
    require(std::equal(std::begin(expected),std::end(expected),noise.begin()),"Native noise prefix");
    std::cout<<"1080x2400 depth="<<iosmaps::DaVinciSsao::size(1080,.8f)<<'x'<<iosmaps::DaVinciSsao::size(2400,.8f)
             <<" AO/downsample/blur1/blur2="<<iosmaps::DaVinciSsao::size(1080,.4f)<<'x'<<iosmaps::DaVinciSsao::size(2400,.4f)<<'\n';
    const float fov=30*.017453292519943295f,range=2400*.5f/std::tan(fov*.5f);
    for(int degrees:{0,45,60,75}) {
        const float p=degrees*.017453292519943295f;
        float c=iosmaps::daVinciFogBoundary(p,fov,range*12,range*std::cos(p));
        std::cout<<"fog pitch="<<degrees<<" c="<<c<<" enabled="<<(c<1)<<'\n';
        require((c<1)==(degrees==75),"Fog camera gate");
    }
    float start=iosmaps::daVinciFogStart(range*.02f,range*12,1.0309277772903442f);
    require(start>0 && start<1,"Forward fog range");
    std::cout<<"fog dStart="<<start<<" z="<<start/(1-start)<<'\n';
    iosmaps::test::Context ctx(160,160);iosmaps::DaVinciSsao ao;
    ao.settings.intensity=.9f;ao.settings.radius=16;
    // At 64 AO pixels the first tap's lateral distance is 50 > native cutoff40;
    // keep that case as a rejection control and test the corner at 160 AO pixels.
    for(int viewport:{160,400}) {
    ao.beginDepth(viewport,viewport);
    std::vector<float> depths(ao.depthWidth*ao.depthHeight,.4f);
    for(int y=0;y<ao.depthHeight;y++)for(int x=ao.depthWidth/2;x<ao.depthWidth;x++)depths[y*ao.depthWidth+x]=.39f;
    ao.setDepthForTest(depths.data());ao.finish(1,1000);
    GLint format=0,type=0;glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT,&format);glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE,&type);
    const int channels=format==GL_RED?1:format==GL_RG?2:4;
    require(type==GL_FLOAT || type==GL_HALF_FLOAT,"Floating target readback type");
    const int bytes=type==GL_FLOAT?4:2;
    std::vector<unsigned char> data(ao.width*ao.height*channels*bytes);
    glReadPixels(0,0,ao.width,ao.height,format,type,data.data());
    require(glGetError()==GL_NO_ERROR,"SSAO readback");
    auto sample=[&](int x,int y){
        const auto* p=data.data()+(y*ao.width+x)*channels*bytes;
        if(type==GL_FLOAT){float v;std::memcpy(&v,p,4);return v;}
        _Float16 v;std::memcpy(&v,p,2);return float(v);
    };
    float floor=sample(2,ao.height/2),corner=1;
    for(int x=ao.width/2-12;x<ao.width/2;x++)corner=std::min(corner,sample(x,ao.height/2));
    std::cout<<"step-depth AO-width="<<ao.width<<" flat="<<floor<<" inside-corner="<<corner<<'\n';
    require(std::abs(floor-1)<.01f,"Flat visibility");
    if(viewport==400)require(corner<.99f,"Corner occlusion");
    else require(corner>.99f,"Distance cutoff rejection");
    }
    ao.release(true);std::cout<<"PASS production five-pass SSAO synthetic probe\n";
}
