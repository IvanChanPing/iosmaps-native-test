#include "label_gpu.hpp"
#include "label_layout.hpp"
#include "diag.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
namespace iosmaps::core {
namespace {
const std::uint32_t vertexCode[] =
#include "label.vert.inc"
;
const std::uint32_t fragmentCode[] =
#include "label.frag.inc"
;
bool ok(VkResult result,const char* operation,std::string& error){if(result==VK_SUCCESS)return true;error=std::string(operation)+": "+std::to_string(result);return false;}
struct Push { float rotation[4],fill[4],halo[4],sdf[4],retained[4]; };
void rgba(std::uint32_t c,float* out){out[0]=float((c>>16)&255)/255;out[1]=float((c>>8)&255)/255;out[2]=float(c&255)/255;out[3]=float(c>>24)/255;}
}
std::uint32_t VkLabels::memoryType(std::uint32_t bits,VkMemoryPropertyFlags flags){
    VkPhysicalDeviceMemoryProperties properties;vkGetPhysicalDeviceMemoryProperties(physical_,&properties);
    for(unsigned i=0;i<properties.memoryTypeCount;++i)if((bits&(1u<<i))&&(properties.memoryTypes[i].propertyFlags&flags)==flags)return i;
    throw std::runtime_error("label GPU memory type");
}
void VkLabels::release(Buffer& b){if(b.mapped)vkUnmapMemory(device_,b.memory);if(b.buffer)vkDestroyBuffer(device_,b.buffer,nullptr);if(b.memory)vkFreeMemory(device_,b.memory,nullptr);b={};}
bool VkLabels::makeBuffer(Buffer& b,VkDeviceSize bytes,VkBufferUsageFlags usage,const void* source,std::string& error){
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};info.size=bytes;info.usage=usage;
    if(!ok(vkCreateBuffer(device_,&info,nullptr,&b.buffer),"label buffer",error))return false;
    VkMemoryRequirements req;vkGetBufferMemoryRequirements(device_,b.buffer,&req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};alloc.allocationSize=req.size;
    alloc.memoryTypeIndex=memoryType(req.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if(!ok(vkAllocateMemory(device_,&alloc,nullptr,&b.memory),"label buffer memory",error)||!ok(vkBindBufferMemory(device_,b.buffer,b.memory,0),"label buffer bind",error)){release(b);return false;}
    b.bytes=req.size;
    if(source){void* mapped=nullptr;if(!ok(vkMapMemory(device_,b.memory,0,bytes,0,&mapped),"label map",error)){release(b);return false;}
        std::memcpy(mapped,source,bytes);vkUnmapMemory(device_,b.memory);}
    return true;
}
VkLabels::~VkLabels(){
    for(auto& slot:staging_)for(auto& b:slot)release(b);
    for(auto& b:vertices_)release(b);release(indices_);
    if(pipeline_)vkDestroyPipeline(device_,pipeline_,nullptr);if(layout_)vkDestroyPipelineLayout(device_,layout_,nullptr);
    for(auto& p:pages_){if(p.view)vkDestroyImageView(device_,p.view,nullptr);if(p.image)vkDestroyImage(device_,p.image,nullptr);if(p.memory)vkFreeMemory(device_,p.memory,nullptr);}
    if(pool_)vkDestroyDescriptorPool(device_,pool_,nullptr);if(sampler_)vkDestroySampler(device_,sampler_,nullptr);if(descriptors_)vkDestroyDescriptorSetLayout(device_,descriptors_,nullptr);
}
bool VkLabels::init(std::string& error){
    for(auto format:{VK_FORMAT_R8G8_UNORM,VK_FORMAT_R8G8B8A8_UNORM}){VkFormatProperties props;vkGetPhysicalDeviceFormatProperties(physical_,format,&props);
        const auto required=VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT|VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if((props.optimalTilingFeatures&required)!=required){error="required label atlas format unsupported";return false;}}
    VkDescriptorSetLayoutBinding binding{0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr};
    VkDescriptorSetLayoutCreateInfo di{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};di.bindingCount=1;di.pBindings=&binding;
    if(!ok(vkCreateDescriptorSetLayout(device_,&di,nullptr,&descriptors_),"label descriptors",error))return false;
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,6};VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets=6;pool.poolSizeCount=1;pool.pPoolSizes=&size;if(!ok(vkCreateDescriptorPool(device_,&pool,nullptr,&pool_),"label descriptor pool",error))return false;
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};sampler.magFilter=sampler.minFilter=VK_FILTER_LINEAR;
    sampler.addressModeU=sampler.addressModeV=sampler.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;sampler.maxLod=0;
    if(!ok(vkCreateSampler(device_,&sampler,nullptr,&sampler_),"label sampler",error))return false;
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(Push)};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};li.setLayoutCount=1;li.pSetLayouts=&descriptors_;li.pushConstantRangeCount=1;li.pPushConstantRanges=&range;
    if(!ok(vkCreatePipelineLayout(device_,&li,nullptr,&layout_),"label layout",error))return false;
    struct Modules { VkDevice d;VkShaderModule m[2]{};~Modules(){for(auto s:m)if(s)vkDestroyShaderModule(d,s,nullptr);} } modules{device_};
    const std::uint32_t* code[]={vertexCode,fragmentCode};const std::size_t lengths[]={sizeof(vertexCode),sizeof(fragmentCode)};
    VkPipelineShaderStageCreateInfo stages[2]{};
    for(unsigned i=0;i<2;++i){VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};si.codeSize=lengths[i];si.pCode=code[i];
        if(!ok(vkCreateShaderModule(device_,&si,nullptr,&modules.m[i]),"label shader",error))return false;
        stages[i].sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;stages[i].stage=i?VK_SHADER_STAGE_FRAGMENT_BIT:VK_SHADER_STAGE_VERTEX_BIT;stages[i].module=modules.m[i];stages[i].pName="main";}
    VkVertexInputBindingDescription vb{0,sizeof(Vertex),VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attributes[]={{0,0,VK_FORMAT_R16G16_SNORM,0},{1,0,VK_FORMAT_R16G16_UNORM,4}};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};vi.vertexBindingDescriptionCount=1;vi.pVertexBindingDescriptions=&vb;vi.vertexAttributeDescriptionCount=2;vi.pVertexAttributeDescriptions=attributes;
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};assembly.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};viewport.viewportCount=viewport.scissorCount=1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};raster.polygonMode=VK_POLYGON_MODE_FILL;raster.cullMode=VK_CULL_MODE_NONE;raster.frontFace=VK_FRONT_FACE_COUNTER_CLOCKWISE;raster.lineWidth=1;
    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};samples.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState blend{};blend.blendEnable=VK_TRUE;blend.srcColorBlendFactor=blend.srcAlphaBlendFactor=VK_BLEND_FACTOR_ONE;
    blend.dstColorBlendFactor=blend.dstAlphaBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;blend.colorBlendOp=blend.alphaBlendOp=VK_BLEND_OP_ADD;blend.colorWriteMask=15;
    VkPipelineColorBlendStateCreateInfo color{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};color.attachmentCount=1;color.pAttachments=&blend;
    VkDynamicState dynamic[]={VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR};VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};ds.dynamicStateCount=2;ds.pDynamicStates=dynamic;
    VkGraphicsPipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};pipeline.stageCount=2;pipeline.pStages=stages;pipeline.pVertexInputState=&vi;
    pipeline.pInputAssemblyState=&assembly;pipeline.pViewportState=&viewport;pipeline.pRasterizationState=&raster;pipeline.pMultisampleState=&samples;
    pipeline.pDepthStencilState=&depth;pipeline.pColorBlendState=&color;pipeline.pDynamicState=&ds;pipeline.layout=layout_;pipeline.renderPass=pass_;
    if(!ok(vkCreateGraphicsPipelines(device_,VK_NULL_HANDLE,1,&pipeline,nullptr,&pipeline_),"label pipeline",error))return false;
    std::vector<std::uint16_t> indices;indices.reserve(4096*6);
    for(unsigned i=0;i<4096;++i)for(unsigned j:{0,1,2,2,3,0})indices.push_back(std::uint16_t(4*i+j));
    if(!makeBuffer(indices_,indices.size()*2,VK_BUFFER_USAGE_INDEX_BUFFER_BIT,indices.data(),error))return false;
    for(auto& buffer:vertices_){
        if(!makeBuffer(buffer,4096*4*sizeof(Vertex),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,nullptr,error))return false;
        if(!ok(vkMapMemory(device_,buffer.memory,0,4096*4*sizeof(Vertex),0,&buffer.mapped),"label retained map",error))return false;
    }
    return true;
}
bool VkLabels::makePage(int channels,std::string& error){
    Page p;p.channels=channels;
    if(!createPageImage(p,error))return false;
    pages_.push_back(p);return true;
}
// Purpose: free one empty atlas page (memory list item 4, 2026-12-14). Before this, pages were created up to 4 RG8 + 2
// RGBA8 (16 MiB) and destroyed only at teardown. Invocation: end of prepare when the page has no live or retiring region
// and was last used >2 frames ago (no in-flight frame samples it), and VkLabels::trim. Contract: the descriptor set is
// kept (pool has no free flag) and rewritten by createPageImage when the slot is used again.
void VkLabels::releasePage(Page& p){
    if(p.view)vkDestroyImageView(device_,p.view,nullptr);if(p.image)vkDestroyImage(device_,p.image,nullptr);if(p.memory)vkFreeMemory(device_,p.memory,nullptr);
    p.view=VK_NULL_HANDLE;p.image=VK_NULL_HANDLE;p.memory=VK_NULL_HANDLE;p.bytes=0;p.initialized=false;p.clear=true;p.last=0;
    p.free={{0,0,1024,1024}};
}
VkLabels::TrimStats VkLabels::trim(){
    TrimStats out;out.glyphs=glyphs_.size();
    glyphs_.clear();regions_.clear();retired_.clear();units_.clear();
    for(auto& q:quads_){q.used=false;q.dirty=3;}
    candidates_.clear();candidateSources_.clear();candidateTexts_.clear();
    for(auto& slot:staging_){for(auto& b:slot)release(b);slot.clear();}
    for(auto& p:pages_)if(p.image){out.bytes+=p.bytes;++out.pages;releasePage(p);}
    return out;
}
bool VkLabels::createPageImage(Page& p,std::string& error){
    const int channels=p.channels;
    auto cleanup=[&](){if(p.view)vkDestroyImageView(device_,p.view,nullptr);if(p.image)vkDestroyImage(device_,p.image,nullptr);if(p.memory)vkFreeMemory(device_,p.memory,nullptr);
        p.view=VK_NULL_HANDLE;p.image=VK_NULL_HANDLE;p.memory=VK_NULL_HANDLE;};
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};image.imageType=VK_IMAGE_TYPE_2D;image.format=channels==2?VK_FORMAT_R8G8_UNORM:VK_FORMAT_R8G8B8A8_UNORM;
    image.extent={1024,1024,1};image.mipLevels=image.arrayLayers=1;image.samples=VK_SAMPLE_COUNT_1_BIT;image.tiling=VK_IMAGE_TILING_OPTIMAL;
    image.usage=VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
    if(!ok(vkCreateImage(device_,&image,nullptr,&p.image),"label atlas image",error))return false;
    VkMemoryRequirements req;vkGetImageMemoryRequirements(device_,p.image,&req);VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};alloc.allocationSize=req.size;alloc.memoryTypeIndex=memoryType(req.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if(!ok(vkAllocateMemory(device_,&alloc,nullptr,&p.memory),"label atlas memory",error)||!ok(vkBindImageMemory(device_,p.image,p.memory,0),"label atlas bind",error)){cleanup();return false;}p.bytes=req.size;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};view.image=p.image;view.viewType=VK_IMAGE_VIEW_TYPE_2D;view.format=image.format;view.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    if(!ok(vkCreateImageView(device_,&view,nullptr,&p.view),"label atlas view",error)){cleanup();return false;}
    VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};sets.descriptorPool=pool_;sets.descriptorSetCount=1;sets.pSetLayouts=&descriptors_;
    // A released slot keeps its set (the pool cannot free single sets); it is rewritten here before any draw binds it.
    if(!p.set&&!ok(vkAllocateDescriptorSets(device_,&sets,&p.set),"label atlas set",error)){cleanup();return false;}
    VkDescriptorImageInfo info{sampler_,p.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet=p.set;write.dstBinding=0;write.descriptorCount=1;write.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;write.pImageInfo=&info;
    vkUpdateDescriptorSets(device_,1,&write,0,nullptr);return true;
}
// Purpose: upload admitted glyphs/artwork into shared pages, with individually reusable slots.
// Invocation: frame preparation after its slot fence. Contract: one transparent border per allocation;
// glyph eviction retires its rectangle for both in-flight slots before reuse. Existing page/transfer caps stay.
// Verification: Actions cache-slot policy and real tour; no platform or raster work on this caller.
bool VkLabels::upload(VkCommandBuffer cmd,unsigned slot,std::uint64_t frame,const Word& word,Region& region,Stats& stats,std::string& error){
    auto found=regions_.find(word.key);if(found!=regions_.end()){region=found->second;pages_[region.page].last=frame;return true;}
    const int w=word.width+2,h=word.height+2;
    const auto bytes=std::size_t(w)*h*word.channels;
    if(stats.uploadedBytes+bytes>1024*1024){stats.retry=true;++stats.pending;return false;}
    unsigned selected=unsigned(pages_.size());std::size_t freeIndex=0;
    auto fits=[&](Page& p){for(std::size_t i=0;i<p.free.size();++i)if(p.free[i][2]>=w&&p.free[i][3]>=h){freeIndex=i;return true;}return false;};
    unsigned count=0;
    for(unsigned i=0;i<pages_.size();++i)if(pages_[i].channels==word.channels){++count;if(selected==pages_.size()&&pages_[i].image&&fits(pages_[i]))selected=i;}
    if(selected==pages_.size()){
        unsigned spare=unsigned(pages_.size()); // a released slot (memory list item 4) is reused before a new one
        for(unsigned i=0;i<pages_.size();++i)if(pages_[i].channels==word.channels&&!pages_[i].image){spare=i;break;}
        if(spare!=pages_.size()){if(!createPageImage(pages_[spare],error))return false;selected=spare;}
        else if(count<unsigned(word.channels==2?4:2)){if(!makePage(word.channels,error))return false;selected=unsigned(pages_.size()-1);}
        else {for(unsigned i=0;i<pages_.size();++i)if(pages_[i].channels==word.channels&&pages_[i].last+2<frame){selected=i;break;}
            if(selected==pages_.size()){retirementPending_=true;++stats.pending;return false;}
            auto& p=pages_[selected];p.free={{0,0,1024,1024}};p.clear=true;
            for(auto i=regions_.begin();i!=regions_.end();)if(i->second.page==selected)i=regions_.erase(i);else ++i;
            retired_.erase(std::remove_if(retired_.begin(),retired_.end(),[&](const auto& r){return r.region.page==selected;}),retired_.end());
        }
    }
    auto& p=pages_[selected];if(!fits(p)){error="glyph exceeds atlas page";return false;}
    const auto rect=p.free[freeIndex];p.free.erase(p.free.begin()+freeIndex);
    const int x=rect[0]+1,y=rect[1]+1;
    if(rect[2]>w)p.free.push_back({rect[0]+w,rect[1],rect[2]-w,h});
    if(rect[3]>h)p.free.push_back({rect[0],rect[1]+h,rect[2],rect[3]-h});
    p.last=frame;
    std::vector<std::uint8_t> bordered(bytes);
    for(int row=0;row<word.height;++row)std::memcpy(bordered.data()+((std::size_t(row)+1)*w+1)*word.channels,
        word.pixels.data()+std::size_t(row)*word.width*word.channels,std::size_t(word.width)*word.channels);
    Buffer staging;if(!makeBuffer(staging,bytes,VK_BUFFER_USAGE_TRANSFER_SRC_BIT,bordered.data(),error))return false;
    staging_[slot].push_back(staging);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.srcAccessMask=p.initialized?VK_ACCESS_SHADER_READ_BIT:0;barrier.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout=p.initialized?VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:VK_IMAGE_LAYOUT_UNDEFINED;barrier.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.image=p.image;barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    vkCmdPipelineBarrier(cmd,p.initialized?VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    if(p.clear){VkClearColorValue clear{};vkCmdClearColorImage(cmd,p.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&clear,1,&barrier.subresourceRange);
        VkMemoryBarrier order{VK_STRUCTURE_TYPE_MEMORY_BARRIER};order.srcAccessMask=order.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&order,0,nullptr,0,nullptr);p.clear=false;}
    VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageOffset={x-1,y-1,0};copy.imageExtent={unsigned(w),unsigned(h),1};
    vkCmdCopyBufferToImage(cmd,staging.buffer,p.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
    barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;barrier.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;barrier.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&barrier);p.initialized=true;
    region={selected,x,y,word.width,word.height};regions_.emplace(word.key,region);stats.uploadedBytes+=bytes;return true;
}
// Purpose: place shared glyph quads from immutable Android-shaped runs.
// Invocation: demanded frame after the slot fence. Contract: frame LRU stamps every glyph use; default
// VectorKit256/1023/200 eviction releases CPU images and retires individual atlas slots. Road baseline is
// baseline-.5*lineHeight. Every supported device uses actual glyph IDs, including colour glyphs.
// Verification: Actions production glyph/coverage/platform fixtures and actual tour screenshots/counters.
bool VkLabels::prepare(VkCommandBuffer cmd,unsigned slot,std::uint64_t frame,const std::vector<Tile>& tiles,const CameraState& camera,FrameClock& clock,FadeTotals& totals,bool layoutChanged,Stats& stats,std::string& error){
    const float cameraZoom=float(camera.zoom),density=camera.density;
    const auto width=unsigned(camera.widthPx),height=unsigned(camera.heightPx);
    camera_=camera;clock_=&clock;totals_=&totals;completedShowMs_=completedHideMs_=-1;
    for(auto& b:staging_[slot])release(b);staging_[slot].clear();receipts_.clear();retirementPending_=false;
    // Purpose: tick retained units without layout/raster/buffer work on animation-only frames.
    // Invocation: the same acquired-frame clock as tiles. Contract: one unit alpha, source zoom cutoff,
    // active glyph/page references stamped before LRU retirement. Verification: presented fade receipts/CI.
    for(auto it=units_.begin();it!=units_.end();){auto& unit=it->second;
        if(unit.inheritTile){for(const auto& tile:tiles)if(tile.family==unit.family&&tile.revision==unit.revision){unit.tileAlpha=tile.opacity;break;}
            if(unit.tileAlpha>=1)unit.inheritTile=false;}
        const bool active=unit.fade.active();unit.fade.advance(clock.dt,cameraZoom,totals);
        if(active&&!unit.fade.active()){
            auto& duration=unit.fade.state==LabelFade::State::Visible?completedShowMs_:completedHideMs_;
            duration=std::max(duration,(clock.now-unit.fade.started)*1000);
        }
        if(unit.fade.state==LabelFade::State::Hidden){for(auto q:unit.quads)quads_[q].used=false;it=units_.erase(it);continue;}
        if(layoutChanged)unit.wanted=false;
        for(const auto& key:unit.images){if(key.rfind("glyph:",0)==0&&!glyphs_.touch(key,frame))layoutChanged=true;auto region=regions_.find(key);if(region==regions_.end())layoutChanged=true;else pages_[region->second.page].last=frame;}
        ++it;
    }
    if(layoutChanged)for(auto& [key,unit]:units_)unit.wanted=false;
    bool releasedSlots=false;
    for(auto it=retired_.begin();it!=retired_.end();)if(it->frame+2<frame){
        const auto r=it->region;pages_[r.page].free.push_back({r.x-1,r.y-1,r.w+2,r.h+2});it=retired_.erase(it);
        releasedSlots=true;
    }else ++it;
    // Merge adjacent free rectangles; fragmentation must not strand evicted glyph slots.
    if(releasedSlots)for(auto& p:pages_){bool merged=true;while(merged){merged=false;
        for(std::size_t i=0;i<p.free.size()&&!merged;++i)for(std::size_t j=i+1;j<p.free.size();++j){
            auto a=p.free[i],b=p.free[j];
            if(a[1]==b[1]&&a[3]==b[3]&&(a[0]+a[2]==b[0]||b[0]+b[2]==a[0]))a={std::min(a[0],b[0]),a[1],a[2]+b[2],a[3]};
            else if(a[0]==b[0]&&a[2]==b[2]&&(a[1]+a[3]==b[1]||b[1]+b[3]==a[1]))a={a[0],std::min(a[1],b[1]),a[2],a[3]+b[3]};
            else continue;
            p.free[i]=a;p.free.erase(p.free.begin()+j);merged=true;break;
        }}}
    if(!width||!height)return true;
    if(layoutChanged){
    // Purpose: remove repeated4096-slot scans from the measured label-preparation hotspot.
    // Invocation: after expired fades release their quads, once per actual layout.
    // Contract: same lowest free slot and capacity decisions; shrinking units return slots immediately.
    // Verification: production FreeLabelSlots parity/exhaustion tests; phone timing measures total effect.
    freeSlots_.reset([&](unsigned index){return quads_[index].used;});
    const float boundedZoom=std::clamp(cameraZoom,0.f,23.f);
    const int zoom=int(std::floor(boundedZoom));const float zoomFraction=boundedZoom-zoom;
    bool sameSources=candidateSources_.size()==tiles.size();
    for(std::size_t i=0;sameSources&&i<tiles.size();++i)sameSources=candidateSources_[i]==tiles[i].style&&
        candidateTexts_[i].lock().get()==tiles[i].style->text.get();
    if(!sameSources){candidateSources_.clear();candidateTexts_.clear();candidates_.clear();
        for(std::size_t t=0;t<tiles.size();++t){candidateSources_.push_back(tiles[t].style);candidateTexts_.push_back(tiles[t].style->text);
            for(std::size_t i=0;i<tiles[t].style->labels.size();++i)candidates_.push_back({t,i,tiles[t].style->labels[i].rank});}
        std::stable_sort(candidates_.begin(),candidates_.end(),[](auto& a,auto& b){return a.rank<b.rank;});}
    LabelCollision collision;collision.reset(12*density,int(width),int(height));
    struct Quad { float x[4],y[4],u0,u1,v0,v1;const Word* image;float edge; };
    auto vertex=[&](float x,float y,float u,float v){
        return Vertex{std::int16_t(std::lround(std::clamp(x/width-.5f,-1.f,1.f)*32767)),std::int16_t(std::lround(std::clamp(y/height-.5f,-1.f,1.f)*32767)),
            std::uint16_t(std::lround(u/1024*65535)),std::uint16_t(std::lround(v/1024*65535))};};
    auto rect=[](float x,float y,float w,float h,const Word* image,float edge){return Quad{{x,x+w,x+w,x},{y,y,y+h,y+h},0,float(image->width),0,float(image->height),image,edge};};
    std::set<std::string> seen;
    // Purpose: reuse candidate scratch storage instead of allocating it for every label during gestures.
    // Invocation: one prepare layout pass, on the render thread. Contract: clear elements before each
    // candidate; only copied vertices/regions/keys escape. Glyph references release on clear, and all
    // capacity releases at the end of this layout, so no persistent cache or cross-frame growth is added.
    // Verification: existing road/collision/glyph checks and source lifetime review; phone timing via upload.
    std::vector<std::array<float,2>> path;
    std::vector<Letter> letters;
    std::vector<Quad> quads;
    std::vector<std::shared_ptr<GlyphCell>> held;
    std::vector<Region> regions;
    Word tracked; // reuse interpolation vector capacity across candidates in this layout
    for(const auto& candidate:candidates_){const auto& t=tiles[candidate.tile];if(!t.style->text)continue;
        const auto& source=t.style->labels[candidate.index];const auto& ready=t.style->text->labels[candidate.index];
        tracked.cuts.clear();tracked.glyphs.clear();
        path.clear();letters.clear();quads.clear();held.clear();regions.clear();
        if(float(zoom)<std::max(float(source.minZoom),ready.minZoom)||float(zoom)>=ready.endZoom||source.path.start+std::uint64_t(source.path.count)>t.style->labelPoints.size()||!source.path.count)continue;
        path.reserve(source.path.count);
        for(unsigned j=0;j<source.path.count;++j){const auto p=t.style->labelPoints[source.path.start+j];
            path.push_back({((p.x/32767.f*t.quant[0]+t.quant[2])*t.transform[0]+t.transform[2]+1)*width/2,
                            ((p.y/32767.f*t.quant[1]+t.quant[3])*t.transform[1]+t.transform[3]+1)*height/2});}
        TextLook look;std::shared_ptr<const Word> lowerRun,upperRun;const Word* run=nullptr;
        if(ready.looks){look=(*ready.looks)[zoom];look.height+=((*ready.looks)[std::min(23,zoom+1)].height-look.height)*zoomFraction;
            const int lower=source.isShield?12:std::clamp(int(std::floor(look.height)),7,23);
            if(look.height>0&&(look.fill>>24))for(const auto& v:ready.variants)if(v.font==look.font&&v.stretch==look.stretch){
                if(v.trackingBucket==lower)lowerRun=v.word;
                if(v.trackingBucket==lower+1)upperRun=v.word;}
            run=lowerRun.get();
            // Purpose: interpolate only compatible neighbouring optical shapes, on actual layout changes.
            // Contract: glyph/font identities must agree; a ligature change selects a complete platform run.
            // No JNI, raster or fade-only buffer rebuild. Verification: Actions tracking and real tour.
            if(run&&upperRun&&!source.isShield){
                const float fraction=std::clamp(look.height-float(lower),0.f,1.f);
                bool compatible=run->lines==upperRun->lines&&run->glyphs.size()==upperRun->glyphs.size()&&run->cuts.size()==upperRun->cuts.size();
                if(compatible)for(std::size_t g=0;g<run->glyphs.size();++g)
                    if(run->glyphs[g].font!=upperRun->glyphs[g].font||run->glyphs[g].id!=upperRun->glyphs[g].id){compatible=false;break;}
                if(compatible&&fraction>0){
                    auto mix=[&](float a,float b){return a+(b-a)*fraction;};
                    tracked.stretch=run->stretch;tracked.lines=run->lines;tracked.advance=mix(run->advance,upperRun->advance);
                    tracked.lineHeight=mix(run->lineHeight,upperRun->lineHeight);tracked.baseline=mix(run->baseline,upperRun->baseline);
                    tracked.cuts.reserve(run->cuts.size());for(std::size_t c=0;c<run->cuts.size();++c)tracked.cuts.push_back(mix(run->cuts[c],upperRun->cuts[c]));
                    tracked.glyphs.reserve(run->glyphs.size());for(std::size_t g=0;g<run->glyphs.size();++g){const auto& a=run->glyphs[g];const auto& b=upperRun->glyphs[g];tracked.glyphs.push_back({a.font,a.id,mix(a.x,b.x),mix(a.y,b.y)});}
                    run=&tracked;
                }else if(!compatible&&fraction>=.5f)run=upperRun.get();
            }}
        const Word* artwork=ready.artwork.get();if(!run&&!artwork)continue;
        float anchorX=path[0][0],anchorY=path[0][1];
        if(source.isShield){float total=0;for(std::size_t i=1;i<path.size();++i)total+=std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);
            float target=total/2;for(std::size_t i=1;i<path.size();++i){const float length=std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);if(length>0&&target<=length){anchorX=path[i-1][0]+(path[i][0]-path[i-1][0])*target/length;anchorY=path[i-1][1]+(path[i][1]-path[i-1][1])*target/length;break;}target-=length;}}
        float scale=look.height*density/32;
        if(source.isShield&&artwork&&run)scale=std::min(scale,std::min(
            std::max(1.f,artwork->width*density/2-4*density)/run->advance,
            std::max(1.f,artwork->height*density/2-2*density)/run->lineHeight));
        if(run&&!source.point&&!source.isShield){
            if(run->lines!=1)continue; // a multi-paragraph caption cannot be laid along a single road baseline
            if(!roadLetters(path,run->cuts,scale,letters))continue;
            anchorX=letters[letters.size()/2].x;anchorY=letters[letters.size()/2].y;
        }
        if(anchorX<t.clip[0]||anchorY<t.clip[1]||anchorX>=t.clip[2]||anchorY>=t.clip[3])continue;
        const std::string displayIdentity=std::to_string(source.point)+":"+std::to_string(source.isShield)+":"+source.text+":"+std::to_string(source.type)+":"+std::to_string(source.shield);
        if(seen.count(displayIdentity))continue;
        // A shared word is not a label identity: two branches of the same business must not teleport one
        // retained unit between anchors. Immutable source/candidate identity survives identical reuploads.
        const std::string identity=displayIdentity+"@"+std::to_string(t.source.z)+"/"+std::to_string(t.source.x)+"/"+
            std::to_string(t.source.y)+":"+std::to_string(t.style->kind)+":"+std::to_string(t.revision)+":"+std::to_string(candidate.index);
        bool pending=false;
        if(artwork){const float s=density/2;quads.push_back(rect(anchorX-artwork->width*s/2,anchorY-artwork->height*s/2,artwork->width*s,artwork->height*s,artwork,.5f));}
        if(run){const int bucket=glyphBucket(scale*32);const float pixelScale=scale*32/bucket;
            float originX=anchorX-run->advance*scale/2;
            float baselineY=anchorY+(run->baseline-run->lineHeight*.5f)*scale;
            if(source.isShield){originX+=ready.captionOffset[0]*density;
                if(ready.captionOffset[1]>0&&artwork){const float half=artwork->height*density/4;
                    baselineY=anchorY+std::clamp(ready.captionOffset[1]*density-half,-half+run->baseline*scale,half-(run->lineHeight-run->baseline)*scale);}}
            // Purpose: place POI names beside the visible badge rather than outside its transparent shadow crop.
            // Invocation: non-shield artwork caption layout; CoreArtwork.measure supplies advance=visible diameter at2x.
            // Contract: convert that diameter to a screen radius once, retaining the existing3-point gap and full image.
            // Visual: names sit close to their icons; shield captions and text-only anchors keep their own placement.
            // Verification: actual365-row asset metrics and source parse checks; phone pixels require the next build.
            else if(artwork)originX=anchorX+artwork->advance*density/4+3*density;
            // Metadata bounds reject blocked runs before asking for bitmap work; actual ink+halo bounds
            // still own final admission below. Transparent SDF padding is never collision geometry.
            std::array<float,4> rough={originX,baselineY-run->baseline*scale,
                originX+run->advance*scale,baselineY+(run->lineHeight-run->baseline)*scale};
            if(!letters.empty()){rough={anchorX,anchorY,anchorX,anchorY};const float radius=run->lineHeight*scale/2;
                for(const auto& l:letters){rough[0]=std::min(rough[0],l.x-radius);rough[1]=std::min(rough[1],l.y-radius);
                    rough[2]=std::max(rough[2],l.x+radius);rough[3]=std::max(rough[3],l.y+radius);}}
            if(collision.overlaps(rough))continue;
            const float haloPoints=ready.looks?ready.looks->haloWidth[zoom]:0;
            const float edge=std::max(1.f/255.f,.5f-(haloPoints*density/pixelScale)/(2*std::max(1,glyphPadding())));
            for(const auto& glyph:run->glyphs){const auto key=glyphKey(*run,glyph,bucket);
                auto cell=glyphs_.use(key,frame,[&]{return requestGlyph(*run,glyph,bucket);});
                // Memory list item 6: a cell whose CPU pixels were dropped after upload and whose atlas slot was then
                // recycled has nothing to upload; drop it and rasterise the glyph again (same key, same raster path).
                if(cell&&cell->state.load(std::memory_order_acquire)==1&&cell->image.pixels.empty()&&!regions_.count(key)){
                    glyphs_.erase(key);cell=glyphs_.use(key,frame,[&]{return requestGlyph(*run,glyph,bucket);});}
                if(!cell||cell->state.load(std::memory_order_acquire)==0){++stats.pending;pending=true;continue;}
                if(cell->state.load(std::memory_order_acquire)!=1){pending=true;continue;}
                held.push_back(cell);const auto& image=cell->image;
                if(letters.empty())quads.push_back(rect(originX+glyph.x*scale+image.left*pixelScale,
                    baselineY+glyph.y*scale+image.top*pixelScale,image.width*pixelScale,image.height*pixelScale,&image,edge));
                else{const auto upper=std::upper_bound(run->cuts.begin(),run->cuts.end(),glyph.x);
                    const auto i=std::min(letters.size()-1,std::size_t(std::max<std::ptrdiff_t>(0,upper-run->cuts.begin()-1)));
                    const float mid=(run->cuts[i]+run->cuts[i+1])/2;
                    const float left=(glyph.x-mid)*scale+image.left*pixelScale;
                    const float top=(run->baseline-.5f*run->lineHeight+glyph.y)*scale+image.top*pixelScale;
                    float xs[]={left,left+image.width*pixelScale,left+image.width*pixelScale,left};
                    float ys[]={top,top,top+image.height*pixelScale,top+image.height*pixelScale};
                    Quad q{{},{},0,float(image.width),0,float(image.height),&image,edge};
                    for(int j=0;j<4;++j){q.x[j]=letters[i].x+letters[i].tx*xs[j]-letters[i].ty*ys[j];q.y[j]=letters[i].y+letters[i].ty*xs[j]+letters[i].tx*ys[j];}quads.push_back(q);
                }
            }
        }
        if(pending||quads.empty()||stats.quads+quads.size()>4096)continue;
        std::array<float,4> bounds={std::numeric_limits<float>::max(),std::numeric_limits<float>::max(),-std::numeric_limits<float>::max(),-std::numeric_limits<float>::max()};
        for(const auto& q:quads){
            const bool glyph=q.image->key.rfind("glyph:",0)==0;
            const float margin=glyph?std::max(0.f,float(glyphPadding())-(ready.looks?ready.looks->haloWidth[zoom]:0)*density/(scale*32/glyphBucket(scale*32))):0;
            const float u0=std::max(q.u0,margin),u1=std::min(q.u1,float(q.image->width)-margin);
            const float v0=std::max(q.v0,margin),v1=std::min(q.v1,float(q.image->height)-margin);
            if(u1<=u0||v1<=v0)continue;
            for(int j=0;j<4;++j){const float u=((j==1||j==2?u1:u0)-q.u0)/(q.u1-q.u0),v=((j>=2?v1:v0)-q.v0)/(q.v1-q.v0);
                const float x=q.x[0]+u*(q.x[1]-q.x[0])+v*(q.x[3]-q.x[0]),y=q.y[0]+u*(q.y[1]-q.y[0])+v*(q.y[3]-q.y[0]);
                bounds[0]=std::min(bounds[0],x);bounds[1]=std::min(bounds[1],y);bounds[2]=std::max(bounds[2],x);bounds[3]=std::max(bounds[3],y);}}
        if(bounds[0]>bounds[2]||bounds[1]>bounds[3])continue;
        if(!collision.admit(bounds))continue;
        const auto beforeBytes=stats.uploadedBytes;bool uploaded=true;
        for(const auto& q:quads){Region region{};
            if(!upload(cmd,slot,frame,*q.image,region,stats,error)){if(!error.empty())return false;uploaded=false;break;}regions.push_back(region);}
        if(!uploaded)continue;
        // Memory list item 6 (2026-12-14): the atlas now holds every glyph of this label, so the CPU copy of each glyph
        // image is dropped (4.7 MB held in heapprofd r49289087627). Metrics stay; the pixels come back only if the
        // glyph's page is recycled (re-raster above). Artwork words are shared process images and are kept.
        for(const auto& cell:held)if(!cell->image.pixels.empty()&&regions_.count(cell->image.key))std::vector<std::uint8_t>().swap(cell->image.pixels);
        auto found=units_.find(identity);
        if(freeSlots_.size()+(found==units_.end()?0:found->second.quads.size())<quads.size()){if(fading())stats.retry=true;continue;}
        auto [unitIt,created]=units_.try_emplace(identity);auto& unit=unitIt->second;
        if(created){++totals.shows;unit.fade.started=clock.now;unit.fade.advance(0,cameraZoom,totals);
            unit.family=t.family;unit.revision=t.revision;unit.tileAlpha=t.opacity;unit.inheritTile=t.opacity<1;}
        else {unit.fade.target(true,cameraZoom,clock.now,totals);
            if(unit.inheritTile){unit.family=t.family;unit.revision=t.revision;unit.tileAlpha=std::max(unit.tileAlpha,t.opacity);if(unit.tileAlpha>=1)unit.inheritTile=false;}}
        unit.wanted=true;unit.camera=camera;unit.anchorX=anchorX;unit.anchorY=anchorY;unit.images.clear();
        unit.kind=source.isShield?3:t.style->kind==4?2:source.point?1:0;
        while(unit.quads.size()>quads.size()){const auto i=unit.quads.back();quads_[i].used=false;freeSlots_.release(i);unit.quads.pop_back();}
        while(unit.quads.size()<quads.size()){const auto i=freeSlots_.take();quads_[i].used=true;quads_[i].dirty=3;unit.quads.push_back(i);}
        for(std::size_t i=0;i<quads.size();++i){const auto& q=quads[i];const auto& r=regions[i];const auto index=unit.quads[i];auto& dest=quads_[index];
            std::array<Vertex,4> packed{};for(int j=0;j<4;++j)packed[j]=vertex(q.x[j],q.y[j],r.x+(j==1||j==2?q.u1:q.u0),r.y+(j>=2?q.v1:q.v0));
            if(std::memcmp(dest.vertices.data(),packed.data(),sizeof(packed))){dest.vertices=packed;dest.dirty=3;}
            // New/reused slots must update both fenced buffers even when their bytes equal a previous owner.
            if(created)dest.dirty=3;
            dest.batch={index*6,6,r.page,look.fill,look.halo,q.image->channels==4,q.edge};
            unit.images.push_back(q.image->key);++stats.quads;}
        seen.insert(displayIdentity);
        // Purpose: expose the final point->pixel boundary by class through the existing auto-uploader.
        // Invocation: admitted label/new look, bounded by finite style/type/zoom identities. Contract: no
        // density in32px shaping; physical em height = source points*density exactly once. CI compares
        // these actual submitted colours/heights against the iOS reference with explicit tolerances.
        const unsigned labelClass=source.isShield?3:t.style->kind==4?2:source.point?1:0;
        if(run&&appearanceReceipts_.size()<2048&&appearanceReceipts_.insert({labelClass,unsigned(ready.resolvedStyle),unsigned(zoom),source.type}).second)
            diag::log("label look class=%s type=%u style=%d z=%d pt=%.3f density=%.3f px=%.3f fill=%08x halo=%08x haloPt=%.3f font=%d width=%.3f iconPt=%.3f iconPx=%.3f trackingBucket=%d",
                labelClass==3?"shield":labelClass==2?"poi":labelClass==1?"place":"road",source.type,ready.resolvedStyle,zoom,look.height,density,
                scale*32,look.fill,look.halo,ready.looks?ready.looks->haloWidth[zoom]:0,look.font,look.stretch,artwork?artwork->advance/2:0,artwork?artwork->advance*density/2:0,source.isShield?12:std::clamp(int(std::floor(look.height)),7,23));
        auto receipt=std::find_if(receipts_.begin(),receipts_.end(),[&](const auto& r){return r.text==t.style->text;});
        if(receipt==receipts_.end())receipts_.push_back({t.style->text,stats.uploadedBytes-beforeBytes});else receipt->bytes+=stats.uploadedBytes-beforeBytes;
        if(source.isShield)++stats.shields;else if(t.style->kind==4)++stats.pois;else if(source.point)++stats.places;else ++stats.roads;
    }
    for(auto it=units_.begin();it!=units_.end();){auto& unit=it->second;
        if(!unit.wanted){unit.fade.target(false,float(unit.camera.zoom),clock.now,totals);unit.fade.advance(0,cameraZoom,totals);}
        if(unit.fade.state==LabelFade::State::Hidden){for(auto q:unit.quads)quads_[q].used=false;it=units_.erase(it);}else ++it;
    }
    } // Layout is event-driven; alpha-only frames never enter candidate placement.
    stats.roads=stats.places=stats.pois=stats.shields=stats.quads=0;
    for(const auto& [key,unit]:units_){if(unit.kind==3)++stats.shields;else if(unit.kind==2)++stats.pois;else if(unit.kind==1)++stats.places;else ++stats.roads;
        stats.quads+=unit.quads.size();}
    for(unsigned i=0;i<quads_.size();++i){auto& q=quads_[i];if(q.used&&(q.dirty&(1u<<slot))){
        std::memcpy(static_cast<Vertex*>(vertices_[slot].mapped)+4*i,q.vertices.data(),sizeof(q.vertices));q.dirty&=~(1u<<slot);}}
    stats.evictions=glyphs_.finishFrame(frame,[&](const auto& key,const auto&){auto found=regions_.find(key);
        if(found!=regions_.end()){retired_.push_back({found->second,frame});regions_.erase(found);}});
    stats.glyphs=glyphs_.size();
    glyphs_.each([&](const auto&,const auto& cell){if(cell->state.load(std::memory_order_acquire)==1)stats.glyphBytes+=cell->image.pixels.size();});
    const auto rasters=glyphRasterCount();stats.rasters=rasters-lastRasterCount_;lastRasterCount_=rasters;
    if(stats.evictions||stats.rasters)diag::log("glyph frame=%llu size=%zu evictions=%zu rasters=%zu bytes=%zu",static_cast<unsigned long long>(frame),stats.glyphs,stats.evictions,stats.rasters,stats.glyphBytes);
    // Memory list item 4 (2026-12-14): free every atlas page that holds no live or retiring region and that no in-flight
    // frame can sample (last use > 2 frames ago). Pages were previously never freed (phone sat at 16.5 MB of text memory).
    {std::vector<std::size_t> live(pages_.size(),0);
        for(const auto& [key,r]:regions_)++live[r.page];
        for(const auto& r:retired_)++live[r.region.page];
        std::size_t freedPages=0,freedBytes=0;
        for(std::size_t i=0;i<pages_.size();++i){auto& p=pages_[i];
            if(p.image&&!live[i]&&p.last+2<frame){freedBytes+=p.bytes;++freedPages;releasePage(p);}}
        if(freedPages)diag::log("label atlas pages released=%zu MB=%.2f",freedPages,freedBytes/1048576.0);}
    if(retirementPending_&&std::any_of(pages_.begin(),pages_.end(),[&](const auto& p){return p.last<frame;}))stats.retry=true;
    uploadedTotal_+=stats.uploadedBytes;stats.uploadedBytes=uploadedTotal_;
    for(auto& p:pages_)stats.atlasBytes+=p.bytes;stats.gpuBytes=stats.atlasBytes+indices_.bytes;
    for(const auto& b:vertices_)stats.gpuBytes+=b.bytes;for(const auto& s:staging_)for(const auto& b:s)stats.gpuBytes+=b.bytes;
    return true;
}
// Purpose: submit retained quads with one premultiplied alpha per label unit.
// Invocation: after geometry, same frame clock. Contract: no allocation or vertex rewrite; hidden labels
// retain their ground-camera position under pan/pitch/surface rotation. Adjacent equal-material quads share
// one indexed draw, including across units only when all push constants and material state agree exactly.
// No reordering, buffer rewrite or merging across unequal alpha/camera boundaries. Zero combined alpha has no colour/depth
// effect in this depth-disabled pass and submits nothing. Verification: range equivalence/fade/tour image gates.
std::size_t VkLabels::activeCount()const{std::size_t count=0;for(const auto& [key,unit]:units_)if(unit.fade.active())++count;return count;}
bool VkLabels::fading()const{return activeCount()!=0;}
void VkLabels::draw(VkCommandBuffer cmd,unsigned slot,const float rotation[4],Stats& stats){
    stats.drawCalls=stats.submittedQuads=stats.descriptorBinds=stats.pushes=stats.commandsSkipped=0;
    if(units_.empty()||camera_.widthPx<=0||camera_.heightPx<=0)return;
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline_);VkDeviceSize offset=0;
    vkCmdBindVertexBuffers(cmd,0,1,&vertices_[slot].buffer,&offset);vkCmdBindIndexBuffer(cmd,indices_.buffer,0,VK_INDEX_TYPE_UINT16);
    Batch pending{};Push pendingPush{};bool hasPending=false;
    // Owner request 2026-12-14: skip an identical atlas bind / push repeat (the emulator driver mallocs per command;
    // heapprofd r49181857836 label_gpu.cpp:412-413). Bound sets and push values stay valid across these draws: one
    // pipeline and layout for the whole label pass (Vulkan Guide push-constant lifetime). Tracking is per draw() call.
    unsigned boundPage=~0u;Push pushed{};bool havePush=false;
    const auto flush=[&]{if(!hasPending)return;
        if(pending.page!=boundPage){vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,layout_,0,1,&pages_[pending.page].set,0,nullptr);
            boundPage=pending.page;++stats.descriptorBinds;}else ++stats.commandsSkipped;
        if(!havePush||std::memcmp(&pendingPush,&pushed,sizeof pushed)!=0){
            vkCmdPushConstants(cmd,layout_,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof pendingPush,&pendingPush);
            pushed=pendingPush;havePush=true;++stats.pushes;}else ++stats.commandsSkipped;
        vkCmdDrawIndexed(cmd,pending.count,1,pending.first,0,0);++stats.drawCalls;hasPending=false;};
    for(const auto& [key,unit]:units_){const float alpha=unit.fade.alpha*unit.tileAlpha;if(alpha<=0)continue;
        const auto& old=unit.camera;
        const double worldX=old.cx+(unit.anchorX-old.widthPx/2)/old.pixelsPerWorld();
        const double worldY=old.cy+(unit.anchorY-old.heightPx/2)/(old.pixelsPerWorld()*old.groundCos());
        const double anchorX=(worldX-camera_.cx)*camera_.pixelsPerWorld()+camera_.widthPx/2;
        const double anchorY=(worldY-camera_.cy)*camera_.pixelsPerWorld()*camera_.groundCos()+camera_.heightPx/2;
        Push base{};std::copy(rotation,rotation+4,base.rotation);base.sdf[1]=alpha;
        // Only the world anchor moves. Glyph/icon pixel sizes stay fixed, including during hides;
        // viewport normalization compensates dimensions and is never a time-based scale channel.
        base.retained[0]=old.widthPx/camera_.widthPx;base.retained[1]=old.heightPx/camera_.heightPx;
        base.retained[2]=float((anchorX-unit.anchorX)*2/camera_.widthPx+(old.widthPx-camera_.widthPx)/camera_.widthPx);
        base.retained[3]=float((anchorY-unit.anchorY)*2/camera_.heightPx+(old.heightPx-camera_.heightPx)/camera_.heightPx);
        // Same camera has exactly the identity transform. Avoid inverse/forward rounding differences
        // becoming false batching boundaries between stationary names with different world anchors.
        if(old.cx==camera_.cx&&old.cy==camera_.cy&&old.zoom==camera_.zoom&&old.density==camera_.density&&
           old.widthPx==camera_.widthPx&&old.heightPx==camera_.heightPx&&old.oblique==camera_.oblique)
            base.retained[2]=base.retained[3]=0;
        stats.submittedQuads+=unit.quads.size();
        drawLabelRanges(unit.quads,[&](unsigned index)->const Batch&{return quads_[index].batch;},[&](const Batch& b){
            Push push=base;rgba(b.fill,push.fill);rgba(b.halo,push.halo);push.sdf[0]=b.haloEdge;
            if(b.artwork)push.fill[3]=-1;
            if(hasPending&&b.first==pending.first+pending.count&&b.page==pending.page&&
               std::memcmp(&push,&pendingPush,sizeof push)==0)pending.count+=b.count;
            else {flush();pending=b;pendingPush=push;hasPending=true;}
        });
    }
    flush();
}
void VkLabels::presented(){
    if(clock_->now-lastCompletionSample_>=1&&(completedShowMs_>=0||completedHideMs_>=0)){
        lastCompletionSample_=clock_->now;
        if(completedShowMs_>=0)diag::log("label fade completed direction=show elapsedMs=%.1f configuredMs=400",completedShowMs_);
        if(completedHideMs_>=0)diag::log("label fade completed direction=hide elapsedMs=%.1f configuredMs=400",completedHideMs_);
    }
    // Receipt is emitted only after presentation, never merely after a queued animation update.
    for(const auto& [key,unit]:units_)if(unit.fade.alpha*unit.tileAlpha>=.15f&&unit.fade.alpha*unit.tileAlpha<=.85f){
        ++totals_->midLabels;if(clock_->now-lastMidSample_>=1){lastMidSample_=clock_->now;diag::log("fade sample label alpha=%.4f elapsedMs=%.1f configuredMs=400",unit.fade.alpha*unit.tileAlpha,(clock_->now-unit.fade.started)*1000);}break;}
    for(const auto& receipt:receipts_)if(!receipt.text->reported.exchange(true)){
        const auto& text=*receipt.text;
        diag::log("text visible tile=%s labels=%zu words=%zu shaped=%zu rasterised=%zu uploadedBytes=%zu snapshot=first-presentation",
            text.tileId.c_str(),text.labels.size(),text.distinctWords,text.shaped,std::size_t(0),receipt.bytes);
    }
    receipts_.clear();
}

}
