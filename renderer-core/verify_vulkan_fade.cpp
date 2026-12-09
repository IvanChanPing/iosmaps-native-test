#include "verify_vulkan_path_common.hpp"
#include "vulkan_fade.hpp"

namespace {
// Purpose: isolate host failure cleanup from app frame-lifetime policy.
// Invocation: fade verifier scope exit. Contract: actual device idle then command reset
// precedes target destruction, including failures during command recording.
// Verification: serial guards run between real submit and fence observation.
struct FadeTarget {
    Target& target;
    VulkanFadeLayer layer;
    ~FadeTarget() {
        target.api.vkDeviceWaitIdle(target.device);
        if (target.pool) target.api.vkResetCommandPool(target.device,target.pool,0);
        layer.shutdown(UINT64_MAX);
    }
};
}
// Purpose: compare the actual source fade rule using captured geometry and both APIs.
// Invocation: verify_vulkan_fade fixture-directory. Contract: preserve existing path/opaque
// tests; reuse their targets, complete-image proof and negative controls. Transparent versus
// opaque layer backgrounds, source alpha, quarter fade values, clips and orientations remain
// separate axes. Only source/grid-proven boundary coverage may differ; RGBA interiors exact.
// Verification: no target reuse/destruction before an observed submit fence; every repeat exact.
int main(int argc,char** argv) {
    if(argc!=2)return 2;
    try {
        int cases=0,failures=0,negatives=0,guards=0;size_t partial=0;
        for(const std::string& name : {"fill","stroke"})for(bool wide : {false,true}) {
            if(name=="fill" && wide)continue;
            std::string prefix=std::string(argv[1])+"/"+name;
            VulkanFlatGeometry geometry{read(prefix+".vertices"),read(prefix+(wide ? ".indices32" : ".indices16")),wide,name=="stroke"};
            Target target;target.initialize(geometry,true);GlesTarget gles(geometry);
            FadeTarget fadeTarget{target,{}};auto& layer=fadeTarget.layer;
            check(layer.initialize(target.physical,target.device,target.renderPass,size,size,VK_FORMAT_D24_UNORM_S8_UINT,target.pass->memory()),"fade_target");
            // Purpose: bind painting pipelines to the actual layer dependency contract.
            // Invocation: once per host target. Contract: format equality alone does not
            // establish render-pass compatibility; the composite uses its separate pass.
            // Verification: current pipeline receives the exact layer render-pass handle.
            PathTarget pathTarget{target,{}};auto& paths=pathTarget.pass;
            check(paths.initialize(target.physical,target.device,layer.pass(),VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_D24_UNORM_S8_UINT,target.pass->memory()),"fade_path_pipelines");
            const auto& vertices=target.pass->vertexBuffer();const auto& indices=target.pass->indexBuffer();
            VulkanPathBinding binding{vertices.buffer,indices.buffer,vertices.offset,indices.offset,geometry.count(),wide,geometry.stroke,true,true};
            std::string resident=target.pass->record();
            for(auto angle : {std::array<float,2>{0,0},std::array<float,2>{0.6f,0.45f},std::array<float,2>{0.9f,-1.2f}})
            for(auto clip : {std::array<float,4>{0,0,1,1},std::array<float,4>{0.8f,0,0.95f,1}})
            for(unsigned orientation=0;orientation<8;++orientation)for(float tx : {0.f,16.f})
            for(float alpha : {0.f,0.25f,0.5f,0.75f,1.f})for(bool opaque : {false,true})for(uint32_t colour : {0xff276fc0u,0x80276fc0u}) {
                const float stripe[4]{};float radius=geometry.stroke ? 1.5f/size : 0;
                auto transform=static_cast<VkSurfaceTransformFlagBitsKHR>(1u<<orientation);
                auto push=make_path_push(size,size,angle[0],angle[1],tx,size,size,clip.data(),radius,colour,stripe,transform);
                auto flat=make_flat_push(size,size,angle[0],angle[1],tx,size,size,clip.data(),radius,0xff276fc0);
                VkClearColorValue background{};if(opaque)background={{249.f/255,245.f/255,237.f/255,1}};
                auto before=[&](VkCommandBuffer command) {
                    layer.begin(command,target.completedSerial,background);
                    paths.draw(command,size,size,binding,push);layer.end(command);
                };
                auto record=[&](VkCommandBuffer command){layer.composite(command,target.framebuffer,alpha,{{0,0},{size,size}});};
                auto submitted=[&](uint64_t serial) {
                    layer.submitted(serial);
                    // Destruction still waits for the last reader's fence. Reuse in a later submission on the same queue is
                    // GPU-ordered by the layer pass's external dependency (2026-12-10, see VulkanFadeLayer::begin).
                    require(!layer.shutdown(target.completedSerial),"fade destroyed before fence observation");++guards;
                };
                auto raw=target.draw(flat,record,before,submitted);auto actual=presentedImage(raw,orientation);
                auto glRecord=[&](TileGpuRenderer& renderer,uint64_t id) {
                    renderer.beginLayer(size,size);if(opaque)renderer.begin(size,size);
                    renderer.draw(id,tx,size,size,clip.data(),radius,colour,stripe,true);
                    renderer.endLayer();glBindFramebuffer(GL_FRAMEBUFFER,gles.framebuffer);renderer.begin(size,size);
                    renderer.setPitch(0);renderer.setBearing(0);const float full[]{0,0,1,1};
                    renderer.composite(alpha,0,size,size,full);
                };
                auto expected=gles.draw(angle[0],angle[1],tx,clip.data(),radius,glRecord);
                std::array<uint8_t,4> backgroundPixel{249,245,237,255};bool foundBackground=false;
                for(size_t i=0;i<expected.size();i+=4)if(expected[i]==249 && expected[i+1]==245 && expected[i+2]==237) {
                    std::memcpy(backgroundPixel.data(),expected.data()+i,4);foundBackground=true;break;
                }
                require(foundBackground,"fade reference has no unpainted background");
                auto comparison=comparePath(actual,expected,geometry,flat,target.subpixelBits,gles.subpixelBits,backgroundPixel);partial+=comparison.partial;
                if(comparison.hard) {
                    ++failures;std::cout << "FADE_DIFFERENCE kind=" << name << " wide=" << wide << " camera=" << angle[0] << ',' << angle[1]
                        << " tx=" << tx << " clip=" << clip[0] << " orientation=" << orientation << " alpha=" << alpha << " opaque=" << opaque
                        << " colour=" << colour << " raw=" << comparison.raw << " partial=" << comparison.partial << " hard=" << comparison.hard << '\n';
                    for(size_t i=0,shown=0;i<actual.size() && shown<3;i+=4)if(std::memcmp(actual.data()+i,expected.data()+i,4)) {
                        std::cout << "FADE_PIXEL x=" << (i/4)%size << " y=" << (i/4)/size;
                        for(int c=0;c<4;++c)std::cout << " vk" << c << '=' << unsigned(actual[i+c]) << " gl" << c << '=' << unsigned(expected[i+c]);
                        std::cout << '\n';++shown;
                    }
                }
                target.bytes(geometry.vertices,target.vertexCopy);if(!geometry.indices.empty())target.bytes(geometry.indices,target.indexCopy);
                require(target.draw(flat,record,before,submitted)==raw,"fade repeated frame differs");
                require(gles.draw(angle[0],angle[1],tx,clip.data(),radius,glRecord)==expected,"GLES fade repeat differs");
                require(gles.renderer->uploadedBytes==0 && resident==target.pass->record(),"resident fade uploaded/reallocated");
                require(target.pass->memory().committed()<=VulkanMemory::ceiling,"fade physical memory ceiling");
                if(clip[0]==0 && alpha>0) {
                    bool found=false;
                    for(uint32_t y=16;y<size && !found;y+=16)for(uint32_t x=16;x<size && !found;x+=16) {
                        size_t i=(y*size+x)*4;if(!std::memcmp(expected.data()+i,backgroundPixel.data(),4) || std::memcmp(actual.data()+i,expected.data()+i,4))continue;
                        double distance=0;if(!geometry.stroke)boundaryEvidence(geometry,flat,x+0.5,y+0.5,target.subpixelBits,gles.subpixelBits,false,&distance);
                        if(!geometry.stroke && distance<=1)continue;
                        auto damaged=actual;std::memcpy(damaged.data()+i,backgroundPixel.data(),4);
                        require(comparePath(damaged,expected,geometry,flat,target.subpixelBits,gles.subpixelBits,backgroundPixel).hard>0,"fade missing-interior control accepted");
                        found=true;++negatives;
                    }
                    require(found,"fade negative control has no real interior");
                }
                ++cases;
            }
        }
        require(failures==0,"fade complete-image comparison failed; matrix evidence retained");
        std::cout << "VULKAN_FADE_PASS cases=" << cases << " partial_samples=" << partial << " negative_controls=" << negatives
            << " fence_guards=" << guards << " transparent opaque alpha camera clip orientation repeat bytes guards resident_uploads=0\n";
        return 0;
    }catch(const std::exception& error){std::cerr << "FAIL " << error.what() << '\n';return 1;}
}
