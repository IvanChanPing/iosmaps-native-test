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
struct Push { float rotation[4],fill[4],halo[4],sdf[4]; };
void rgba(std::uint32_t c,float* out){out[0]=float((c>>16)&255)/255;out[1]=float((c>>8)&255)/255;out[2]=float(c&255)/255;out[3]=float(c>>24)/255;}
}
std::uint32_t VkLabels::memoryType(std::uint32_t bits,VkMemoryPropertyFlags flags){
    VkPhysicalDeviceMemoryProperties properties;vkGetPhysicalDeviceMemoryProperties(physical_,&properties);
    for(unsigned i=0;i<properties.memoryTypeCount;++i)if((bits&(1u<<i))&&(properties.memoryTypes[i].propertyFlags&flags)==flags)return i;
    throw std::runtime_error("label GPU memory type");
}
void VkLabels::release(Buffer& b){if(b.buffer)vkDestroyBuffer(device_,b.buffer,nullptr);if(b.memory)vkFreeMemory(device_,b.memory,nullptr);b={};}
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
    return makeBuffer(indices_,indices.size()*2,VK_BUFFER_USAGE_INDEX_BUFFER_BIT,indices.data(),error);
}
bool VkLabels::makePage(int channels,std::string& error){
    Page p;p.channels=channels;
    auto cleanup=[&](){if(p.view)vkDestroyImageView(device_,p.view,nullptr);if(p.image)vkDestroyImage(device_,p.image,nullptr);if(p.memory)vkFreeMemory(device_,p.memory,nullptr);};
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};image.imageType=VK_IMAGE_TYPE_2D;image.format=channels==2?VK_FORMAT_R8G8_UNORM:VK_FORMAT_R8G8B8A8_UNORM;
    image.extent={1024,1024,1};image.mipLevels=image.arrayLayers=1;image.samples=VK_SAMPLE_COUNT_1_BIT;image.tiling=VK_IMAGE_TILING_OPTIMAL;
    image.usage=VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
    if(!ok(vkCreateImage(device_,&image,nullptr,&p.image),"label atlas image",error))return false;
    VkMemoryRequirements req;vkGetImageMemoryRequirements(device_,p.image,&req);VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};alloc.allocationSize=req.size;alloc.memoryTypeIndex=memoryType(req.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if(!ok(vkAllocateMemory(device_,&alloc,nullptr,&p.memory),"label atlas memory",error)||!ok(vkBindImageMemory(device_,p.image,p.memory,0),"label atlas bind",error)){cleanup();return false;}p.bytes=req.size;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};view.image=p.image;view.viewType=VK_IMAGE_VIEW_TYPE_2D;view.format=image.format;view.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    if(!ok(vkCreateImageView(device_,&view,nullptr,&p.view),"label atlas view",error)){cleanup();return false;}
    VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};sets.descriptorPool=pool_;sets.descriptorSetCount=1;sets.pSetLayouts=&descriptors_;
    if(!ok(vkAllocateDescriptorSets(device_,&sets,&p.set),"label atlas set",error)){cleanup();return false;}
    VkDescriptorImageInfo info{sampler_,p.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet=p.set;write.dstBinding=0;write.descriptorCount=1;write.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;write.pImageInfo=&info;
    vkUpdateDescriptorSets(device_,1,&write,0,nullptr);pages_.push_back(p);return true;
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
    for(unsigned i=0;i<pages_.size();++i)if(pages_[i].channels==word.channels){++count;if(selected==pages_.size()&&fits(pages_[i]))selected=i;}
    if(selected==pages_.size()){
        if(count<unsigned(word.channels==2?4:2)){if(!makePage(word.channels,error))return false;selected=unsigned(pages_.size()-1);}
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
// baseline-.5*lineHeight. API29-30 uses bounded canonical32px MeasuredText strips, never an immortal word image.
// Verification: Actions production glyph/coverage/platform fixtures and actual tour screenshots/counters.
bool VkLabels::prepare(VkCommandBuffer cmd,unsigned slot,std::uint64_t frame,const std::vector<Tile>& tiles,float cameraZoom,float density,unsigned width,unsigned height,Stats& stats,std::string& error){
    for(auto& b:staging_[slot])release(b);staging_[slot].clear();release(vertices_[slot]);batches_.clear();receipts_.clear();retirementPending_=false;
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
    if(!width||!height)return true;cameraZoom=std::clamp(cameraZoom,0.f,23.f);
    const int zoom=int(std::floor(cameraZoom));const float zoomFraction=cameraZoom-zoom;
    struct Candidate { const Tile* tile;std::size_t index;unsigned rank; };
    std::vector<Candidate> candidates;
    for(const auto& t:tiles)if(t.style->text)for(std::size_t i=0;i<t.style->labels.size();++i)candidates.push_back({&t,i,t.style->labels[i].rank});
    std::stable_sort(candidates.begin(),candidates.end(),[](auto& a,auto& b){return a.rank<b.rank;});
    LabelCollision collision;collision.reset(12*density,int(width),int(height));std::vector<Vertex> vertices;vertices.reserve(4096*4);
    struct Quad { float x[4],y[4],u0,u1,v0,v1;const Word* image;float edge; };
    auto vertex=[&](float x,float y,float u,float v){
        return Vertex{std::int16_t(std::lround(std::clamp(x/width-.5f,-1.f,1.f)*32767)),std::int16_t(std::lround(std::clamp(y/height-.5f,-1.f,1.f)*32767)),
            std::uint16_t(std::lround(u/1024*65535)),std::uint16_t(std::lround(v/1024*65535))};};
    auto rect=[](float x,float y,float w,float h,const Word* image,float edge){return Quad{{x,x+w,x+w,x},{y,y,y+h,y+h},0,float(image->width),0,float(image->height),image,edge};};
    std::set<std::string> seen;
    for(const auto& candidate:candidates){const auto& t=*candidate.tile;const auto& source=t.style->labels[candidate.index];const auto& ready=t.style->text->labels[candidate.index];
        if(float(zoom)<std::max(float(source.minZoom),ready.minZoom)||float(zoom)>=ready.endZoom||source.path.start+std::uint64_t(source.path.count)>t.style->labelPoints.size()||!source.path.count)continue;
        std::vector<std::array<float,2>> path;path.reserve(source.path.count);
        for(unsigned j=0;j<source.path.count;++j){const auto p=t.style->labelPoints[source.path.start+j];
            path.push_back({((p.x/32767.f*t.quant[0]+t.quant[2])*t.transform[0]+t.transform[2]+1)*width/2,
                            ((p.y/32767.f*t.quant[1]+t.quant[3])*t.transform[1]+t.transform[3]+1)*height/2});}
        TextLook look;std::shared_ptr<const Word> run;
        if(ready.looks){look=(*ready.looks)[zoom];look.height+=((*ready.looks)[std::min(23,zoom+1)].height-look.height)*zoomFraction;
            if(look.height>0&&(look.fill>>24))for(const auto& v:ready.variants)if(v.font==look.font&&v.stretch==look.stretch){run=v.word;break;}}
        const Word* artwork=ready.artwork.get();if(!run&&!artwork)continue;
        float anchorX=path[0][0],anchorY=path[0][1];
        if(source.isShield){float total=0;for(std::size_t i=1;i<path.size();++i)total+=std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);
            float target=total/2;for(std::size_t i=1;i<path.size();++i){const float length=std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);if(length>0&&target<=length){anchorX=path[i-1][0]+(path[i][0]-path[i-1][0])*target/length;anchorY=path[i-1][1]+(path[i][1]-path[i-1][1])*target/length;break;}target-=length;}}
        float scale=look.height*density/32;
        if(source.isShield&&artwork&&run)scale=std::min(scale,std::min(
            std::max(1.f,artwork->width*density/2-4*density)/run->advance,
            std::max(1.f,artwork->height*density/2-2*density)/run->lineHeight));
        std::vector<Letter> letters;
        if(run&&!source.point&&!source.isShield){
            if(!roadLetters(path,run->cuts,scale,letters))continue;
            anchorX=letters[letters.size()/2].x;anchorY=letters[letters.size()/2].y;
        }
        if(anchorX<t.clip[0]||anchorY<t.clip[1]||anchorX>=t.clip[2]||anchorY>=t.clip[3])continue;
        const std::string identity=std::to_string(source.point)+":"+std::to_string(source.isShield)+":"+source.text+":"+std::to_string(source.type)+":"+std::to_string(source.shield);
        if(seen.count(identity))continue;
        std::vector<Quad> quads;std::vector<std::shared_ptr<GlyphCell>> held;bool pending=false;
        if(artwork){const float s=density/2;quads.push_back(rect(anchorX-artwork->width*s/2,anchorY-artwork->height*s/2,artwork->width*s,artwork->height*s,artwork,.5f));}
        if(run){const int bucket=run->legacy?32:glyphBucket(scale*32);const float pixelScale=scale*32/bucket;
            float originX=anchorX-run->advance*scale/2;
            float baselineY=anchorY+(run->baseline-run->lineHeight*.5f)*scale;
            if(source.isShield){originX+=ready.captionOffset[0]*density;
                if(ready.captionOffset[1]>0&&artwork){const float half=artwork->height*density/4;
                    baselineY=anchorY+std::clamp(ready.captionOffset[1]*density-half,-half+run->baseline*scale,half-(run->lineHeight-run->baseline)*scale);}}
            else if(artwork)originX=anchorX+artwork->width*density/4+3*density;
            // Metadata bounds reject blocked runs before asking for bitmap work; actual ink+halo bounds
            // still own final admission below. Transparent SDF padding is never collision geometry.
            std::array<float,4> rough={originX,baselineY-run->baseline*scale,
                originX+run->advance*scale,baselineY+(run->lineHeight-run->baseline)*scale};
            if(!letters.empty()){rough={anchorX,anchorY,anchorX,anchorY};const float radius=run->lineHeight*scale/2;
                for(const auto& l:letters){rough[0]=std::min(rough[0],l.x-radius);rough[1]=std::min(rough[1],l.y-radius);
                    rough[2]=std::max(rough[2],l.x+radius);rough[3]=std::max(rough[3],l.y+radius);}}
            if(collision.overlaps(rough))continue;
            const float edge=std::max(1.f/255.f,.5f-(1.5f*bucket/32)/(2*std::max(1,glyphPadding())));
            for(const auto& glyph:run->glyphs){const auto key=glyphKey(*run,glyph,bucket);
                auto cell=glyphs_.use(key,frame,[&]{return requestGlyph(run,glyph,bucket);});
                if(!cell||cell->state.load(std::memory_order_acquire)==0){++stats.pending;pending=true;continue;}
                if(cell->state.load(std::memory_order_acquire)!=1){pending=true;continue;}
                held.push_back(cell);const auto& image=cell->image;
                if(letters.empty())quads.push_back(rect(originX+glyph.x*scale+image.left*pixelScale,
                    baselineY+glyph.y*scale+image.top*pixelScale,image.width*pixelScale,image.height*pixelScale,&image,edge));
                else if(run->legacy){const float pad=-image.left;
                    for(std::size_t i=0;i<letters.size();++i){const float start=i?pad+run->cuts[i]:0,end=i+1<letters.size()?pad+run->cuts[i+1]:float(image.width);
                        const float mid=pad+(run->cuts[i]+run->cuts[i+1])/2;
                        const float top=(run->baseline-.5f*run->lineHeight+image.top)*scale;
                        float xs[]={(start-mid)*scale,(end-mid)*scale,(end-mid)*scale,(start-mid)*scale};
                        float ys[]={top,top,top+image.height*scale,top+image.height*scale};
                        Quad q{{},{},start,end,0,float(image.height),&image,edge};
                        for(int j=0;j<4;++j){q.x[j]=letters[i].x+letters[i].tx*xs[j]-letters[i].ty*ys[j];q.y[j]=letters[i].y+letters[i].ty*xs[j]+letters[i].tx*ys[j];}quads.push_back(q);
                    }
                }else{const auto upper=std::upper_bound(run->cuts.begin(),run->cuts.end(),glyph.x);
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
            const bool glyph=q.image->key.rfind("glyph:",0)==0||q.image->key.rfind("compat:",0)==0;
            const float margin=glyph?std::max(0.f,float(glyphPadding())-1.5f*(run&&run->legacy?32:glyphBucket(scale*32))/32):0;
            const float u0=std::max(q.u0,margin),u1=std::min(q.u1,float(q.image->width)-margin);
            const float v0=std::max(q.v0,margin),v1=std::min(q.v1,float(q.image->height)-margin);
            if(u1<=u0||v1<=v0)continue;
            for(int j=0;j<4;++j){const float u=((j==1||j==2?u1:u0)-q.u0)/(q.u1-q.u0),v=((j>=2?v1:v0)-q.v0)/(q.v1-q.v0);
                const float x=q.x[0]+u*(q.x[1]-q.x[0])+v*(q.x[3]-q.x[0]),y=q.y[0]+u*(q.y[1]-q.y[0])+v*(q.y[3]-q.y[0]);
                bounds[0]=std::min(bounds[0],x);bounds[1]=std::min(bounds[1],y);bounds[2]=std::max(bounds[2],x);bounds[3]=std::max(bounds[3],y);}}
        if(bounds[0]>bounds[2]||bounds[1]>bounds[3])continue;
        if(!collision.admit(bounds))continue;
        const auto beforeBytes=stats.uploadedBytes;std::vector<Region> regions;bool uploaded=true;
        for(const auto& q:quads){Region region{};
            if(!upload(cmd,slot,frame,*q.image,region,stats,error)){if(!error.empty())return false;uploaded=false;break;}regions.push_back(region);}
        if(!uploaded)continue;
        for(std::size_t i=0;i<quads.size();++i){const auto& q=quads[i];const auto& r=regions[i];const auto first=unsigned(stats.quads*6);
            for(int j=0;j<4;++j)vertices.push_back(vertex(q.x[j],q.y[j],r.x+(j==1||j==2?q.u1:q.u0),r.y+(j>=2?q.v1:q.v0)));
            ++stats.quads;batches_.push_back({first,6,r.page,look.fill,look.halo,q.image->channels==4,q.edge});}
        seen.insert(identity);
        auto receipt=std::find_if(receipts_.begin(),receipts_.end(),[&](const auto& r){return r.text==t.style->text;});
        if(receipt==receipts_.end())receipts_.push_back({t.style->text,stats.uploadedBytes-beforeBytes});else receipt->bytes+=stats.uploadedBytes-beforeBytes;
        if(source.isShield)++stats.shields;else if(t.style->kind==4)++stats.pois;else if(source.point)++stats.places;else ++stats.roads;
    }
    stats.evictions=glyphs_.finishFrame(frame,[&](const auto& key,const auto&){auto found=regions_.find(key);
        if(found!=regions_.end()){retired_.push_back({found->second,frame});regions_.erase(found);}});
    stats.glyphs=glyphs_.size();
    glyphs_.each([&](const auto&,const auto& cell){if(cell->state.load(std::memory_order_acquire)==1)stats.glyphBytes+=cell->image.pixels.size();});
    const auto rasters=glyphRasterCount();stats.rasters=rasters-lastRasterCount_;lastRasterCount_=rasters;
    if(stats.evictions||stats.rasters)diag::log("glyph frame=%llu size=%zu evictions=%zu rasters=%zu bytes=%zu",static_cast<unsigned long long>(frame),stats.glyphs,stats.evictions,stats.rasters,stats.glyphBytes);
    if(retirementPending_&&std::any_of(pages_.begin(),pages_.end(),[&](const auto& p){return p.last<frame;}))stats.retry=true;
    uploadedTotal_+=stats.uploadedBytes;stats.uploadedBytes=uploadedTotal_;
    for(auto& p:pages_)stats.atlasBytes+=p.bytes;stats.gpuBytes=stats.atlasBytes+indices_.bytes;
    if(!vertices.empty()&&!makeBuffer(vertices_[slot],vertices.size()*sizeof(Vertex),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,vertices.data(),error))return false;
    for(const auto& b:vertices_)stats.gpuBytes+=b.bytes;for(const auto& s:staging_)for(const auto& b:s)stats.gpuBytes+=b.bytes;
    return true;
}
void VkLabels::draw(VkCommandBuffer cmd,unsigned slot,const float rotation[4]){
    if(batches_.empty())return;
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline_);VkDeviceSize offset=0;
    vkCmdBindVertexBuffers(cmd,0,1,&vertices_[slot].buffer,&offset);vkCmdBindIndexBuffer(cmd,indices_.buffer,0,VK_INDEX_TYPE_UINT16);
    for(const auto& b:batches_){Push push{};std::copy(rotation,rotation+4,push.rotation);rgba(b.fill,push.fill);rgba(b.halo,push.halo);push.sdf[0]=b.haloEdge;if(b.artwork)push.fill[3]=-1;
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,layout_,0,1,&pages_[b.page].set,0,nullptr);
        vkCmdPushConstants(cmd,layout_,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof push,&push);vkCmdDrawIndexed(cmd,b.count,1,b.first,0,0);}
}
void VkLabels::presented(){
    for(const auto& receipt:receipts_)if(!receipt.text->reported.exchange(true)){
        const auto& text=*receipt.text;
        diag::log("text visible tile=%s labels=%zu words=%zu shaped=%zu rasterised=%zu uploadedBytes=%zu snapshot=first-presentation",
            text.tileId.c_str(),text.labels.size(),text.distinctWords,text.shaped,std::size_t(0),receipt.bytes);
    }
    receipts_.clear();
}

}
