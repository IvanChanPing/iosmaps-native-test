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
struct Push { float rotation[4],fill[4],halo[4]; };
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
// Purpose: first-use uploads of immutable process words; never platform calls on the renderer.
// Invocation: collision-admitted content. Contract: bounded frame transfer budget; shelf eviction only after both
// frame slots retire, retained CPU bytes permit reupload without reshaping/rasterising. No expanding text fallback.
bool VkLabels::upload(VkCommandBuffer cmd,unsigned slot,std::uint64_t frame,const Word& word,Region& region,Stats& stats,std::string& error){
    auto found=regions_.find(word.key);if(found!=regions_.end()){region=found->second;pages_[region.page].last=frame;return true;}
    if(stats.uploadedBytes+word.pixels.size()>1024*1024){stats.retry=true;++stats.pending;return false;}
    unsigned selected=unsigned(pages_.size());int x=0,y=0;
    auto fits=[&](Page& p){x=p.x;y=p.y;if(x+word.width+1>1024){x=1;y+=p.row;}return y+word.height+1<=1024;};
    unsigned count=0;
    for(unsigned i=0;i<pages_.size();++i)if(pages_[i].channels==word.channels){++count;if(selected==pages_.size()&&fits(pages_[i]))selected=i;}
    if(selected==pages_.size()){
        if(count<unsigned(word.channels==2?4:2)){if(!makePage(word.channels,error))return false;selected=unsigned(pages_.size()-1);}
        else {for(unsigned i=0;i<pages_.size();++i)if(pages_[i].channels==word.channels&&pages_[i].last+2<frame){selected=i;break;}
            if(selected==pages_.size()){retirementPending_=true;++stats.pending;return false;}
            auto& p=pages_[selected];p.x=p.y=1;p.row=0;p.clear=true;
            for(auto i=regions_.begin();i!=regions_.end();)if(i->second.page==selected)i=regions_.erase(i);else ++i;
        }
    }
    auto& p=pages_[selected];if(!fits(p)){error="word exceeds atlas page";return false;}
    if(x!=p.x){p.row=0;}p.x=x+word.width+1;p.y=y;p.row=std::max(p.row,word.height+1);p.last=frame;
    Buffer staging;if(!makeBuffer(staging,word.pixels.size(),VK_BUFFER_USAGE_TRANSFER_SRC_BIT,word.pixels.data(),error))return false;
    staging_[slot].push_back(staging);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.srcAccessMask=p.initialized?VK_ACCESS_SHADER_READ_BIT:0;barrier.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout=p.initialized?VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:VK_IMAGE_LAYOUT_UNDEFINED;barrier.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.image=p.image;barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    vkCmdPipelineBarrier(cmd,p.initialized?VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    if(p.clear){VkClearColorValue clear{};vkCmdClearColorImage(cmd,p.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&clear,1,&barrier.subresourceRange);
        VkMemoryBarrier order{VK_STRUCTURE_TYPE_MEMORY_BARRIER};order.srcAccessMask=order.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&order,0,nullptr,0,nullptr);p.clear=false;}
    VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageOffset={x,y,0};copy.imageExtent={unsigned(word.width),unsigned(word.height),1};
    vkCmdCopyBufferToImage(cmd,staging.buffer,p.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
    barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;barrier.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;barrier.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&barrier);p.initialized=true;
    region={selected,x,y,word.width,word.height};regions_.emplace(word.key,region);stats.uploadedBytes+=word.pixels.size();return true;
}
bool VkLabels::prepare(VkCommandBuffer cmd,unsigned slot,std::uint64_t frame,const std::vector<Tile>& tiles,int zoom,float density,unsigned width,unsigned height,Stats& stats,std::string& error){
    for(auto& b:staging_[slot])release(b);staging_[slot].clear();release(vertices_[slot]);batches_.clear();receipts_.clear();retirementPending_=false;
    if(!width||!height)return true;zoom=std::clamp(zoom,0,23);
    struct Candidate { const Tile* tile;std::size_t index;unsigned rank; };
    std::vector<Candidate> candidates;
    for(const auto& t:tiles)if(t.style->text)for(std::size_t i=0;i<t.style->labels.size();++i)candidates.push_back({&t,i,t.style->labels[i].rank});
    std::stable_sort(candidates.begin(),candidates.end(),[](auto& a,auto& b){return a.rank<b.rank;});
    LabelCollision collision;collision.reset(12*density,int(width),int(height));std::vector<Vertex> vertices;vertices.reserve(4096*4);
    struct Quad { float x[4],y[4],u0,u1,v0,v1; };
    auto vertex=[&](float x,float y,float u,float v){
        return Vertex{std::int16_t(std::lround(std::clamp(x/width-.5f,-1.f,1.f)*32767)),std::int16_t(std::lround(std::clamp(y/height-.5f,-1.f,1.f)*32767)),
            std::uint16_t(std::lround(u/1024*65535)),std::uint16_t(std::lround(v/1024*65535))};};
    std::set<std::string> seen;
    for(const auto& candidate:candidates){const auto& t=*candidate.tile;const auto& source=t.style->labels[candidate.index];const auto& ready=t.style->text->labels[candidate.index];
        if(float(zoom)<std::max(float(source.minZoom),ready.minZoom)||float(zoom)>=ready.endZoom||source.path.start+std::uint64_t(source.path.count)>t.style->labelPoints.size()||!source.path.count)continue;
        std::vector<std::array<float,2>> path;path.reserve(source.path.count);
        for(unsigned j=0;j<source.path.count;++j){const auto p=t.style->labelPoints[source.path.start+j];
            path.push_back({((p.x/32767.f*t.quant[0]+t.quant[2])*t.transform[0]+t.transform[2]+1)*width/2,
                            ((p.y/32767.f*t.quant[1]+t.quant[3])*t.transform[1]+t.transform[3]+1)*height/2});}
        TextLook look;const Word* word=nullptr;
        if(ready.looks){look=(*ready.looks)[zoom];if(look.height>0&&(look.fill>>24))for(const auto& variant:ready.variants)if(variant.font==look.font&&variant.stretch==look.stretch){word=variant.word.get();break;}}
        const Word* artwork=ready.artwork.get();if(!word&&!artwork)continue;
        std::vector<Quad> textQuads;float anchorX=path[0][0],anchorY=path[0][1];
        if(source.isShield){float total=0;for(std::size_t i=1;i<path.size();++i)total+=std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);
            float target=total/2;for(std::size_t i=1;i<path.size();++i){const float length=std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);if(length>0&&target<=length){anchorX=path[i-1][0]+(path[i][0]-path[i-1][0])*target/length;anchorY=path[i-1][1]+(path[i][1]-path[i-1][1])*target/length;break;}target-=length;}}
        float scale=look.height*density/32;
        if(source.isShield&&artwork&&word)scale=std::min(scale,std::min(
            std::max(1.f,artwork->width*density/2-4*density)/word->advance,
            std::max(1.f,artwork->height*density/2-2*density)/word->height));
        auto rect=[&](float x,float y,float w,float h,float u0,float u1,float v0,float v1){return Quad{{x,x+w,x+w,x},{y,y,y+h,y+h},u0,u1,v0,v1};};
        if(word){if(source.point||source.isShield){float x=anchorX+word->left*scale;float y=anchorY-word->height*scale/2;
                if(source.isShield){x+=ready.captionOffset[0]*density;
                    if(ready.captionOffset[1]>0&&artwork){const float baseline=std::clamp(
                        ready.captionOffset[1]*density-artwork->height*density/4,
                        -artwork->height*density/4-word->top*scale,
                        artwork->height*density/4-(word->top+word->height)*scale);
                        y=anchorY+baseline+word->top*scale;}}
                else if(artwork)x=anchorX+artwork->width*density/4+3*density;
                textQuads.push_back(rect(x,y,word->width*scale,word->height*scale,0,float(word->width),0,float(word->height)));}
            else {std::vector<Letter> letters;if(!roadLetters(path,word->cuts,scale,letters))continue;
                anchorX=letters[letters.size()/2].x;anchorY=letters[letters.size()/2].y;
                const float pad=-word->left-word->advance/2;
                for(std::size_t i=0;i<letters.size();++i){const float start=i?pad+word->cuts[i]:0;const float end=i+1<letters.size()?pad+word->cuts[i+1]:float(word->width);
                    const float mid=pad+(word->cuts[i]+word->cuts[i+1])/2;float xs[]={(start-mid)*scale,(end-mid)*scale,(end-mid)*scale,(start-mid)*scale};
                    const float top=word->top*scale,bottom=(word->top+word->height)*scale;float ys[]={top,top,bottom,bottom};Quad q{};q.u0=start;q.u1=end;q.v1=float(word->height);
                    for(int j=0;j<4;++j){q.x[j]=letters[i].x+letters[i].tx*xs[j]-letters[i].ty*ys[j];q.y[j]=letters[i].y+letters[i].ty*xs[j]+letters[i].tx*ys[j];}textQuads.push_back(q);}}}
        std::vector<Quad> iconQuads;
        if(artwork){const float s=density/2;iconQuads.push_back(rect(anchorX-artwork->width*s/2,anchorY-artwork->height*s/2,artwork->width*s,artwork->height*s,0,float(artwork->width),0,float(artwork->height)));}
        if(stats.quads+textQuads.size()+iconQuads.size()>4096)continue;
        std::array<float,4> bounds={std::numeric_limits<float>::max(),std::numeric_limits<float>::max(),-std::numeric_limits<float>::max(),-std::numeric_limits<float>::max()};
        for(const auto* group:{&textQuads,&iconQuads})for(const auto& q:*group)for(int j=0;j<4;++j){bounds[0]=std::min(bounds[0],q.x[j]);bounds[1]=std::min(bounds[1],q.y[j]);bounds[2]=std::max(bounds[2],q.x[j]);bounds[3]=std::max(bounds[3],q.y[j]);}
        // Anchor ownership follows the fallback square; partial text at screen edges remains drawable.
        if(anchorX<t.clip[0]||anchorY<t.clip[1]||anchorX>=t.clip[2]||anchorY>=t.clip[3])continue;
        const std::string identity=std::to_string(source.point)+":"+std::to_string(source.isShield)+":"+source.text+":"+std::to_string(source.type)+":"+std::to_string(source.shield);
        if(seen.count(identity)||!collision.admit(bounds))continue;
        Region textRegion{},artRegion{};const auto beforeBytes=stats.uploadedBytes;
        if(word&&!upload(cmd,slot,frame,*word,textRegion,stats,error)){if(!error.empty())return false;continue;}
        if(artwork&&!upload(cmd,slot,frame,*artwork,artRegion,stats,error)){if(!error.empty())return false;continue;}
        auto append=[&](const std::vector<Quad>& quads,const Region& region,bool art){if(quads.empty())return;const auto first=unsigned(stats.quads*6);
            for(const auto& q:quads){for(int j=0;j<4;++j)vertices.push_back(vertex(q.x[j],q.y[j],region.x+(j==1||j==2?q.u1:q.u0),region.y+(j>=2?q.v1:q.v0)));++stats.quads;}
            batches_.push_back({first,unsigned(quads.size()*6),region.page,look.fill,look.halo,art});};
        append(iconQuads,artRegion,true);append(textQuads,textRegion,false);seen.insert(identity);
        auto receipt=std::find_if(receipts_.begin(),receipts_.end(),[&](const auto& r){return r.text==t.style->text;});
        if(receipt==receipts_.end())receipts_.push_back({t.style->text,stats.uploadedBytes-beforeBytes});
        else receipt->bytes+=stats.uploadedBytes-beforeBytes;
        if(source.isShield)++stats.shields;else if(t.style->kind==4)++stats.pois;else if(source.point)++stats.places;else ++stats.roads;
    }
    // Retire-only retries stop once every page is used by this frame: a saturated view waits for real camera/content
    // changes instead of busy-looping while still. Transfer-budget work still requests its next bounded frame.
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
    for(const auto& b:batches_){Push push{};std::copy(rotation,rotation+4,push.rotation);rgba(b.fill,push.fill);rgba(b.halo,push.halo);if(b.artwork)push.fill[3]=-1;
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,layout_,0,1,&pages_[b.page].set,0,nullptr);
        vkCmdPushConstants(cmd,layout_,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof push,&push);vkCmdDrawIndexed(cmd,b.count,1,b.first,0,0);}
}
void VkLabels::presented(){
    for(const auto& receipt:receipts_)if(!receipt.text->reported.exchange(true)){
        const auto& text=*receipt.text;
        diag::log("text visible tile=%s labels=%zu words=%zu shaped=%zu rasterised=%zu uploadedBytes=%zu snapshot=first-presentation",
            text.tileId.c_str(),text.labels.size(),text.distinctWords,text.shaped,text.shaped,receipt.bytes);
    }
    receipts_.clear();
}

}
