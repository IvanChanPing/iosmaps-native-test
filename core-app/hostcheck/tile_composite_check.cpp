// Purpose: catch road bleaching at the real production compositing seam, using actual Vulkan pixels.
// Invocation: host g++ with tile_composite.cpp, camera-independent Vulkan1.1 and the existing volk loader.
// Contract: production map/composite shaders, passes, descriptors and barriers; only tiny map geometry is synthetic.
// Two command buffers submit without an intervening CPU wait, sharing the same production scratch image/stencil.
// Verification: every RGBA pixel across per-family opacity, intrinsic alpha, projected spill, formats and resize.
// This is GPU unit acceptance; Android swapchain/lifecycle/UI acceptance is a separate build step.
#include "tile_composite.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>
using namespace iosmaps::core;
namespace {
void require(bool value,const char* why){if(!value)throw std::runtime_error(why);}
void ok(VkResult r){if(r!=VK_SUCCESS)throw std::runtime_error("Vulkan result "+std::to_string(r));}
struct Context {
    VkInstance instance{};VkPhysicalDevice physical{};VkDevice device{};VkQueue queue{};VkCommandPool pool{};VkCommandBuffer commands[2]{};
    Context(){
        ok(volkInitialize());VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};app.apiVersion=VK_API_VERSION_1_1;
        VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};ii.pApplicationInfo=&app;ok(vkCreateInstance(&ii,nullptr,&instance));volkLoadInstanceOnly(instance);
        std::uint32_t count=0;ok(vkEnumeratePhysicalDevices(instance,&count,nullptr));require(count>0,"no Vulkan device");
        std::vector<VkPhysicalDevice> devices(count);ok(vkEnumeratePhysicalDevices(instance,&count,devices.data()));physical=devices[0];
        vkGetPhysicalDeviceQueueFamilyProperties(physical,&count,nullptr);std::vector<VkQueueFamilyProperties> families(count);vkGetPhysicalDeviceQueueFamilyProperties(physical,&count,families.data());
        std::uint32_t family=0;while(family<count&&!(families[family].queueFlags&VK_QUEUE_GRAPHICS_BIT))++family;require(family<count,"no graphics queue");
        float priority=1;VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};qi.queueFamilyIndex=family;qi.queueCount=1;qi.pQueuePriorities=&priority;
        VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};di.queueCreateInfoCount=1;di.pQueueCreateInfos=&qi;ok(vkCreateDevice(physical,&di,nullptr,&device));volkLoadDevice(device);vkGetDeviceQueue(device,family,0,&queue);
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pi.queueFamilyIndex=family;pi.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;ok(vkCreateCommandPool(device,&pi,nullptr,&pool));
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ai.commandPool=pool;ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;ai.commandBufferCount=2;ok(vkAllocateCommandBuffers(device,&ai,commands));
        VkPhysicalDeviceProperties props;vkGetPhysicalDeviceProperties(physical,&props);std::cout<<"GPU: "<<props.deviceName<<'\n';
    }
    ~Context(){if(device){vkDeviceWaitIdle(device);vkDestroyCommandPool(device,pool,nullptr);vkDestroyDevice(device,nullptr);}if(instance)vkDestroyInstance(instance,nullptr);}
    unsigned memory(std::uint32_t bits,VkMemoryPropertyFlags flags){VkPhysicalDeviceMemoryProperties props;vkGetPhysicalDeviceMemoryProperties(physical,&props);
        for(unsigned i=0;i<props.memoryTypeCount;++i)if((bits&(1u<<i))&&(props.memoryTypes[i].propertyFlags&flags)==flags)return i;
        throw std::runtime_error("test memory type");}
};
struct Image {
    Context& c;VkImage image{};VkImageView view{};VkDeviceMemory memory{};
    Image(Context& context,VkExtent2D extent,VkFormat format,VkImageUsageFlags usage,VkImageAspectFlags aspect):c(context){
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};ii.imageType=VK_IMAGE_TYPE_2D;ii.format=format;ii.extent={extent.width,extent.height,1};
        ii.mipLevels=ii.arrayLayers=1;ii.samples=VK_SAMPLE_COUNT_1_BIT;ii.tiling=VK_IMAGE_TILING_OPTIMAL;ii.usage=usage;ok(vkCreateImage(c.device,&ii,nullptr,&image));
        VkMemoryRequirements req;vkGetImageMemoryRequirements(c.device,image,&req);VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=req.size;ai.memoryTypeIndex=c.memory(req.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        ok(vkAllocateMemory(c.device,&ai,nullptr,&memory));ok(vkBindImageMemory(c.device,image,memory,0));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=image;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=format;vi.subresourceRange={aspect,0,1,0,1};ok(vkCreateImageView(c.device,&vi,nullptr,&view));
    }
    ~Image(){vkDestroyImageView(c.device,view,nullptr);vkDestroyImage(c.device,image,nullptr);vkFreeMemory(c.device,memory,nullptr);}
};
struct Target {
    Context& c;Image color;VkFramebuffer framebuffer{};VkBuffer buffer{};VkDeviceMemory memory{};void* pixels{};
    Target(Context& context,VkExtent2D extent,VkFormat format,VkRenderPass pass,VkImageView stencil):c(context),
        color(c,extent,format,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT,VK_IMAGE_ASPECT_COLOR_BIT){
        VkImageView views[]={color.view,stencil};VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};fi.renderPass=pass;fi.attachmentCount=2;fi.pAttachments=views;fi.width=extent.width;fi.height=extent.height;fi.layers=1;ok(vkCreateFramebuffer(c.device,&fi,nullptr,&framebuffer));
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bi.size=extent.width*extent.height*4;bi.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT;ok(vkCreateBuffer(c.device,&bi,nullptr,&buffer));
        VkMemoryRequirements req;vkGetBufferMemoryRequirements(c.device,buffer,&req);VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=req.size;
        ai.memoryTypeIndex=c.memory(req.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);ok(vkAllocateMemory(c.device,&ai,nullptr,&memory));ok(vkBindBufferMemory(c.device,buffer,memory,0));ok(vkMapMemory(c.device,memory,0,VK_WHOLE_SIZE,0,&pixels));
    }
    ~Target(){vkUnmapMemory(c.device,memory);vkDestroyBuffer(c.device,buffer,nullptr);vkFreeMemory(c.device,memory,nullptr);vkDestroyFramebuffer(c.device,framebuffer,nullptr);}
};
// Purpose: draw tiny regions using the actual shipped map shaders and their two identical blend attachments.
// Invocation: record() land/road/alpha and projected-spill fixture. Contract: no independentBlend feature;
// read-only stencil==0 also detects contamination when a direct map draw follows group composition.
// Verification: pixel comparisons below, including both submitted command buffers before the CPU waits.
struct Painter {
    Context& c;VkPipeline pipeline{};VkPipelineLayout layout{};VkBuffer buffer{};VkDeviceMemory memory{};
    Painter(Context& context,VkRenderPass pass,bool grouped,bool solid=false):c(context){
        const std::uint32_t vertex[]=
#include "map.vert.inc"
        ;
        const std::uint32_t fragment[]=
#include "map.frag.inc"
        ;
        const std::uint32_t solidVertex[]=
#include "solid.vert.inc"
        ;
        const std::uint32_t solidFragment[]=
#include "solid.frag.inc"
        ;
        struct Modules{VkDevice d;VkShaderModule m[2]{};~Modules(){for(auto module:m)if(module)vkDestroyShaderModule(d,module,nullptr);}} modules{c.device};
        const std::uint32_t* codes[]={solid?solidVertex:vertex,solid?solidFragment:fragment};
        const std::size_t sizes[]={solid?sizeof(solidVertex):sizeof(vertex),solid?sizeof(solidFragment):sizeof(fragment)};VkPipelineShaderStageCreateInfo stages[2]{};
        for(unsigned i=0;i<2;++i){VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};mi.codeSize=sizes[i];mi.pCode=codes[i];ok(vkCreateShaderModule(c.device,&mi,nullptr,&modules.m[i]));
            stages[i].sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;stages[i].stage=i?VK_SHADER_STAGE_FRAGMENT_BIT:VK_SHADER_STAGE_VERTEX_BIT;stages[i].module=modules.m[i];stages[i].pName="main";}
        VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,96};VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};li.pushConstantRangeCount=1;li.pPushConstantRanges=&range;ok(vkCreatePipelineLayout(c.device,&li,nullptr,&layout));
        const std::int16_t vertices[][4]={{-32767,-32767,0,0},{32767,-32767,0,0},{32767,32767,0,0},{-32767,-32767,0,0},{32767,32767,0,0},{-32767,32767,0,0}};
        std::int16_t solidVertices[6][6]{};for(unsigned i=0;i<6;++i){solidVertices[i][0]=vertices[i][0];solidVertices[i][1]=vertices[i][1];solidVertices[i][2]=16384;}
        const auto vertexBytes=solid?sizeof(solidVertices):sizeof(vertices);
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bi.size=vertexBytes;bi.usage=VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;ok(vkCreateBuffer(c.device,&bi,nullptr,&buffer));
        VkMemoryRequirements req;vkGetBufferMemoryRequirements(c.device,buffer,&req);VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=req.size;ai.memoryTypeIndex=c.memory(req.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);ok(vkAllocateMemory(c.device,&ai,nullptr,&memory));ok(vkBindBufferMemory(c.device,buffer,memory,0));void* data;ok(vkMapMemory(c.device,memory,0,VK_WHOLE_SIZE,0,&data));std::memcpy(data,solid?static_cast<const void*>(solidVertices):static_cast<const void*>(vertices),vertexBytes);vkUnmapMemory(c.device,memory);
        VkVertexInputBindingDescription binding{0,8,VK_VERTEX_INPUT_RATE_VERTEX};VkVertexInputAttributeDescription attrs[]={{0,0,VK_FORMAT_R16G16_SNORM,0},{1,0,VK_FORMAT_R16G16_SNORM,4}};
        const VkVertexInputAttributeDescription solidAttrs[]={{0,0,VK_FORMAT_R16G16_SNORM,0},{1,0,VK_FORMAT_R16_SNORM,4},{2,0,VK_FORMAT_R8G8_SNORM,6},{3,0,VK_FORMAT_R8G8B8A8_UNORM,8}};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};vi.vertexBindingDescriptionCount=1;vi.pVertexBindingDescriptions=&binding;vi.vertexAttributeDescriptionCount=2;vi.pVertexAttributeDescriptions=attrs;
        if(solid){binding.stride=12;vi.vertexAttributeDescriptionCount=4;vi.pVertexAttributeDescriptions=solidAttrs;}
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};ia.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};vp.viewportCount=vp.scissorCount=1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};rs.polygonMode=VK_POLYGON_MODE_FILL;rs.cullMode=VK_CULL_MODE_NONE;rs.lineWidth=1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};ms.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};depth.stencilTestEnable=VK_TRUE;depth.front.compareOp=VK_COMPARE_OP_EQUAL;depth.front.compareMask=255;depth.back=depth.front;
        if(solid){depth.depthTestEnable=depth.depthWriteEnable=VK_TRUE;depth.depthCompareOp=VK_COMPARE_OP_LESS_OR_EQUAL;}
        VkPipelineColorBlendAttachmentState blend{};blend.blendEnable=VK_TRUE;blend.colorWriteMask=15;blend.srcColorBlendFactor=VK_BLEND_FACTOR_SRC_ALPHA;blend.dstColorBlendFactor=blend.dstAlphaBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;blend.srcAlphaBlendFactor=VK_BLEND_FACTOR_ONE;blend.colorBlendOp=blend.alphaBlendOp=VK_BLEND_OP_ADD;
        const VkPipelineColorBlendAttachmentState blends[]={blend,blend};VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};cb.attachmentCount=grouped?2:1;cb.pAttachments=blends;
        VkDynamicState states[]={VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR};VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};ds.dynamicStateCount=2;ds.pDynamicStates=states;
        VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};pi.stageCount=2;pi.pStages=stages;pi.pVertexInputState=&vi;pi.pInputAssemblyState=&ia;pi.pViewportState=&vp;pi.pRasterizationState=&rs;pi.pMultisampleState=&ms;pi.pDepthStencilState=&depth;pi.pColorBlendState=&cb;pi.pDynamicState=&ds;pi.layout=layout;pi.renderPass=pass;ok(vkCreateGraphicsPipelines(c.device,VK_NULL_HANDLE,1,&pi,nullptr,&pipeline));
    }
    ~Painter(){vkDestroyPipeline(c.device,pipeline,nullptr);vkDestroyPipelineLayout(c.device,layout,nullptr);vkDestroyBuffer(c.device,buffer,nullptr);vkFreeMemory(c.device,memory,nullptr);}
    void paint(VkCommandBuffer cmd,VkExtent2D extent,VkRect2D rect,std::array<float,4> color,float fade,float heightScale=1){
        float push[24]{};push[0]=push[1]=push[4]=push[7]=push[20]=1;std::copy(color.begin(),color.end(),push+8);push[12]=2.f/extent.width;push[13]=2.f/extent.height;push[15]=fade;push[22]=heightScale;push[23]=.01f;
        VkDeviceSize offset=0;vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline);vkCmdBindVertexBuffers(cmd,0,1,&buffer,&offset);vkCmdSetScissor(cmd,0,1,&rect);vkCmdPushConstants(cmd,layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(push),push);vkCmdDraw(cmd,6,1,0,0);
    }
};
void clear(VkCommandBuffer cmd,VkRect2D rect,float r,float g,float b,float a,unsigned index=0){
    VkClearAttachment attachment{};attachment.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT;attachment.colorAttachment=index;attachment.clearValue.color={{r,g,b,a}};
    VkClearRect area{rect,0,1};vkCmdClearAttachments(cmd,1,&attachment,1,&area);
}
void record(Context& c,TileComposite& composite,Painter& painter,Painter& solid,Painter& direct,Target& target,VkRenderPass pass,VkExtent2D extent,unsigned slot,float alpha,bool clipped){
    const auto cmd=c.commands[slot];ok(vkResetCommandBuffer(cmd,0));VkCommandBufferBeginInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};ok(vkBeginCommandBuffer(cmd,&ci));
    VkClearValue values[2]{};values[0].color={{153.f/255,153.f/255,153.f/255,1}};values[1].depthStencil={1,0};
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};begin.renderPass=pass;begin.framebuffer=target.framebuffer;begin.renderArea={{0,0},extent};begin.clearValueCount=2;begin.pClearValues=values;
    vkCmdBeginRenderPass(cmd,&begin,VK_SUBPASS_CONTENTS_INLINE);vkCmdEndRenderPass(cmd);
    composite.begin(cmd);
    VkViewport viewport{0,0,float(extent.width),float(extent.height),0,1};vkCmdSetViewport(cmd,0,1,&viewport);
    // Two adjacent source families have independent fade progress in the same cohort.
    const auto shape=[&](VkRect2D rect,std::array<float,4> color){
        const unsigned split=extent.width/2;
        const auto x0=unsigned(rect.offset.x),x1=x0+rect.extent.width;
        if(x0<split)painter.paint(cmd,extent,{{int(x0),rect.offset.y},{std::min(x1,split)-x0,rect.extent.height}},color,alpha);
        if(x1>split){const auto start=std::max(x0,split);painter.paint(cmd,extent,{{int(start),rect.offset.y},{x1-start,rect.extent.height}},color,clipped?0:1-alpha);}
    };
    shape({{0,0},extent},{230.f/255,230.f/255,230.f/255,1});
    shape({{0,int(extent.height/3)},{extent.width,extent.height/3}},{153.f/255,153.f/255,153.f/255,1});
    clear(cmd,{{0,0},{8,8}},0,0,0,0);clear(cmd,{{0,0},{8,8}},0,0,0,0,1);
    shape({{0,0},{8,8}},{1,0,0,128.f/255});
    // A projected opaque feature belongs to the left family but extends beyond that family's source clip.
    const VkRect2D roof{{int(extent.width-7),2},{5,5}};
    solid.paint(cmd,extent,roof,{17.f/(255*1.08f),199.f/(255*1.08f),50.f/(255*1.08f),1},alpha);
    solid.paint(cmd,extent,roof,{0,0,1,1},.75f,0); // farther roof cannot overwrite visible colour OR its opacity
    composite.end(cmd);composite.resume(cmd,target.framebuffer);
    composite.draw(cmd);
    // A subsequent ordinary map draw requires the original zero stencil value.
    direct.paint(cmd,extent,{{int(extent.width-1),int(extent.height-1)},{1,1}},{1,0,1,1},1);
    vkCmdEndRenderPass(cmd);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.oldLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;barrier.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.image=target.color.image;barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={extent.width,extent.height,1};
    vkCmdCopyImageToBuffer(cmd,target.color.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,target.buffer,1,&copy);
    VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};host.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;host.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex=host.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;host.buffer=target.buffer;host.size=VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,0,nullptr,1,&host,0,nullptr);ok(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&cmd;ok(vkQueueSubmit(c.queue,1,&submit,VK_NULL_HANDLE));
}
std::size_t verify(const Target& target,VkExtent2D extent,VkFormat format,float alpha,bool clipped){
    const auto* pixels=static_cast<const std::uint8_t*>(target.pixels);std::size_t count=0;
    for(unsigned y=0;y<extent.height;++y)for(unsigned x=0;x<extent.width;++x){
        const auto i=(y*extent.width+x)*4;std::array<float,4> expected{153,153,153,255};
        if(!clipped||x<extent.width/2){
            const float fade=x<extent.width/2?alpha:1-alpha;
            const bool road=y>=extent.height/3&&y<2*(extent.height/3),translucent=x<8&&y<8;
            for(unsigned channel=0;channel<3;++channel){const float color=translucent?(channel==0?128.f:0.f):road?153.f:230.f;
                const float sourceAlpha=translucent?128.f/255:1;expected[channel]=color*fade+153*(1-sourceAlpha*fade);}
        }
        if(x>=extent.width-7&&x<extent.width-2&&y>=2&&y<7){const float color[]={17,199,50};for(unsigned channel=0;channel<3;++channel)expected[channel]=color[channel]*alpha+153*(1-alpha);}
        if(x==extent.width-1&&y==extent.height-1)expected={255,0,255,255};
        for(unsigned channel=0;channel<4;++channel){const auto actual=pixels[i+(format==VK_FORMAT_B8G8R8A8_UNORM&&channel<3?2-channel:channel)];
            if(std::abs(float(actual)-expected[channel])>1.01f){std::cerr<<"pixel "<<x<<','<<y<<" alpha="<<alpha<<" channel="<<channel<<" got="<<unsigned(actual)<<" expected="<<expected[channel]<<'\n';throw std::runtime_error("group compositing pixel mismatch");}}
        ++count;
    }
    return count;
}
}
int main(){try{
    Context c;std::size_t pixels=0,frames=0;
    // The old per-primitive equation demonstrably fails this fixture's invariant even with identical road colours.
    const float oldMid=(153*.5f+230*.5f)*.5f+153*.5f;require(oldMid>172,"fixture no longer catches original pulse");
    for(auto format:{VK_FORMAT_R8G8B8A8_UNORM,VK_FORMAT_B8G8R8A8_UNORM}){
        VkRenderPass pass{};std::string error;require(makeMapPass(c.device,format,VK_FORMAT_D24_UNORM_S8_UINT,VK_ATTACHMENT_LOAD_OP_CLEAR,
            VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,pass,error),error.c_str());
        {
            TileComposite composite(c.physical,c.device,format,VK_FORMAT_D24_UNORM_S8_UINT);require(composite.init(pass,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,error),error.c_str());
            Painter painter(c,composite.groupPass(),true),solid(c,composite.groupPass(),true,true),direct(c,pass,false);
            std::cout<<"opacity format="<<int(composite.maskFormat())<<'\n';
            for(VkExtent2D extent:std::array<VkExtent2D,2>{{{64,48},{37,29}}}){
                Image depth(c,extent,VK_FORMAT_D24_UNORM_S8_UINT,VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT);
                Target first(c,extent,format,pass,depth.view),second(c,extent,format,pass,depth.view);
                require(composite.ensure(extent,depth.view,error),error.c_str());const auto bytes=composite.bytes();require(bytes>0,"scratch allocation missing");
                for(float alpha:{0.f,.01f,.1f,.25f,.5f,.75f,.99f,1.f})for(bool clipped:{false,true}){
                    require(composite.ensure(extent,depth.view,error)&&composite.bytes()==bytes,"scratch grew within an extent");
                    record(c,composite,painter,solid,direct,first,pass,extent,0,alpha,clipped);record(c,composite,painter,solid,direct,second,pass,extent,1,1-alpha,clipped);
                    ok(vkQueueWaitIdle(c.queue));pixels+=verify(first,extent,format,alpha,clipped);pixels+=verify(second,extent,format,1-alpha,clipped);frames+=2;
                }
                composite.releaseExtent();require(composite.bytes()==0,"scratch did not release on extent loss");
            }
        }
        vkDestroyRenderPass(c.device,pass,nullptr);
    }
    std::cout<<"tile group pixels: frames="<<frames<<" pixels="<<pixels<<"; unchanged roads, per-family alpha, intrinsic alpha, depth-tested solid spill, stencil reuse, queued reuse, RGBA/BGRA and extent recreation passed\n";
    return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
