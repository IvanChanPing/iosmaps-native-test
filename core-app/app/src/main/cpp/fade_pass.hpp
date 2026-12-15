#pragma once
#include <volk.h>
#include <string>
namespace iosmaps::core {
// Purpose: let only the frontmost opaque road surface contribute its family alpha.
// Invocation: fading surface runs in reverse paint order, then reset before unrelated passes.
// Contract: stencil starts at zero. A passing sample increments once, depth failures keep it.
// Verification: tile_composite_check exercises the same state on overlapping Vulkan geometry.
inline void claimFadeSample(VkPipelineDepthStencilStateCreateInfo& state){
    state.stencilTestEnable=VK_TRUE;
    VkStencilOpState face{};
    face.compareOp=VK_COMPARE_OP_EQUAL;
    face.compareMask=face.writeMask=0xff;
    face.passOp=VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    state.front=state.back=face;
}
inline void resetFadeSamples(VkCommandBuffer cmd,VkRect2D rect){
    VkClearAttachment clear{};clear.aspectMask=VK_IMAGE_ASPECT_STENCIL_BIT;
    VkClearRect region{rect,0,1};vkCmdClearAttachments(cmd,1,&clear,1,&region);
}
// Purpose: the map render pass: swapchain colour (cleared once, presented) plus the shared depth/stencil.
// Invocation: createSwapchain. Contract: one subpass, dependencies on earlier frames' colour and depth/stencil.
// Verification: Actions build and tour (same pass as before, without the removed fade-copy attachment).
inline bool makeMapPass(VkDevice device,VkFormat color,VkFormat stencil,VkRenderPass& pass,std::string& error,VkImageLayout finalLayout=VK_IMAGE_LAYOUT_PRESENT_SRC_KHR){
    VkAttachmentDescription a[2]{};
    a[0].format=color;a[0].samples=VK_SAMPLE_COUNT_1_BIT;a[0].loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;a[0].storeOp=VK_ATTACHMENT_STORE_OP_STORE;
    a[0].stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE;a[0].stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[0].initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;a[0].finalLayout=finalLayout;
    a[1].format=stencil;a[1].samples=VK_SAMPLE_COUNT_1_BIT;
    a[1].loadOp=a[1].stencilLoadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;
    a[1].storeOp=a[1].stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[1].initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;a[1].finalLayout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cr{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference sr{1,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};sub.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount=1;sub.pColorAttachments=&cr;sub.pDepthStencilAttachment=&sr;
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass=dep[1].srcSubpass=VK_SUBPASS_EXTERNAL;dep[0].dstSubpass=dep[1].dstSubpass=0;
    dep[0].srcStageMask=dep[0].dstStageMask=VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[0].dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcStageMask=dep[1].dstStageMask=VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep[1].srcAccessMask=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount=2;info.pAttachments=a;info.subpassCount=1;info.pSubpasses=&sub;info.dependencyCount=2;info.pDependencies=dep;
    const VkResult r=vkCreateRenderPass(device,&info,nullptr,&pass);
    if(r!=VK_SUCCESS){error="map render pass: "+std::to_string(r);return false;}
    return true;
}
}
