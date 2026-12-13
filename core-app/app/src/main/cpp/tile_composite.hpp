#pragma once
#include <volk.h>
#include <string>

namespace iosmaps::core {
// Purpose: share map attachment/dependency policy, including destination CLEAR/LOAD and the grouped variant.
// Invocation: swapchain creation and TileComposite::init. Contract: identical destination CLEAR/LOAD references;
// grouped pipelines use their additional opacity attachment. All passes share depth/stencil dependency policy.
// Verification: host Vulkan pixel regression uses these same passes.
bool makeMapPass(VkDevice,VkFormat,VkFormat,VkAttachmentLoadOp,VkImageLayout,VkImageLayout,VkRenderPass&,std::string&,VkFormat mask=VK_FORMAT_UNDEFINED);

// Purpose: apply source-family opacity once to the finished map, preserving road colour during tile fades.
// Invocation: VkRenderer::drawTiles only for a cohort with fractional opacity. Contract: one extent-sized
// premultiplied UNORM colour image plus a queried R8 opacity field (colour-format fallback), reused across
// cohorts/frames; no tile pixels or CPU readback. One fullscreen blend preserves projected buildings beyond
// source clips and needs no destination stencil mask. Caller idles before extent release.
// Visual: land, roads and buildings fade together; intrinsic style alpha and normal label fades stay separate.
// Verification: tile_composite_check reads actual Vulkan pixels across opacity/clip/reuse/resize cases.
class TileComposite {
public:
    TileComposite(VkPhysicalDevice physical,VkDevice device,VkFormat color,VkFormat stencil)
        :physical_(physical),device_(device),color_(color),stencil_(stencil){}
    ~TileComposite();
    TileComposite(const TileComposite&)=delete;
    TileComposite& operator=(const TileComposite&)=delete;
    bool init(VkRenderPass compatible,VkImageLayout destinationLayout,std::string&);
    bool ensure(VkExtent2D,VkImageView stencilView,std::string&);
    void releaseExtent();
    void begin(VkCommandBuffer);
    void end(VkCommandBuffer);
    void resume(VkCommandBuffer,VkFramebuffer);
    void draw(VkCommandBuffer);
    VkRenderPass groupPass()const{return groupPass_;}
    VkFormat maskFormat()const{return maskFormat_;}
    VkDeviceSize bytes()const{return bytes_;}
private:
    VkPhysicalDevice physical_;VkDevice device_;VkFormat color_,stencil_,maskFormat_=VK_FORMAT_UNDEFINED;
    VkExtent2D extent_{};VkDeviceSize bytes_=0;bool sampled_=false;
    VkRenderPass groupPass_=VK_NULL_HANDLE,loadPass_=VK_NULL_HANDLE;
    VkImage image_=VK_NULL_HANDLE;VkDeviceMemory memory_=VK_NULL_HANDLE;
    VkImageView view_=VK_NULL_HANDLE;VkFramebuffer framebuffer_=VK_NULL_HANDLE;
    VkImage maskImage_=VK_NULL_HANDLE;VkDeviceMemory maskMemory_=VK_NULL_HANDLE;VkImageView maskView_=VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptors_=VK_NULL_HANDLE;VkDescriptorPool pool_=VK_NULL_HANDLE;
    VkDescriptorSet set_=VK_NULL_HANDLE;VkSampler sampler_=VK_NULL_HANDLE;
    VkPipelineLayout layout_=VK_NULL_HANDLE;VkPipeline pipeline_=VK_NULL_HANDLE;
};
}
