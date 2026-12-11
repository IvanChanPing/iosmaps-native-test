#include "vk_labels.hpp"
#include "label_layout.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <tuple>

namespace iosmaps::core {
namespace {
constexpr unsigned side=1024,quads=4096;
const std::uint32_t vertexCode[] =
#include "label.vert.inc"
;
const std::uint32_t fragmentCode[] =
#include "label.frag.inc"
;
struct Push { float rotation[4],fill[4],halo[4]; };
static_assert(sizeof(Push)==48,"text push ABI");
bool ok(VkResult r,std::string& error) { if(r==VK_SUCCESS)return true;error="text Vulkan result="+std::to_string(r);return false; }
void rgba(std::uint32_t c,float out[4]) {out[0]=((c>>16)&255)/255.f;out[1]=((c>>8)&255)/255.f;out[2]=(c&255)/255.f;out[3]=(c>>24)/255.f;}
}
std::uint32_t VkLabels::memoryType(std::uint32_t bits,VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties p;vkGetPhysicalDeviceMemoryProperties(physical_,&p);
    for(unsigned i=0;i<p.memoryTypeCount;++i)if((bits&(1u<<i))&&(p.memoryTypes[i].propertyFlags&flags)==flags)return i;
    return UINT32_MAX;
}
void VkLabels::release(Buffer& b) {if(b.buffer)vkDestroyBuffer(device_,b.buffer,nullptr);if(b.memory)vkFreeMemory(device_,b.memory,nullptr);b={};}
VkLabels::~VkLabels() {
    // Invocation: VkRenderer destructor AFTER device idle. No resource is freed while a submitted frame can read it.
    for(auto& list:staging_)for(auto& b:list)release(b);
    for(auto& b:vertices_)release(b);release(indices_);
    if(pipeline_)vkDestroyPipeline(device_,pipeline_,nullptr);if(layout_)vkDestroyPipelineLayout(device_,layout_,nullptr);
    if(pool_)vkDestroyDescriptorPool(device_,pool_,nullptr);
    for(auto& p:pages_){if(p.view)vkDestroyImageView(device_,p.view,nullptr);if(p.image)vkDestroyImage(device_,p.image,nullptr);if(p.memory)vkFreeMemory(device_,p.memory,nullptr);}
    if(sampler_)vkDestroySampler(device_,sampler_,nullptr);if(descriptors_)vkDestroyDescriptorSetLayout(device_,descriptors_,nullptr);
}
// Purpose: reuse the existing renderer's coherent host-buffer contract for shared indices, frame vertices and transfers.
// Invocation: init/upload; caller retains partial handles on failure until renderer destruction. Verification: Actions.
bool VkLabels::buffer(Buffer& out,VkDeviceSize size,VkBufferUsageFlags usage,const void* bytes,std::string& error) {
    VkBufferCreateInfo b{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};b.size=size;b.usage=usage;b.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
    if(!ok(vkCreateBuffer(device_,&b,nullptr,&out.buffer),error))return false;
    VkMemoryRequirements req;vkGetBufferMemoryRequirements(device_,out.buffer,&req);
    out.bytes=req.size;
    auto type=memoryType(req.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if(type==UINT32_MAX){error="text coherent memory unavailable";return false;}
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};a.allocationSize=req.size;a.memoryTypeIndex=type;
    if(!ok(vkAllocateMemory(device_,&a,nullptr,&out.memory),error)||!ok(vkBindBufferMemory(device_,out.buffer,out.memory,0),error))return false;
    if(bytes){void* p=nullptr;if(!ok(vkMapMemory(device_,out.memory,0,size,0,&p),error))return false;std::memcpy(p,bytes,size);vkUnmapMemory(device_,out.memory);}
    return true;
}
bool VkLabels::init(std::string& error) {
    static_assert(sizeof(Vertex)==8,"text vertices use two-byte positions/UVs");
    VkDescriptorSetLayoutBinding bind{0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr};
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};dl.bindingCount=1;dl.pBindings=&bind;
    if(!ok(vkCreateDescriptorSetLayout(device_,&dl,nullptr,&descriptors_),error))return false;
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,4};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};dp.maxSets=4;dp.poolSizeCount=1;dp.pPoolSizes=&ps;
    if(!ok(vkCreateDescriptorPool(device_,&dp,nullptr,&pool_),error))return false;
    VkSamplerCreateInfo s{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};s.magFilter=s.minFilter=VK_FILTER_LINEAR;
    s.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST;s.addressModeU=s.addressModeV=s.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if(!ok(vkCreateSampler(device_,&s,nullptr,&sampler_),error))return false;
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(Push)};
    VkPipelineLayoutCreateInfo l{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};l.setLayoutCount=1;l.pSetLayouts=&descriptors_;l.pushConstantRangeCount=1;l.pPushConstantRanges=&range;
    if(!ok(vkCreatePipelineLayout(device_,&l,nullptr,&layout_),error))return false;
    struct Modules {VkDevice device;VkShaderModule m[2]{};~Modules(){for(auto s:m)if(s)vkDestroyShaderModule(device,s,nullptr);}} modules{device_};
    const std::uint32_t* code[]={vertexCode,fragmentCode};const std::size_t sizes[]={sizeof vertexCode,sizeof fragmentCode};
    VkPipelineShaderStageCreateInfo stages[2]{};
    for(unsigned i=0;i<2;++i){VkShaderModuleCreateInfo c{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};c.pCode=code[i];c.codeSize=sizes[i];
        if(!ok(vkCreateShaderModule(device_,&c,nullptr,&modules.m[i]),error))return false;
        stages[i].sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;stages[i].stage=i?VK_SHADER_STAGE_FRAGMENT_BIT:VK_SHADER_STAGE_VERTEX_BIT;stages[i].module=modules.m[i];stages[i].pName="main";}
    VkVertexInputBindingDescription binding{0,sizeof(Vertex),VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[]={{0,0,VK_FORMAT_R16G16_SNORM,0},{1,0,VK_FORMAT_R16G16_UNORM,4}};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};vi.vertexBindingDescriptionCount=1;vi.pVertexBindingDescriptions=&binding;vi.vertexAttributeDescriptionCount=2;vi.pVertexAttributeDescriptions=attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};ia.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};vp.viewportCount=vp.scissorCount=1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};rs.polygonMode=VK_POLYGON_MODE_FILL;rs.cullMode=VK_CULL_MODE_NONE;rs.frontFace=VK_FRONT_FACE_COUNTER_CLOCKWISE;rs.lineWidth=1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};ms.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState blend{};blend.colorWriteMask=15;blend.blendEnable=VK_TRUE;blend.srcColorBlendFactor=blend.srcAlphaBlendFactor=VK_BLEND_FACTOR_ONE;
    blend.dstColorBlendFactor=blend.dstAlphaBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;blend.colorBlendOp=blend.alphaBlendOp=VK_BLEND_OP_ADD;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};cb.attachmentCount=1;cb.pAttachments=&blend;
    VkDynamicState dynamic[]={VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR};VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};dy.dynamicStateCount=2;dy.pDynamicStates=dynamic;
    VkGraphicsPipelineCreateInfo p{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};p.stageCount=2;p.pStages=stages;p.pVertexInputState=&vi;p.pInputAssemblyState=&ia;p.pViewportState=&vp;
    p.pRasterizationState=&rs;p.pMultisampleState=&ms;p.pDepthStencilState=&ds;p.pColorBlendState=&cb;p.pDynamicState=&dy;p.layout=layout_;p.renderPass=pass_;
    if(!ok(vkCreateGraphicsPipelines(device_,VK_NULL_HANDLE,1,&p,nullptr,&pipeline_),error))return false;
    std::vector<std::uint16_t> indices;indices.reserve(quads*6);
    for(unsigned i=0;i<quads;++i)for(unsigned j:{0u,1u,2u,0u,2u,3u})indices.push_back(static_cast<std::uint16_t>(i*4+j));
    if(!buffer(indices_,indices.size()*2,VK_BUFFER_USAGE_INDEX_BUFFER_BIT,indices.data(),error))return false;
    for(auto& v:vertices_)if(!buffer(v,quads*4*sizeof(Vertex),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,nullptr,error))return false;
    return true;
}
// Purpose: allocate one bounded shared word-atlas page; descriptors stay stable when its cells are reclaimed.
// Invocation: first visible ready word or capacity expansion, render thread only. Verification: Actions/Vulkan validation.
bool VkLabels::page(std::string& error) {
    pages_.emplace_back();auto& p=pages_.back();
    VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};i.imageType=VK_IMAGE_TYPE_2D;i.format=VK_FORMAT_R8G8B8A8_UNORM;i.extent={side,side,1};i.mipLevels=i.arrayLayers=1;i.samples=VK_SAMPLE_COUNT_1_BIT;
    i.tiling=VK_IMAGE_TILING_OPTIMAL;i.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;i.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
    if(!ok(vkCreateImage(device_,&i,nullptr,&p.image),error))return false;
    VkMemoryRequirements req;vkGetImageMemoryRequirements(device_,p.image,&req);auto type=memoryType(req.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    p.bytes=req.size;
    if(type==UINT32_MAX){error="text image memory unavailable";return false;}
    VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};a.allocationSize=req.size;a.memoryTypeIndex=type;
    if(!ok(vkAllocateMemory(device_,&a,nullptr,&p.memory),error)||!ok(vkBindImageMemory(device_,p.image,p.memory,0),error))return false;
    VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};v.image=p.image;v.viewType=VK_IMAGE_VIEW_TYPE_2D;v.format=i.format;v.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    if(!ok(vkCreateImageView(device_,&v,nullptr,&p.view),error))return false;
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};alloc.descriptorPool=pool_;alloc.descriptorSetCount=1;alloc.pSetLayouts=&descriptors_;
    if(!ok(vkAllocateDescriptorSets(device_,&alloc,&p.set),error))return false;
    VkDescriptorImageInfo image{sampler_,p.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet=p.set;write.dstBinding=0;write.descriptorCount=1;write.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;write.pImageInfo=&image;vkUpdateDescriptorSets(device_,1,&write,0,nullptr);
    return true;
}
bool VkLabels::upload(VkCommandBuffer cmd,unsigned slot,std::uint64_t frame,const std::shared_ptr<Word>& word,Region& result,std::string& error) {
    auto found=words_.find(word->key);if(found!=words_.end()){result=found->second;pages_[result.page].last=frame;return true;}
    if(staging_[slot].size()>=8){retry_=true;return false;} // bound first-use transfer work; another demanded frame drains it
    auto fits=[&](Page& p,int& x,int& y){x=p.x;y=p.y;if(x+word->width+1>static_cast<int>(side)){x=1;y+=p.row+2;}return y+word->height+1<=static_cast<int>(side);};
    unsigned selected=0;int x=0,y=0;
    for(;selected<pages_.size();++selected)if(fits(pages_[selected],x,y))break;
    if(selected==pages_.size()) {
        if(pages_.size()<4){if(!page(error))return false;selected=static_cast<unsigned>(pages_.size()-1);fits(pages_[selected],x,y);}
        else {
            auto candidate=pages_.end();for(auto p=pages_.begin();p!=pages_.end();++p)if(p->last+2<frame&&(candidate==pages_.end()||p->last<candidate->last))candidate=p;
            if(candidate==pages_.end()){
                for(const auto& p:pages_)if(p.last<frame&&p.last+2>=frame)retry_=true;
                return false;
            }
            selected=static_cast<unsigned>(candidate-pages_.begin());x=y=1;
        }
    }
    auto pixels=takeWordPixels(word);if(pixels.empty()){requestWordPixels(word);return false;}
    auto& p=pages_[selected];staging_[slot].emplace_back();auto& transfer=staging_[slot].back();
    if(p.x!=1 && x==1 && y==1){
        // Reclaim metadata only after the replacement raster exists; pending work never discards valid cached words.
        p.x=p.y=1;p.row=0;p.clear=true;
        for(auto it=words_.begin();it!=words_.end();)if(it->second.page==selected)it=words_.erase(it);else++it;
    }
    if(!buffer(transfer,pixels.size(),VK_BUFFER_USAGE_TRANSFER_SRC_BIT,pixels.data(),error))return false;
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.oldLayout=p.initialized?VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.image=p.image;barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    barrier.srcAccessMask=p.initialized?VK_ACCESS_SHADER_READ_BIT:0;barrier.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,p.initialized?VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    if(!p.initialized||p.clear){
        VkClearColorValue clear{};vkCmdClearColorImage(cmd,p.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&clear,1,&barrier.subresourceRange);
        // Clear and copy overlap: transfer write -> transfer write memory dependency, not just command order.
        VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER};memory.srcAccessMask=memory.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&memory,0,nullptr,0,nullptr);
    }
    VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageOffset={x,y,0};copy.imageExtent={static_cast<unsigned>(word->width),static_cast<unsigned>(word->height),1};
    vkCmdCopyBufferToImage(cmd,transfer.buffer,p.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
    barrier.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;barrier.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    if(y!=p.y)p.row=0;p.x=x+word->width+2;p.y=y;p.row=std::max(p.row,word->height);p.initialized=true;p.clear=false;p.last=frame;
    result={selected,x,y,word->width,word->height};words_[word->key]=result;return true;
}

