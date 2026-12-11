#pragma once
// Purpose: render platform-shaped source names through a bounded shared Vulkan atlas.
// Invocation: VkRenderer after its frame fence, before the map render pass, then after map draws.
// Contract: render-thread ownership,4x1024 atlas pages,4096 quads/frame,8-byte vertices/UInt16 shared indices;
// staging allocations wait for the corresponding frame fence. Source tile geometry is never rebuilt on zoom.
// Visual: dark source lettering/halos, curved roads, horizontal point names; global nonoverlapping admission.
// Verification: Actions native layout checks, JNI/raster linkage and real content tour screenshots.
#include "labels.hpp"
#include <volk.h>
#include <array>
#include <map>
#include <string>
#include <vector>
namespace iosmaps::core {
class VkLabels {
public:
    struct Tile { const MeshStyle* style; std::array<float,4> quant, transform, clip; };
    struct Stats { std::size_t roads=0,places=0,pending=0,quads=0,atlasBytes=0,gpuBytes=0; bool retry=false; };
    VkLabels(VkPhysicalDevice physical,VkDevice device,VkRenderPass pass):physical_(physical),device_(device),pass_(pass){}
    ~VkLabels();
    bool init(std::string& error);
    bool prepare(VkCommandBuffer cmd,unsigned slot,std::uint64_t frame,const std::vector<Tile>& tiles,
                 int zoom,float density,unsigned width,unsigned height,Stats& stats,std::string& error);
    void draw(VkCommandBuffer cmd,unsigned slot,const float rotation[4]);
private:
    struct Buffer { VkBuffer buffer=VK_NULL_HANDLE;VkDeviceMemory memory=VK_NULL_HANDLE;VkDeviceSize bytes=0; };
    struct Page { VkImage image=VK_NULL_HANDLE;VkImageView view=VK_NULL_HANDLE;VkDeviceMemory memory=VK_NULL_HANDLE;VkDescriptorSet set=VK_NULL_HANDLE;int x=1,y=1,row=0;bool initialized=false,clear=false;std::uint64_t last=0;VkDeviceSize bytes=0; };
    struct Region { unsigned page;int x,y,w,h; };
    struct Vertex { std::int16_t x,y;std::uint16_t u,v; };
    struct Batch { unsigned first,count,page;std::uint32_t fill,halo; };
    std::uint32_t memoryType(std::uint32_t bits,VkMemoryPropertyFlags flags) const;
    bool buffer(Buffer& out,VkDeviceSize size,VkBufferUsageFlags usage,const void* bytes,std::string& error);
    void release(Buffer& b);
    bool page(std::string& error);
    bool upload(VkCommandBuffer cmd,unsigned slot,std::uint64_t frame,const std::shared_ptr<Word>& word,Region& region,std::string& error);
    VkPhysicalDevice physical_;VkDevice device_;VkRenderPass pass_;
    VkDescriptorSetLayout descriptors_=VK_NULL_HANDLE;VkDescriptorPool pool_=VK_NULL_HANDLE;VkSampler sampler_=VK_NULL_HANDLE;
    VkPipelineLayout layout_=VK_NULL_HANDLE;VkPipeline pipeline_=VK_NULL_HANDLE;
    Buffer indices_, vertices_[2];std::vector<Buffer> staging_[2];
    std::vector<Page> pages_;std::map<std::string,Region> words_;std::vector<Batch> batches_;
    bool retry_=false;
};
}
