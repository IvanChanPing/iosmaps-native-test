// Purpose: real-capture acceptance for detailed bridge transport and GLES rendering.
// Invocation: verify_detailed_render c100.bin output-prefix. Contract: the captured
// chapter bytes are unchanged; a stored VMP4 envelope exercises tile_geometry.
// No fabricated geometry. Tests shader compilation, shading, clipping, reuse and
// exports actual lane strips for the Java canonical-tessellation host test.
#include "dv3d.hpp"
#include "tile_wire.hpp"
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <fstream>
#include <iostream>
#include <iterator>

static void be(std::ostream& out, std::uint32_t x) {
    char b[4] = {char(x>>24),char(x>>16),char(x>>8),char(x)}; out.write(b,4);
}
int main(int argc, char** argv) {
    if (argc != 3) return 2;
    using iosmaps::test::require;
    std::ifstream in(argv[1],std::ios::binary);
    require(bool(in),"Missing captured chapter");
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)),{});
    auto meshes = iosmaps::read_surface_meshes(bytes.data(),bytes.size());
    std::vector<std::uint8_t> tile = {'V','M','P','4',0,0,1,0,100,0,18,0,0,0};
    for (int k = 0; k < 4; ++k) tile.push_back(std::uint8_t((bytes.size()+1)>>(8*k)));
    tile.push_back(0); tile.insert(tile.end(),bytes.begin(),bytes.end());
    auto wire = iosmaps::tile_geometry(tile,16);
    std::ofstream nxyp(std::string(argv[2])+".nxyp",std::ios::binary);
    nxyp.write(reinterpret_cast<const char*>(wire.data()),wire.size()); nxyp.close();
    std::ofstream lanes(std::string(argv[2])+".lanes",std::ios::binary);
    std::size_t laneCount = 0;
    for (auto& m : meshes) laneCount += m.lines.size();
    be(lanes,laneCount);
    for (auto& m : meshes) for (std::size_t s = 0; s < m.lines.size(); ++s) {
        be(lanes,m.line_z[s].size()*3);
        for (std::size_t p = 0; p < m.line_z[s].size(); ++p) {
            float v[] = {m.lines[s][p*2],m.lines[s][p*2+1],m.line_z[s][p]};
            for (float f : v) { std::uint32_t u; std::memcpy(&u,&f,4); be(lanes,u); }
        }
    }
    lanes.close();
    iosmaps::test::Context context(512,512);
    iosmaps::TileGpuRenderer renderer;
    std::vector<std::uint64_t> ids;
    std::size_t triangles = 0;
    for (auto& m : meshes) {
        bool bridge = false;
        for (auto [k,v] : m.attributes) if (k == 100 && v == 12) bridge = true;
        if (!bridge) continue;
        std::vector<float> packed;
        for (std::size_t p = 0; p < m.triangle_z.size(); ++p)
            packed.insert(packed.end(),{m.triangles[p*2],m.triangles[p*2+1],m.triangle_z[p],0,0,0});
        std::vector<std::uint8_t> raw(packed.size()*4);
        std::memcpy(raw.data(),packed.data(),raw.size());
        ids.push_back(renderer.addDetailed(std::move(raw)));
        triangles += m.triangle_z.size()/3;
    }
    require(!ids.empty(),"Capture has no bridge");
    std::vector<std::uint8_t> unlit(512*512*4), lit(unlit.size()), clipped(unlit.size());
    const float clip[] = {0,0,1,1}, empty[] = {0,0,0,0}, stripe[] = {0,0,0,0};
    for (int pass = 0; pass < 3; ++pass) {
        // Use the existing offscreen framebuffer owner: this host EGL default
        // framebuffer has no readable color buffer. begin restores opaque clear.
        renderer.setPitch(0.65f); renderer.beginLayer(512,512); renderer.begin(512,512);
        const float steep[] = {pass == 0 ? 0.f : 0.2f,0.05f,0.3f};
        for (auto id : ids) renderer.drawDetailed(id,0,512,512,pass==2?empty:clip,0,0xffe7e1dc,stripe,steep);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,(pass==0?unlit:pass==1?lit:clipped).data());
        require(glGetError()==GL_NO_ERROR,"Detailed readback error");
        if (pass) require(renderer.uploadedBytes==0,"Resident surface re-uploaded");
        renderer.endLayer();
    }
    std::size_t visible = 0, shaded = 0;
    for (std::size_t i = 0; i < lit.size(); i+=4) {
        if (std::memcmp(lit.data()+i,clipped.data()+i,3)) ++visible;
        if (std::memcmp(lit.data()+i,unlit.data()+i,3)) ++shaded;
        require(clipped[i]==249 && clipped[i+1]==245 && clipped[i+2]==237,"Tile clip leaked");
    }
    require(visible>0 && shaded>0,"Real bridge did not render/shade");
    std::ofstream ppm(std::string(argv[2])+".ppm",std::ios::binary); ppm<<"P6\n512 512\n255\n";
    for (int y=511;y>=0;--y) for(int x=0;x<512;++x) ppm.write(reinterpret_cast<char*>(lit.data()+(y*512+x)*4),3);
    for (auto id : ids) renderer.remove(id);
    renderer.release(true);
    std::cout<<"PASS triangles="<<triangles<<" visiblePixels="<<visible<<" shadedPixels="<<shaded
             <<" clipLeaks=0 residentUpload=0 laneStrips="<<laneCount<<" NXYP="<<wire.size()<<'\n';
}
