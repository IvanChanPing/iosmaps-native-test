#include "vulkan_flat_data.hpp"
#include <fstream>
#include <iostream>
#include <iterator>

// Purpose: reject malformed copies of actual captured compact geometry before GPU work.
// Invocation: verify_vulkan_flat_data fixture-directory. Contract: original fixture bytes
// stay unchanged; only deliberate negative copies are damaged. Tests both index widths,
// finite positions, triangle/stride/count ceilings and uniform/clip/opacity preconditions.
// Verification: every invalid variant must throw; a rejected valid fixture also fails.
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        auto read = [](const std::string& path) {
            std::ifstream input(path,std::ios::binary);
            if (!input) throw std::runtime_error("real fixture missing");
            return std::vector<uint8_t>((std::istreambuf_iterator<char>(input)),{});
        };
        int negatives = 0;
        auto reject = [&](auto operation) {
            try { operation(); } catch (const std::invalid_argument&) { negatives++; return; }
            throw std::runtime_error("invalid flat input accepted");
        };
        for (bool wide : {false,true}) {
            std::string root = argv[1];
            iosmaps::VulkanFlatGeometry good{read(root+"/stroke.vertices"),read(root+(wide ? "/stroke.indices32" : "/stroke.indices16")),wide,true};
            good.validate(); auto bad = good;
            bad.vertices.pop_back(); reject([&]{bad.validate();});
            bad = good; bad.vertices[10] = 2; reject([&]{bad.validate();});
            bad = good; float nan = std::numeric_limits<float>::quiet_NaN(); std::memcpy(bad.vertices.data(),&nan,4); reject([&]{bad.validate();});
            bad = good; std::memset(bad.indices.data(),0xff,wide ? 4 : 2); reject([&]{bad.validate();});
            bad = good; bad.indices.pop_back(); reject([&]{bad.validate();});
            bad = good; bad.indices.clear(); reject([&]{bad.validate();});
            bad = good; bad.indices.resize(bad.indices.size()-(wide ? 4 : 2)); reject([&]{bad.validate();});
            bad = good; bad.vertices.resize(iosmaps::VulkanFlatGeometry::maxBytes+1); reject([&]{bad.validate();});
        }
        const float clip[] = {0,0,1,1}, backwards[] = {1,0,0,1};
        reject([&]{iosmaps::make_flat_push(0,512,0,0,0,512,512,clip,0,0xff276fc0);});
        reject([&]{iosmaps::make_flat_push(512,512,0,0,0,512,512,clip,0,0x7f276fc0);});
        reject([&]{iosmaps::make_flat_push(512,512,0,0,0,512,512,backwards,0,0xff276fc0);});
        reject([&]{iosmaps::make_flat_push(512,512,0,0,0,512,512,clip,-1,0xff276fc0);});
        reject([&]{iosmaps::orient_flat_push({},VK_SURFACE_TRANSFORM_INHERIT_BIT_KHR);});
        int projections = 0;
        struct Transform { VkSurfaceTransformFlagBitsKHR flag; int xx,xy,yx,yy; bool swapped; };
        const Transform transforms[] = {
            {VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,1,0,0,1,false}, {VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,0,-1,1,0,true},
            {VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR,-1,0,0,-1,false}, {VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR,0,1,-1,0,true},
            {VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR,-1,0,0,1,false}, {VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR,0,-1,-1,0,true},
            {VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_180_BIT_KHR,1,0,0,-1,false}, {VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR,0,1,1,0,true}};
        auto project = [](const iosmaps::VulkanFlatPush& p) {
            double input[] = {0.37*p.transform[0]+p.transform[2],0.61*p.transform[1]+p.transform[3],0,1}, clip[4]{};
            for (int r=0;r<4;++r) for(int c=0;c<4;++c) clip[r]+=p.camera[c*4+r]*input[c];
            return std::array<double,2>{clip[0]/clip[3],-clip[1]/clip[3]};
        };
        for (auto extent : {std::array<int,2>{320,512},std::array<int,2>{512,320}}) for (const auto& t : transforms) {
            auto base = iosmaps::make_flat_push(extent[0],extent[1],0.6f,0.45f,0,extent[1],320,clip,0,0xff276fc0);
            auto oriented = iosmaps::orient_flat_push(base,t.flag); auto a=project(base),b=project(oriented);
            if (std::abs(b[0]-(t.xx*a[0]+t.xy*a[1]))>1e-12 || std::abs(b[1]-(t.yx*a[0]+t.yy*a[1]))>1e-12)
                throw std::runtime_error("rectangular surface projection oracle");
            if (iosmaps::surface_swaps_axes(t.flag)!=t.swapped) throw std::runtime_error("surface axis oracle");
            projections++;
        }
        std::cout << "VULKAN_FLAT_DATA_PASS valid_index16_32 negatives=" << negatives << " push_bytes=" << sizeof(iosmaps::VulkanFlatPush) << '\n';
        std::cout << "SURFACE_PROJECTION_PASS rectangular_cases=" << projections << '\n';
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
