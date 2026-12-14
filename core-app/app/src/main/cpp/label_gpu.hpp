#pragma once
// Purpose: fresh display-only label pass for the requirements-driven text engine.
// Invocation: VkRenderer after its slot fence, before map render pass; draw follows map geometry.
// Contract: four1024-square RG8 coverage/SDF pages and two RGBA8 artwork/colour-glyph pages.
// 4096 quads, packed8-byte vertices/shared UInt16 indices. Individual freed slots retire behind both frame fences.
// Source meshes/runs/looks stay immutable; frame-owned glyph images use the native256/1023/200 LRU.
// Visual: bent road names, horizontal place names, original Apple badges/shields, global collision rejection.
// Verification: Actions shader/native/platform checks and actual road/place/POI/shield tour screenshots.
#include "text_engine.hpp"
#include "glyph_policy.hpp"
#include "label_draw.hpp"
#include "label_slots.hpp"
#include "fade_state.hpp"
#include "camera.hpp"
#include <volk.h>
#include <unordered_map>
#include <map>
#include <set>
namespace iosmaps::core {
class VkLabels {
public:
    struct Tile { const MeshStyle* style;std::array<float,4> quant,transform,clip;TileKey family,source;std::uint64_t revision=0;float opacity=1; };
    struct Stats { std::size_t roads=0,places=0,pois=0,shields=0,pending=0,quads=0,atlasBytes=0,gpuBytes=0,uploadedBytes=0,
        glyphs=0,evictions=0,rasters=0,glyphBytes=0,drawCalls=0,submittedQuads=0,descriptorBinds=0,pushes=0,commandsSkipped=0;bool retry=false; };
    VkLabels(VkPhysicalDevice physical,VkDevice device,VkRenderPass pass):physical_(physical),device_(device),pass_(pass),lastRasterCount_(glyphRasterCount()){}
    ~VkLabels();
    bool init(std::string&);
    bool prepare(VkCommandBuffer,unsigned,std::uint64_t,const std::vector<Tile>&,const CameraState&,FrameClock&,FadeTotals&,bool,Stats&,std::string&);
    bool fading() const;
    std::size_t activeCount() const;
    void draw(VkCommandBuffer,unsigned,const float[4],Stats&);
    void presented(); // called only after successful vkQueuePresentKHR, emits first-visible tile cost receipts
    // Purpose: Android onTrimMemory (memory list item 2). Invocation: VkRenderer::trimMemory after vkDeviceWaitIdle.
    // Contract: drops every label unit, glyph cell, atlas region and atlas page image (descriptor sets stay for reuse).
    struct TrimStats { std::size_t pages=0,bytes=0,glyphs=0; };
    TrimStats trim();
private:
    struct Buffer { VkBuffer buffer=VK_NULL_HANDLE;VkDeviceMemory memory=VK_NULL_HANDLE;VkDeviceSize bytes=0;void* mapped=nullptr; };
    struct Page { VkImage image=VK_NULL_HANDLE;VkImageView view=VK_NULL_HANDLE;VkDeviceMemory memory=VK_NULL_HANDLE;VkDescriptorSet set=VK_NULL_HANDLE;
        int channels=2;bool initialized=false,clear=true;std::uint64_t last=0;VkDeviceSize bytes=0;
        std::vector<std::array<int,4>> free={{0,0,1024,1024}}; };
    struct Region { unsigned page;int x,y,w,h; };
    struct Vertex { std::int16_t x,y;std::uint16_t u,v; };
    static_assert(sizeof(Vertex)==8,"compact label vertex");
    using Batch=LabelBatch;
    // Fixed compact quad slots; only changed geometry is copied after the corresponding slot fence.
    // A unit owns all of its artwork/text/shield quads and one fade. Fade ticks change no vertex bytes.
    struct QuadSlot { std::array<Vertex,4> vertices{};Batch batch{};bool used=false;unsigned dirty=3; };
    struct Unit { LabelFade fade;bool wanted=false,inheritTile=false;CameraState camera;TileKey family;std::uint64_t revision=0;float tileAlpha=1,anchorX=0,anchorY=0;std::vector<unsigned> quads;
        std::vector<std::string> images;unsigned kind=0; };
    std::array<QuadSlot,4096> quads_{};
    FreeLabelSlots<4096> freeSlots_; // rebuilt from quads_.used once per layout; preserves lowest-index allocation
    std::map<std::string,Unit> units_;
    // Purpose: reuse rank ordering across camera-only layouts without retaining pointers into a frame's Tile vector.
    // Invocation: prepare layout; Contract: rebuild on ordered source/payload changes, resolve tile indices each frame.
    // Verification: source identity/rank immutability audit and existing collision/tour gates.
    struct Candidate { std::size_t tile,index;unsigned rank; };
    std::vector<Candidate> candidates_;
    std::vector<const MeshStyle*> candidateSources_;
    std::vector<std::weak_ptr<const LabelData>> candidateTexts_; // expires on source removal; prevents allocator-address reuse
    CameraState camera_;
    FrameClock* clock_=nullptr;FadeTotals* totals_=nullptr;
    std::uint32_t memoryType(std::uint32_t,VkMemoryPropertyFlags);
    bool makeBuffer(Buffer&,VkDeviceSize,VkBufferUsageFlags,const void*,std::string&);
    void release(Buffer&);
    bool makePage(int,std::string&);
    bool createPageImage(Page&,std::string&); // image/memory/view for a new or released page slot (memory list item 4)
    void releasePage(Page&);                  // frees the page image; the slot and its descriptor set are reused later
    bool upload(VkCommandBuffer,unsigned,std::uint64_t,const Word&,Region&,Stats&,std::string&);
    VkPhysicalDevice physical_;VkDevice device_;VkRenderPass pass_;
    VkDescriptorSetLayout descriptors_=VK_NULL_HANDLE;VkDescriptorPool pool_=VK_NULL_HANDLE;VkSampler sampler_=VK_NULL_HANDLE;
    VkPipelineLayout layout_=VK_NULL_HANDLE;VkPipeline pipeline_=VK_NULL_HANDLE;
    Buffer indices_,vertices_[2];std::vector<Buffer> staging_[2];std::vector<Page> pages_;
    std::unordered_map<std::string,Region> regions_;
    struct Retired { Region region;std::uint64_t frame; };
    std::vector<Retired> retired_;
    FrameGlyphCache<GlyphCell> glyphs_;
    std::size_t lastRasterCount_=0;
    struct Receipt { std::shared_ptr<const LabelData> text;std::size_t bytes=0; };
    std::vector<Receipt> receipts_;
    std::set<std::array<unsigned,4>> appearanceReceipts_;
    double completedShowMs_=-1,completedHideMs_=-1,lastCompletionSample_=-1,lastMidSample_=-1;
    std::size_t uploadedTotal_=0;bool retirementPending_=false;
};
}
