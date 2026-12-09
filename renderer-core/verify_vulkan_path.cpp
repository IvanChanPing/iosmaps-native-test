#include "verify_vulkan_path_common.hpp"
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    try {
        int cases=0,failed=0,negatives=0; size_t partial=0;
        for (const std::string& name : {"fill","stroke"}) for (bool wide : {false,true}) {
            if (name=="fill" && wide) continue;
            std::string prefix=std::string(argv[1])+"/"+name;
            VulkanFlatGeometry geometry{read(prefix+".vertices"),read(prefix+(wide ? ".indices32" : ".indices16")),wide,name=="stroke"};
            Target target; target.initialize(geometry,true); GlesTarget gles(geometry);
            PathTarget pathTarget{target,{}};auto& paths=pathTarget.pass;
            require(paths.initialize(target.physical,target.device,target.renderPass,VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_R8G8B8A8_UNORM,target.pass->memory())==VK_ERROR_FORMAT_NOT_SUPPORTED,"missing stencil format accepted");
            check(paths.initialize(target.physical,target.device,target.renderPass,VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_D24_UNORM_S8_UINT,target.pass->memory()),"path_pipelines");
            const auto& vertices=target.pass->vertexBuffer();const auto& indices=target.pass->indexBuffer();
            VulkanPathBinding binding{vertices.buffer,indices.buffer,vertices.offset,indices.offset,geometry.count(),wide,geometry.stroke,true,true};
            auto pending=binding;pending.published=false;bool rejected=false;
            try { paths.draw(VK_NULL_HANDLE,size,size,pending,{}); }catch(const std::logic_error&){rejected=true;}
            require(rejected,"pending binding recorded GPU commands");
            std::string resident=target.pass->record();
            struct Appearance {uint32_t argb; bool stripe,direct,overlay;};
            const Appearance appearances[]={{0xff276fc0,false,true,false},{0x80276fc0,false,true,false},
                {0x4000ff00,true,true,false},{0xff276fc0,true,true,false},{0x00ffffff,false,true,false},
                {0xff276fc0,false,false,false},{0x80276fc0,false,true,true}};
            for (auto angle : {std::array<float,2>{0,0},std::array<float,2>{0.6f,0.45f},std::array<float,2>{0.9f,-1.2f}})
            for (auto clip : {std::array<float,4>{0,0,1,1},std::array<float,4>{0.25f,0.25f,0.75f,0.75f},std::array<float,4>{0.8f,0,0.95f,1}})
            for (unsigned orientation=0;orientation<8;++orientation) for (float tx : {0.f,16.f}) for (auto appearance : appearances) {
                const float stripe[]{appearance.stripe ? 8.f : 0,0,0,appearance.stripe ? 1.f : 0};
                float radius=geometry.stroke ? 1.5f/size : 0;
                auto transform=static_cast<VkSurfaceTransformFlagBitsKHR>(1u<<orientation);
                auto push=make_path_push(size,size,angle[0],angle[1],tx,size,size,clip.data(),radius,appearance.argb,stripe,transform);
                auto flat=make_flat_push(size,size,angle[0],angle[1],tx,size,size,clip.data(),radius,0xff276fc0);
                binding.direct=appearance.direct;
                auto record=[&](VkCommandBuffer command) {
                    paths.draw(command,size,size,binding,push);
                    if (appearance.overlay) { auto next=push;next.style[0]=0x60ff0000;paths.draw(command,size,size,binding,next); }
                };
                auto glRecord=[&](TileGpuRenderer& renderer,uint64_t id) {
                    renderer.draw(id,tx,size,size,clip.data(),radius,appearance.argb,stripe,appearance.direct);
                    if (appearance.overlay) renderer.draw(id,tx,size,size,clip.data(),radius,0x60ff0000,stripe,appearance.direct);
                };
                auto raw=target.draw(flat,record);auto actual=presentedImage(raw,orientation);
                auto expected=gles.draw(angle[0],angle[1],tx,clip.data(),radius,glRecord);
                auto comparison=comparePath(actual,expected,geometry,flat,target.subpixelBits,gles.subpixelBits);partial+=comparison.partial;
                if (comparison.hard) {
                    ++failed;
                    std::cout << "PATH_DIFFERENCE kind=" << name << " wide=" << wide << " camera=" << angle[0] << ',' << angle[1]
                        << " tx=" << tx << " clip=" << clip[0] << " orientation=" << orientation << " colour=" << appearance.argb
                        << " stripe=" << appearance.stripe << " direct=" << appearance.direct << " overlay=" << appearance.overlay
                        << " raw=" << comparison.raw << " partial=" << comparison.partial << " hard=" << comparison.hard << '\n';
                    for(size_t i=0,shown=0;i<actual.size() && shown<3;i+=4) if(std::memcmp(actual.data()+i,expected.data()+i,4)) {
                        std::cout << "PATH_PIXEL x=" << (i/4)%size << " y=" << (i/4)/size;
                        for(int c=0;c<4;++c) std::cout << " vk" << c << '=' << unsigned(actual[i+c]) << " gl" << c << '=' << unsigned(expected[i+c]);
                        std::cout << '\n';++shown;
                    }
                }
                target.bytes(geometry.vertices,target.vertexCopy);if(!geometry.indices.empty())target.bytes(geometry.indices,target.indexCopy);
                require(target.draw(flat,record)==raw,"path repeated frame differs");
                require(gles.draw(angle[0],angle[1],tx,clip.data(),radius,glRecord)==expected,"GLES path repeat differs");
                require(gles.renderer->uploadedBytes==0 && resident==target.pass->record(),"resident path uploaded/reallocated");
                if(clip[0]==0 && (appearance.argb>>24)!=0) {
                    bool found=false;const uint8_t background[]{249,245,237,255};
                    for(uint32_t y=16;y<size && !found;y+=16)for(uint32_t x=16;x<size && !found;x+=16) {
                        size_t i=(y*size+x)*4;if(!std::memcmp(expected.data()+i,background,4) || std::memcmp(actual.data()+i,expected.data()+i,4))continue;
                        double distance=0;if(!geometry.stroke)boundaryEvidence(geometry,flat,x+0.5,y+0.5,target.subpixelBits,gles.subpixelBits,false,&distance);
                        if(!geometry.stroke && distance<=1)continue;
                        auto damaged=actual;std::memcpy(damaged.data()+i,background,4);
                        require(comparePath(damaged,expected,geometry,flat,target.subpixelBits,gles.subpixelBits).hard>0,"path missing-interior control accepted");
                        found=true;++negatives;
                    }
                    require(found,"path negative control has no real interior");
                }
                ++cases;
            }
        }
        require(failed==0,"path complete-image comparison failed; matrix evidence retained");
        std::cout << "VULKAN_PATH_PASS cases=" << cases << " partial_samples=" << partial << " negative_controls=" << negatives
            << " direct winding union stripes alpha ordered_overlay repeat guards index16_32 resident_uploads=0\n";
    }catch(const std::exception& error){std::cerr << "FAIL " << error.what() << '\n';return 1;}
}
