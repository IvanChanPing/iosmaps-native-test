#pragma once
// Purpose: fresh display-only label pass for the requirements-driven text engine.
// Invocation: VkRenderer after its slot fence, before map render pass; draw follows map geometry.
// Contract: four 1024-square RG8 text pages and two RGBA8 artwork pages; no expanded text pixels.
// 4096 quads, packed 8-byte vertices/shared UInt16 indices. Pages retire only after both in-flight slots.
// Source meshes, words and appearances stay immutable across zoom/Surface recreation; no layer fades.
// Visual: bent road names, horizontal place names, original Apple badges/shields, global collision rejection.
// Verification: Actions shader/native/platform checks and actual road/place/POI/shield tour screenshots.
#include "text_engine.hpp"
#include <volk.h>
#include <unordered_map>
namespace iosmaps::core {
class VkLabels {
public:
    struct Tile { const MeshStyle* style;std::array<float,4> quant,transform,clip; };
    struct Stats { std::size_t roads=0,places=0,pois=0,shields=0,pending=0,quads=0,atlasBytes=0,gpuBytes=0,uploadedBytes=0;bool retry=false; };
    VkLabels(VkPhysicalDevice physical,VkDevice device,VkRenderPass pass):physical_(physical),device_(device),pass_(pass){}
    ~VkLabels();
    bool init(std::string&);
    bool prepare(VkCommandBuffer,unsigned,std::uint64_t,const std::vector<Tile>&,int,float,unsigned,unsigned,Stats&,std::string&);
    void draw(VkCommandBuffer,unsigned,const float[4]);
    void presented(); // called only after successful vkQueuePresentKHR, emits first-visible tile cost receipts
private:
    struct Buffer { VkBuffer buffer=VK_NULL_HANDLE;VkDeviceMemory memory=VK_NULL_HANDLE;VkDeviceSize bytes=0; };
    struct Page { VkImage image=VK_NULL_HANDLE;VkImageView view=VK_NULL_HANDLE;VkDeviceMemory memory=VK_NULL_HANDLE;VkDescriptorSet set=VK_NULL_HANDLE;
        int channels=2,x=1,y=1,row=0;bool initialized=false,clear=true;std::uint64_t last=0;VkDeviceSize bytes=0; };
    struct Region { unsigned page;int x,y,w,h; };
    struct Vertex { std::int16_t x,y;std::uint16_t u,v; };
    static_assert(sizeof(Vertex)==8,"compact label vertex");
    struct Batch { unsigned first,count,page;std::uint32_t fill,halo;bool artwork; };
    std::uint32_t memoryType(std::uint32_t,VkMemoryPropertyFlags);
    bool makeBuffer(Buffer&,VkDeviceSize,VkBufferUsageFlags,const void*,std::string&);
    void release(Buffer&);
    bool makePage(int,std::string&);
    bool upload(VkCommandBuffer,unsigned,std::uint64_t,const Word&,Region&,Stats&,std::string&);
    VkPhysicalDevice physical_;VkDevice device_;VkRenderPass pass_;
    VkDescriptorSetLayout descriptors_=VK_NULL_HANDLE;VkDescriptorPool pool_=VK_NULL_HANDLE;VkSampler sampler_=VK_NULL_HANDLE;
    VkPipelineLayout layout_=VK_NULL_HANDLE;VkPipeline pipeline_=VK_NULL_HANDLE;
    Buffer indices_,vertices_[2];std::vector<Buffer> staging_[2];std::vector<Page> pages_;
    std::unordered_map<std::string,Region> regions_;std::vector<Batch> batches_;
    struct Receipt { std::shared_ptr<const LabelData> text;std::size_t bytes=0; };
    std::vector<Receipt> receipts_;
    std::size_t uploadedTotal_=0;bool retirementPending_=false;
};
}
