// Purpose: reconcile actual24 target strips and render original textures.
// Invocation: verify_ribbon chapter100 material-export-directory output.ppm.
// Contract: production decoder/RibbonMesh/GLES; fixed native-source phase expectations.
// Verification: host GPU slice, not phone or native-iOS pixel parity.
#include "dv3d.hpp"
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>
static std::vector<std::uint8_t> read(const std::string& path) {
    std::ifstream in(path,std::ios::binary);iosmaps::test::require(bool(in),"Missing actual ribbon fixture");
    return {(std::istreambuf_iterator<char>(in)),{}};
}
int main(int argc,char** argv) {
    if(argc!=4)return 2;using iosmaps::test::require;
    auto raw=read(argv[1]);auto meshes=iosmaps::read_surface_meshes(raw.data(),raw.size());
    const std::uint64_t materials[]={0x1102000000000294ULL,0x1102000000000298ULL,0x110200000000025eULL};
    const std::vector<unsigned> counts[]={{5,2,2,6,10},{4,2,5,4,5,9,8,6,7,12,12},{2,3,3,3,2,2,3,5}};
    const std::vector<float> starts={0,.1124267578125f,.11480712890625f,.1190185546875f,.42236328125f};
    struct Lane {std::uint64_t id;float width,units;};std::vector<Lane> lanes;
    iosmaps::test::Context ctx(2048,2048);iosmaps::TileGpuRenderer r;
    unsigned strips=0,points=0,allStrips=0,allPoints=0;
    for(const auto& m:meshes){allStrips+=m.lines.size();for(const auto& line:m.lines)allPoints+=line.size()/2;}
    require(allStrips==77 && allPoints==383,"Complete source strip census");
    for(int k=0;k<3;k++) {
        const iosmaps::SurfaceMesh* source=nullptr;
        for(const auto& m:meshes)if(m.material_id==materials[k]){require(!source,"Duplicate target group");source=&m;}
        require(source,"Missing target group");const auto& m=*source;
        std::vector<std::uint8_t> bytes;
        auto append=[&](auto value){const auto* p=reinterpret_cast<const std::uint8_t*>(&value);bytes.insert(bytes.end(),p,p+sizeof(value));};
        for(std::size_t s=0;s<m.lines.size();s++) {
            append(std::uint32_t(m.line_z[s].size()));
            for(std::size_t p=0;p<m.line_z[s].size();p++){append(m.lines[s][p*2]);append(m.lines[s][p*2+1]);append(m.line_z[s][p]);}
        }
        auto mesh=iosmaps::daVinciRibbon(bytes);
        require(mesh.pointCounts==counts[k],"Target strip point counts");
        if(k==0)require(mesh.vStarts==starts,"Native half V starts");
        std::cout<<std::hex<<materials[k]<<std::dec<<" pointCounts=[";
        for(std::size_t s=0;s<mesh.pointCounts.size();s++){std::cout<<(s?",":"")<<mesh.pointCounts[s];points+=mesh.pointCounts[s];strips++;}
        std::cout<<"] Vstarts=["<<std::setprecision(12);
        for(std::size_t s=0;s<mesh.vStarts.size();s++)std::cout<<(s?",":"")<<mesh.vStarts[s];
        std::cout<<"]\n";
        unsigned vertex=0;
        for(std::size_t s=0;s<m.lines.size();s++)for(unsigned p=0;p+1<m.line_z[s].size();p++) {
            const unsigned anchors[]={p,p,p+1,p+1,p,p+1},sides[]={0,1,0,0,1,1};
            for(unsigned c=0;c<6;c++,vertex++) {
                float v[6];std::memcpy(v,mesh.vertices.data()+vertex*24,24);unsigned a=anchors[c];
                require(v[0]==m.lines[s][a*2] && v[1]==m.lines[s][a*2+1] && v[2]==m.line_z[s][a],"Source XYZ/topology");
                // Native half decode is close to unit length and may retain Z;
                // requiring exact unit XY would reject the specified encoding.
                require(std::abs(v[3]*v[3]+v[4]*v[4]+v[5]*v[5]-1)<.01f,"Native half-decoded expansion normal");
                require(mesh.uv[vertex*2]==sides[c],"U side order");
            }
        }
        require(vertex*24==mesh.vertices.size(),"No extra cap/join faces");
        std::ostringstream name;name<<argv[2]<<'/'<<std::hex<<materials[k];
        require(read(name.str()+".ribbon")==bytes,"Java wire/cache/JNI group bytes");
        auto material=read(name.str()+".native");require(material.size()>=32,"Native export header");
        auto be=[&](unsigned p){return std::uint32_t(material[p])<<24|std::uint32_t(material[p+1])<<16|std::uint32_t(material[p+2])<<8|material[p+3];};
        auto f=[&](unsigned p){auto u=be(p);float v;std::memcpy(&v,&u,4);return v;};
        int w=be(0),h=be(4);float factor[]={f(8),f(12),f(16),f(20)};
        std::vector<std::uint8_t> pixels(material.begin()+32,material.end());
        require(pixels.size()==std::size_t(w*h*4),"Exact PNG pixel count");
        auto id=r.addRibbon(bytes);r.surfaceMaterial(id,factor,pixels,w,h);lanes.push_back({id,f(24),f(28)});
        float scale=iosmaps::ribbonVScale(f(24),f(28),w,h);
        require(std::abs(1/(scale*f(28))-f(24)*h/w)<1e-5f,"Native metric repeat");
        require(iosmaps::ribbonVScale(0,f(28),w,h)==1,"Zero width scale");
    }
    require(strips==24 && points==122,"24 distinct strips /122 points /zero missing");
    const auto cardinal=iosmaps::ribbonNormal(1,0);
    require(cardinal[0]==1 && cardinal[1]==0 && cardinal[2]==0,"Native encoded cardinal normal");
    std::vector<std::uint8_t> image[3];for(auto& i:image)i.resize(2048*2048*4);
    const float clip[]={0,0,1,1},zero[]={0,0,0,0};
    for(int pass=0;pass<3;pass++) {
        r.beginLayer(2048,2048);r.begin(2048,2048);
        for(const auto& l:lanes) {
            r.ribbonStyle(l.id,l.width,l.units,1,0,1e-10f,pass==1);
            r.drawDetailed(l.id,0,2048,2048,clip,0,0xffffffff,zero,zero);
        }
        glReadBuffer(GL_COLOR_ATTACHMENT0);glReadPixels(0,0,2048,2048,GL_RGBA,GL_UNSIGNED_BYTE,image[pass].data());
        require(glGetError()==GL_NO_ERROR,"Ribbon GPU readback");
        if(pass)require(r.uploadedBytes==0,"Live toggle reuploaded geometry/image");r.endLayer();
    }
    require(image[0]==image[2],"Factor-only restoration");
    std::size_t changed=0;for(std::size_t p=0;p<image[0].size();p+=4)if(std::memcmp(image[0].data()+p,image[1].data()+p,4))changed++;
    require(changed>0,"Original red-mask texture changes rendered pixels");
    r.beginLayer(2048,2048);r.begin(2048,2048);
    // Exercise live elevation before collection so the fitted light volume follows
    // the same displaced real geometry; no synthetic caster or texture is introduced.
    for(const auto& l:lanes)r.ribbonStyle(l.id,l.width,l.units,1,1,1e-10f,true);
    require(r.beginShadows(.4f,.25f,2.f/3,-50,1.5f,.5f),"Ribbon shadow collection");
    for(const auto& l:lanes)r.drawDetailed(l.id,0,2048,2048,clip,0,0xffffffff,zero,zero);
    r.finishShadows();require(r.takeShadowReport().empty(),"Ribbon shadow target");
    for(const auto& l:lanes){r.ribbonStyle(l.id,l.width,l.units,1,1,0,true);r.drawDetailed(l.id,0,2048,2048,clip,0,0xffffffff,zero,zero);}
    require(glGetError()==GL_NO_ERROR,"Shared shadow receiver/live epsilon rebuild");r.endLayer();
    std::ofstream out(argv[3],std::ios::binary);out<<"P6\n2048 2048\n255\n";
    for(int y=2047;y>=0;y--)for(int x=0;x<2048;x++)out.write(reinterpret_cast<const char*>(image[1].data()+(y*2048+x)*4),3);
    require(bool(out),"Rendered artifact");r.release(true);
    std::cout<<"PASS targetStrips="<<strips<<" points="<<points<<" allStrips="<<allStrips<<" allPoints="<<allPoints
             <<" changedPixels="<<changed<<" residentUpload=0 sharedShadowReceiver=pass\n";
}
