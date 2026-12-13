#include "tile_composite.hpp"
#include <cstdint>
#include <limits>
namespace iosmaps::core {
namespace {
const std::uint32_t vertexCode[] =
#include "composite.vert.inc"
;
const std::uint32_t fragmentCode[] =
#include "composite.frag.inc"
;
bool checked(VkResult r,const char* operation,std::string& error){
    if(r==VK_SUCCESS)return true;error=std::string(operation)+": "+std::to_string(r);return false;
}
}
// Purpose: share map attachment policy and keep destination CLEAR/LOAD passes compatible.
// Invocation: swapchain and compositor setup. Contract: shared dependencies include destination LOAD reads
// and reuse of the existing stencil image. Verification: host pixel test uses CLEAR/group/LOAD together.
bool makeMapPass(VkDevice device,VkFormat color,VkFormat stencil,VkAttachmentLoadOp load,
                 VkImageLayout initial,VkImageLayout final,VkRenderPass& pass,std::string& error,VkFormat mask){
    const unsigned depthIndex=mask==VK_FORMAT_UNDEFINED?1:2;
    VkAttachmentDescription a[3]{};
    a[0].format=color;a[0].samples=VK_SAMPLE_COUNT_1_BIT;a[0].loadOp=load;a[0].storeOp=VK_ATTACHMENT_STORE_OP_STORE;
    a[0].stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE;a[0].stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[0].initialLayout=initial;a[0].finalLayout=final;
    if(depthIndex==2){a[1]=a[0];a[1].format=mask;}
    a[depthIndex].format=stencil;a[depthIndex].samples=VK_SAMPLE_COUNT_1_BIT;
    a[depthIndex].loadOp=a[depthIndex].stencilLoadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;
    a[depthIndex].storeOp=a[depthIndex].stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[depthIndex].initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;a[depthIndex].finalLayout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cr[]={{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},{1,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
    VkAttachmentReference sr{depthIndex,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};sub.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount=depthIndex;sub.pColorAttachments=cr;sub.pDepthStencilAttachment=&sr;
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass=dep[1].srcSubpass=VK_SUBPASS_EXTERNAL;dep[0].dstSubpass=dep[1].dstSubpass=0;
    dep[0].srcStageMask=dep[0].dstStageMask=VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[0].dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcStageMask=dep[1].dstStageMask=VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep[1].srcAccessMask=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount=depthIndex+1;info.pAttachments=a;info.subpassCount=1;info.pSubpasses=&sub;info.dependencyCount=2;info.pDependencies=dep;
    return checked(vkCreateRenderPass(device,&info,nullptr,&pass),"map render pass",error);
}
// Purpose: clean complete or partially initialized ownership. Invocation: render-owner destruction after idle.
// Contract: framebuffer/image precede passes, descriptors and pipeline; no device/borrowed stencil ownership.
// Verification: host extent recreation/destruction and failure-path source review.
TileComposite::~TileComposite(){
    releaseExtent();
    if(pipeline_)vkDestroyPipeline(device_,pipeline_,nullptr);
    if(layout_)vkDestroyPipelineLayout(device_,layout_,nullptr);
    if(pool_)vkDestroyDescriptorPool(device_,pool_,nullptr);
    if(descriptors_)vkDestroyDescriptorSetLayout(device_,descriptors_,nullptr);
    if(sampler_)vkDestroySampler(device_,sampler_,nullptr);
    if(groupPass_)vkDestroyRenderPass(device_,groupPass_,nullptr);
    if(loadPass_)vkDestroyRenderPass(device_,loadPass_,nullptr);
}
// Purpose: create the immutable group compositor once. Invocation: first fractional map cohort.
// Contract: Vulkan1.1, queried opacity format, identical attachment blend states and no optional blend feature.
// Two descriptors, no vertex buffer; report every failing VkResult.
// Verification: host Vulkan pipeline creation and actual pixel comparisons.
bool TileComposite::init(VkRenderPass compatible,VkImageLayout destination,std::string& error){
    const auto needed=VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
    for(auto candidate:{VK_FORMAT_R8_UNORM,color_}){VkFormatProperties properties;vkGetPhysicalDeviceFormatProperties(physical_,candidate,&properties);
        if((properties.optimalTilingFeatures&needed)==needed){maskFormat_=candidate;break;}}
    if(maskFormat_==VK_FORMAT_UNDEFINED){error="composite opacity format";return false;}
    if(!makeMapPass(device_,color_,stencil_,VK_ATTACHMENT_LOAD_OP_CLEAR,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,groupPass_,error,maskFormat_)||
       !makeMapPass(device_,color_,stencil_,VK_ATTACHMENT_LOAD_OP_LOAD,destination,destination,loadPass_,error))return false;
    VkDescriptorSetLayoutBinding binding[]={{0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr},
        {1,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr}};
    VkDescriptorSetLayoutCreateInfo di{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};di.bindingCount=2;di.pBindings=binding;
    if(!checked(vkCreateDescriptorSetLayout(device_,&di,nullptr,&descriptors_),"composite descriptors",error))return false;
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,2};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};pool.maxSets=1;pool.poolSizeCount=1;pool.pPoolSizes=&size;
    if(!checked(vkCreateDescriptorPool(device_,&pool,nullptr,&pool_),"composite descriptor pool",error))return false;
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};alloc.descriptorPool=pool_;alloc.descriptorSetCount=1;alloc.pSetLayouts=&descriptors_;
    if(!checked(vkAllocateDescriptorSets(device_,&alloc,&set_),"composite descriptor set",error))return false;
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};sampler.magFilter=sampler.minFilter=VK_FILTER_NEAREST;
    sampler.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST;sampler.addressModeU=sampler.addressModeV=sampler.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if(!checked(vkCreateSampler(device_,&sampler,nullptr,&sampler_),"composite sampler",error))return false;
    VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT,0,16};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};li.setLayoutCount=1;li.pSetLayouts=&descriptors_;li.pushConstantRangeCount=1;li.pPushConstantRanges=&range;
    if(!checked(vkCreatePipelineLayout(device_,&li,nullptr,&layout_),"composite layout",error))return false;
    struct Modules{VkDevice d;VkShaderModule m[2]{};~Modules(){for(auto m:m)if(m)vkDestroyShaderModule(d,m,nullptr);}} modules{device_};
    const std::uint32_t* codes[]={vertexCode,fragmentCode};const std::size_t sizes[]={sizeof(vertexCode),sizeof(fragmentCode)};
    VkPipelineShaderStageCreateInfo stages[2]{};
    for(unsigned i=0;i<2;++i){VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};mi.codeSize=sizes[i];mi.pCode=codes[i];
        if(!checked(vkCreateShaderModule(device_,&mi,nullptr,&modules.m[i]),"composite shader",error))return false;
        stages[i].sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;stages[i].stage=i?VK_SHADER_STAGE_FRAGMENT_BIT:VK_SHADER_STAGE_VERTEX_BIT;
        stages[i].module=modules.m[i];stages[i].pName="main";}
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};ia.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};vp.viewportCount=vp.scissorCount=1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};rs.polygonMode=VK_POLYGON_MODE_FILL;rs.cullMode=VK_CULL_MODE_NONE;rs.lineWidth=1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};ms.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT;
    // One screen triangle reads the opacity field; destination map stencil/depth are untouched.
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState blend{};blend.blendEnable=VK_TRUE;blend.colorWriteMask=0xf;
    blend.srcColorBlendFactor=blend.srcAlphaBlendFactor=VK_BLEND_FACTOR_ONE;
    blend.dstColorBlendFactor=blend.dstAlphaBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.colorBlendOp=blend.alphaBlendOp=VK_BLEND_OP_ADD;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};cb.attachmentCount=1;cb.pAttachments=&blend;
    VkDynamicState states[]={VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};ds.dynamicStateCount=2;ds.pDynamicStates=states;
    VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};pi.stageCount=2;pi.pStages=stages;pi.pVertexInputState=&vi;
    pi.pInputAssemblyState=&ia;pi.pViewportState=&vp;pi.pRasterizationState=&rs;pi.pMultisampleState=&ms;pi.pDepthStencilState=&depth;
    pi.pColorBlendState=&cb;pi.pDynamicState=&ds;pi.layout=layout_;pi.renderPass=compatible;
    return checked(vkCreateGraphicsPipelines(device_,VK_NULL_HANDLE,1,&pi,nullptr,&pipeline_),"composite pipeline",error);
}
// Purpose: release size-dependent GPU storage. Invocation: idle swapchain detach/resize/destruction.
// Contract: caller has finished submitted work; borrowed stencil remains alive until this framebuffer dies.
// Verification: repeated host extent changes, bytes reset and production lifecycle caller review.
void TileComposite::releaseExtent(){
    if(framebuffer_)vkDestroyFramebuffer(device_,framebuffer_,nullptr);
    if(view_)vkDestroyImageView(device_,view_,nullptr);
    if(image_)vkDestroyImage(device_,image_,nullptr);
    if(memory_)vkFreeMemory(device_,memory_,nullptr);
    if(maskView_)vkDestroyImageView(device_,maskView_,nullptr);
    if(maskImage_)vkDestroyImage(device_,maskImage_,nullptr);
    if(maskMemory_)vkFreeMemory(device_,maskMemory_,nullptr);
    maskView_=VK_NULL_HANDLE;maskImage_=VK_NULL_HANDLE;maskMemory_=VK_NULL_HANDLE;
    framebuffer_=VK_NULL_HANDLE;view_=VK_NULL_HANDLE;image_=VK_NULL_HANDLE;memory_=VK_NULL_HANDLE;extent_={};bytes_=0;sampled_=false;
}
// Purpose: allocate one colour/opacity pair only on first use/extent change. Invocation: fractional cohort preparation.
// Contract: no ordinary-frame allocation or descriptor mutation; caller idles before replacing an extent.
// Verification: host test requires stable allocation bytes through queued frame pairs and zero after release.
bool TileComposite::ensure(VkExtent2D extent,VkImageView stencilView,std::string& error){
    if(framebuffer_&&extent.width==extent_.width&&extent.height==extent_.height)return true;
    releaseExtent();extent_=extent;
    VkFormatProperties format;vkGetPhysicalDeviceFormatProperties(physical_,color_,&format);
    const auto needed=VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT|VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
    if((format.optimalTilingFeatures&needed)!=needed){error="composite format lacks sampled colour attachment support";return false;}
    VkPhysicalDeviceMemoryProperties props;vkGetPhysicalDeviceMemoryProperties(physical_,&props);
    const auto create=[&](VkFormat format,VkImage& image,VkDeviceMemory& memory,VkImageView& view){
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};ii.imageType=VK_IMAGE_TYPE_2D;ii.format=format;ii.extent={extent.width,extent.height,1};
        ii.mipLevels=ii.arrayLayers=1;ii.samples=VK_SAMPLE_COUNT_1_BIT;ii.tiling=VK_IMAGE_TILING_OPTIMAL;ii.usage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
        if(!checked(vkCreateImage(device_,&ii,nullptr,&image),"composite image",error))return false;
        VkMemoryRequirements req;vkGetImageMemoryRequirements(device_,image,&req);auto type=std::numeric_limits<std::uint32_t>::max();
        for(unsigned i=0;i<props.memoryTypeCount;++i)if((req.memoryTypeBits&(1u<<i))&&(props.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)){type=i;break;}
        if(type==std::numeric_limits<std::uint32_t>::max()){error="composite image memory type";return false;}
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=req.size;ai.memoryTypeIndex=type;
        if(!checked(vkAllocateMemory(device_,&ai,nullptr,&memory),"composite image memory",error)||!checked(vkBindImageMemory(device_,image,memory,0),"composite bind image",error))return false;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=image;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=format;vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        if(!checked(vkCreateImageView(device_,&vi,nullptr,&view),"composite image view",error))return false;
        bytes_+=req.size;return true;
    };
    if(!create(color_,image_,memory_,view_)||!create(maskFormat_,maskImage_,maskMemory_,maskView_))return false;
    VkImageView attachments[]={view_,maskView_,stencilView};
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};fi.renderPass=groupPass_;fi.attachmentCount=3;fi.pAttachments=attachments;
    fi.width=extent.width;fi.height=extent.height;fi.layers=1;
    if(!checked(vkCreateFramebuffer(device_,&fi,nullptr,&framebuffer_),"composite framebuffer",error))return false;
    VkDescriptorImageInfo images[]={{sampler_,view_,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},{sampler_,maskView_,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet writes[2]{};for(unsigned i=0;i<2;++i){auto& write=writes[i];write.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;write.dstSet=set_;write.dstBinding=i;write.descriptorCount=1;
        write.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;write.pImageInfo=&images[i];}vkUpdateDescriptorSets(device_,2,writes,0,nullptr);
    return true;
}
// Purpose: reuse scratch after prior fragment reads. Invocation: outside destination render pass.
// Contract: graphics-queue WAR transition then transparent scratch/depth/stencil clear; destination untouched.
// Verification: actual Vulkan queued frame pairs reuse the same image without a CPU wait between submissions.
void TileComposite::begin(VkCommandBuffer cmd){
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.oldLayout=sampled_?VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;barrier.dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.image=image_;barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    VkImageMemoryBarrier barriers[]={barrier,barrier};barriers[1].image=maskImage_;
    vkCmdPipelineBarrier(cmd,sampled_?VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,0,0,nullptr,0,nullptr,2,barriers);
    VkClearValue clear[3]{};clear[2].depthStencil={1,0};
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};begin.renderPass=groupPass_;begin.framebuffer=framebuffer_;
    begin.renderArea={{0,0},extent_};begin.clearValueCount=3;begin.pClearValues=clear;vkCmdBeginRenderPass(cmd,&begin,VK_SUBPASS_CONTENTS_INLINE);
}
// Purpose: publish finished premultiplied group pixels. Invocation: after intrinsic-opacity map drawing.
// Contract: colour writes become visible to fragment sampling with an explicit layout/memory dependency.
// Verification: host GPU readback of group colour, weighted family opacity and intrinsic alpha.
void TileComposite::end(VkCommandBuffer cmd){
    vkCmdEndRenderPass(cmd);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.oldLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;barrier.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.image=image_;barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    VkImageMemoryBarrier barriers[]={barrier,barrier};barriers[1].image=maskImage_;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,2,barriers);sampled_=true;
}
// Purpose: resume destination without erasing prior cohorts. Invocation: after end(), with a compatible target.
// Contract: LOAD colour; clear only depth/stencil so overlap coverage is fresh. Verification: host pixel checks.
void TileComposite::resume(VkCommandBuffer cmd,VkFramebuffer framebuffer){
    VkClearValue clear[2]{};clear[1].depthStencil={1,0};
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};begin.renderPass=loadPass_;begin.framebuffer=framebuffer;
    begin.renderArea={{0,0},extent_};begin.clearValueCount=2;begin.pClearValues=clear;vkCmdBeginRenderPass(cmd,&begin,VK_SUBPASS_CONTENTS_INLINE);
}
// Purpose: blend a completed group once. Invocation: destination LOAD pass, same physical viewport.
// Contract: colour and weighted fade field share coverage; one triangle includes projected buildings outside
// resource clips and leaves stencil untouched. No per-region alpha application or duplicate composition.
// Visual: stationary roads keep their colour during the whole fade. Verification: actual host Vulkan pixels.
void TileComposite::draw(VkCommandBuffer cmd){
    const float push[]={1.f/extent_.width,1.f/extent_.height,0,0};
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline_);
    vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,layout_,0,1,&set_,0,nullptr);
    vkCmdPushConstants(cmd,layout_,VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(push),push);
    const VkRect2D full{{0,0},extent_};vkCmdSetScissor(cmd,0,1,&full);vkCmdDraw(cmd,3,1,0,0);
}
}