bool VkLabels::prepare(VkCommandBuffer cmd,unsigned slot,std::uint64_t frame,const std::vector<Tile>& tiles,
                       int zoom,float density,unsigned width,unsigned height,Stats& stats,std::string& error) {
    for(auto& b:staging_[slot])release(b);staging_[slot].clear();batches_.clear();stats={};retry_=false;
    struct Candidate {const Tile* tile;std::size_t index;unsigned group,rank;};std::vector<Candidate> candidates;
    for(const auto& tile:tiles)if(tile.style->text)for(std::size_t i=0;i<tile.style->labels.size();++i){const auto& source=tile.style->labels[i];const auto& look=tile.style->text->rows[i][std::clamp(zoom,0,23)];
        if(look.visible&&look.word)candidates.push_back({&tile,i,source.point?(source.type==2?0u:source.type==187?1u:2u):3u,source.rank});}
    // Source point rank/type precedes road text as in the retained staging owner; source native visibility already gates entry.
    std::stable_sort(candidates.begin(),candidates.end(),[](const auto& a,const auto& b){return std::tie(a.group,a.rank)<std::tie(b.group,b.rank);});
    LabelCollision collision;collision.reset(12*density,width,height);std::vector<Vertex> vertices;vertices.reserve(4096);
    std::vector<std::array<float,2>> path;std::vector<Letter> letters;
    auto q=[](float f){return static_cast<std::int16_t>(std::lrint(std::clamp(f,-1.f,1.f)*32767));};
    auto uv=[](float f){return static_cast<std::uint16_t>(std::lrint(std::clamp(f,0.f,1.f)*65535));};
    for(const auto& candidate:candidates){const auto& tile=*candidate.tile;const auto& source=tile.style->labels[candidate.index];const auto& look=tile.style->text->rows[candidate.index][std::clamp(zoom,0,23)];const auto& word=look.word;
        const float scale=look.height*density/32.f;path.clear();
        for(std::size_t i=source.path.start;i<source.path.start+source.path.count;++i){const auto& p=tile.style->labelPoints[i];
            const float x=p.x/32767.f*tile.quant[0]+tile.quant[2],y=p.y/32767.f*tile.quant[1]+tile.quant[3];
            path.push_back({(x*tile.transform[0]+tile.transform[2]+1)*width/2,(y*tile.transform[1]+tile.transform[3]+1)*height/2});}
        if(path.empty())continue;
        // Recovered dyadic repeat priority: midpoint, quarters, eighths.300pt is the retained native default;
        // clamp to0.375*(viewport width+height). The untraced label-extent term is not presented as an exact iOS unit.
        std::vector<float> anchors{0.5f};
        if(!source.point){float length=0;for(std::size_t i=1;i<path.size();++i)length+=std::hypot(path[i][0]-path[i-1][0],path[i][1]-path[i-1][1]);
            const float unit=std::max(10*density,std::min(300*density,0.375f*(width+height)));unsigned k=1;
            while(k<64&&k*2<=length/unit)k*=2;
            if(k>=3){anchors.clear();for(unsigned level=2;level<=k;level*=2)for(unsigned i=1;i<level;i+=2)anchors.push_back(float(i)/level);}}
        for(float fraction:anchors){
        if(source.point){letters={{path[0][0],path[0][1],1,0}};}
        else if(!roadLetters(path,word->cuts,scale,letters,fraction))continue;
        const auto anchor=letters[letters.size()/2];if(anchor.x<tile.clip[0]||anchor.x>tile.clip[2]||anchor.y<tile.clip[1]||anchor.y>tile.clip[3])continue;
        std::array<float,4> box={std::numeric_limits<float>::max(),std::numeric_limits<float>::max(),-std::numeric_limits<float>::max(),-std::numeric_limits<float>::max()};
        struct Quad {float cx,cy,tx,ty,halfX,halfY,x0,x1;};std::vector<Quad> glyphs;glyphs.reserve(letters.size());
        for(std::size_t i=0;i<letters.size();++i){const auto& p=letters[i];float x0=0,x1=word->width,offset=0;
            if(!source.point){x0=i?5+word->cuts[i]:0;x1=i+1==letters.size()?word->width:5+word->cuts[i+1];offset=(x0+x1)/2-5-(word->cuts[i]+word->cuts[i+1])/2;}
            const float cy=(word->top+word->height/2.f)*scale,cx=source.point?(word->left+word->width/2.f)*scale:offset*scale;
            Quad g{p.x+p.tx*cx-p.ty*cy,p.y+p.ty*cx+p.tx*cy,p.tx,p.ty,(x1-x0)*scale/2,word->height*scale/2.f,x0,x1};
            const float ex=std::abs(g.tx)*g.halfX+std::abs(g.ty)*g.halfY,ey=std::abs(g.ty)*g.halfX+std::abs(g.tx)*g.halfY;
            box[0]=std::min(box[0],g.cx-ex);box[1]=std::min(box[1],g.cy-ey);box[2]=std::max(box[2],g.cx+ex);box[3]=std::max(box[3],g.cy+ey);glyphs.push_back(g);}
        if(box[2]<0||box[0]>width||box[3]<0||box[1]>height||vertices.size()/4+glyphs.size()>quads)continue;
        if(!collision.admit(box))continue; // reserve while raster pending; never queue overlapping words
        Region region{};if(!upload(cmd,slot,frame,word,region,error)){if(!error.empty())return false;++stats.pending;continue;}
        const auto first=static_cast<unsigned>(vertices.size()/4*6);
        for(const auto& g:glyphs)for(unsigned corner=0;corner<4;++corner){const bool right=corner==1||corner==2,bottom=corner>=2;
            const float x=(right?1.f:-1.f)*g.halfX,y=(bottom?1.f:-1.f)*g.halfY;
            const float px=g.cx+g.tx*x-g.ty*y,py=g.cy+g.ty*x+g.tx*y;
            vertices.push_back({q(px/width-0.5f),q(py/height-0.5f),uv((region.x+(right?g.x1:g.x0))/side),uv((region.y+(bottom?region.h:0.f))/side)});}
        batches_.push_back({first,static_cast<unsigned>(glyphs.size()*6),region.page,look.fill,look.halo});
        if(source.point)++stats.places;else++stats.roads;
        }
    }
    stats.quads=vertices.size()/4;
    for(const auto& page:pages_)stats.atlasBytes+=page.bytes;
    stats.gpuBytes=stats.atlasBytes+indices_.bytes;
    for(const auto& b:vertices_)stats.gpuBytes+=b.bytes;
    for(const auto& list:staging_)for(const auto& b:list)stats.gpuBytes+=b.bytes;
    stats.retry=retry_;
    if(!vertices.empty()){void* p=nullptr;if(!ok(vkMapMemory(device_,vertices_[slot].memory,0,vertices.size()*sizeof(Vertex),0,&p),error))return false;std::memcpy(p,vertices.data(),vertices.size()*sizeof(Vertex));vkUnmapMemory(device_,vertices_[slot].memory);}
    return true;
}
void VkLabels::draw(VkCommandBuffer cmd,unsigned slot,const float rotation[4]) {
    if(batches_.empty())return;
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline_);VkDeviceSize offset=0;
    vkCmdBindVertexBuffers(cmd,0,1,&vertices_[slot].buffer,&offset);vkCmdBindIndexBuffer(cmd,indices_.buffer,0,VK_INDEX_TYPE_UINT16);
    Push push{};std::memcpy(push.rotation,rotation,sizeof push.rotation);
    for(const auto& b:batches_){rgba(b.fill,push.fill);rgba(b.halo,push.halo);vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,layout_,0,1,&pages_[b.page].set,0,nullptr);
        vkCmdPushConstants(cmd,layout_,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof push,&push);vkCmdDrawIndexed(cmd,b.count,1,b.first,0,0);}
}
}
