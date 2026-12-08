// Purpose: real-tile decal acceptance and GLES shader/resource test.
// Invocation: verify_road_paint chapter100 original.vmp4 output.wire.
// Contract: no fabricated placement geometry; retains all native references and
// writes the production NXYP stream for Java/cache/PNG tests. Verification: z17.
#include "dv3d.hpp"
#include "tile_wire.hpp"
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>

static std::vector<std::uint8_t> read(const char* path) {
    std::ifstream in(path,std::ios::binary);
    if (!in) throw std::runtime_error("Missing paint fixture");
    return {(std::istreambuf_iterator<char>(in)),{}};
}
int main(int argc,char** argv) {
    try {
        if (argc != 4) return 2;
        auto chapter=read(argv[1]); std::vector<iosmaps::SurfaceDecal> decals;
        auto surfaces=iosmaps::read_surface_meshes(chapter.data(),chapter.size(),nullptr,&decals);
        std::map<std::uint64_t,unsigned> counts; unsigned empty=0; std::size_t vertices=0;
        std::map<std::pair<std::array<float,9>,unsigned>,bool> coverage;
        std::map<std::pair<std::array<float,9>,std::uint64_t>,bool> physical;
        for (const auto& d:decals) { counts[d.material_id]++; empty+=d.vertices.empty(); vertices+=d.vertices.size()/5; }
        for (const auto& d:decals) coverage[{d.pose,d.mesh}] = coverage[{d.pose,d.mesh}] || !d.vertices.empty();
        for (const auto& d:decals) physical[{d.pose,d.material_id}] = physical[{d.pose,d.material_id}] || !d.vertices.empty();
        unsigned covered=0; for (const auto& c:coverage) covered+=c.second;
        std::cout<<"placementMeshGroups="<<coverage.size()<<" covered="<<covered<<'\n';
        unsigned physicalCovered=0; for (const auto& c:physical) physicalCovered+=c.second;
        std::cout<<"physicalPoses="<<physical.size()<<" covered="<<physicalCovered<<'\n';
        std::cout<<"decals="<<decals.size()<<" empty="<<empty<<" projectedVertices="<<vertices<<'\n';
        for (auto [id,n]:counts) std::cout<<"material="<<std::hex<<id<<std::dec<<" count="<<n<<'\n';
        for (unsigned i=0;i<std::min<std::size_t>(6,decals.size());i++) {
            const auto& d=decals[i]; std::cout<<"placement "<<i<<" mesh="<<d.mesh<<" seed="<<d.triangle<<" pose=";
            for (float f:d.pose) std::cout<<f<<',';
            std::cout<<" vertices="<<d.vertices.size()/5<<'\n';
        }
        auto wire=iosmaps::tile_geometry(read(argv[2]),17);
        std::ofstream out(argv[3],std::ios::binary); out.write(reinterpret_cast<const char*>(wire.data()),wire.size()); out.close();
        iosmaps::test::Context context(512,512); iosmaps::TileGpuRenderer renderer;
        renderer.setPitch(0); renderer.beginLayer(512,512); renderer.begin(512,512);
        const float clip[]={0,0,1,1}, stripe[]={0,0,0,0}, steep[]={0,0,0};
        std::vector<std::uint64_t> ids;
        for (const auto& d:decals) {
            if (d.vertices.empty()) continue;
            std::vector<float> packed;
            for (std::size_t i=0;i<d.vertices.size();i+=5)
                packed.insert(packed.end(),{d.vertices[i],d.vertices[i+1],0,d.vertices[i+3],d.vertices[i+4],-1});
            std::vector<std::uint8_t> bytes(packed.size()*4); std::memcpy(bytes.data(),packed.data(),bytes.size());
            // A one-pixel alpha fixture exercises the exact production texture branch;
            // real glyph pixels are exercised by the Java/Pillow PNG acceptance below.
            ids.push_back(renderer.addPaint(std::move(bytes),{255,255,255,255},1,1));
            renderer.drawDetailed(ids.back(),0,512,512,clip,0,0xffffffff,stripe,steep);
        }
        std::vector<std::uint8_t> pixels(512*512*4);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0,0,512,512,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data());
        iosmaps::test::require(glGetError()==GL_NO_ERROR,"Paint GLES readback");
        unsigned whitePixels=0;
        for (std::size_t i=0;i<pixels.size();i+=4) if (pixels[i]==255 && pixels[i+1]==255 && pixels[i+2]==255) whitePixels++;
        iosmaps::test::require(whitePixels>0,"Projected paint did not reach framebuffer");
        renderer.endLayer(); renderer.beginLayer(512,512); renderer.begin(512,512);
        for (auto id:ids) renderer.drawDetailed(id,0,512,512,clip,-1,0xffffffff,stripe,steep);
        iosmaps::test::require(renderer.uploadedBytes==0,"Resident paint reuploaded");
        renderer.endLayer(); for (auto id:ids) renderer.remove(id); renderer.release(true);
        if (decals.size()!=239 || coverage.size()!=57 || physical.size()!=40 || physicalCovered!=40)
            throw std::runtime_error("z17 placement coverage mismatch");
        std::cout<<"PASS NXYP14 bytes="<<wire.size()<<" GLES paint resources="<<ids.size()
                 <<" released whitePixels="<<whitePixels<<" residentUpload=0\n";
    } catch (const std::exception& e) { std::cerr<<"FAIL "<<e.what()<<'\n'; return 1; }
}
