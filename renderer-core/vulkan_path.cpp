#include "vulkan_path.hpp"

namespace iosmaps {
namespace {
const uint32_t pathVertex[] =
#include "path.vert.inc"
;
const uint32_t pathFragment[] =
#include "path.frag.inc"
;
}
VkResult VulkanPathPass::initialize(VkPhysicalDevice physical, VkDevice value, VkRenderPass renderPass, VkSampleCountFlagBits samples,
        VkFormat stencilFormat, VulkanMemory& memory) {
    if (device || !value || !renderPass) return VK_ERROR_INITIALIZATION_FAILED;
    if (stencilFormat != VK_FORMAT_D24_UNORM_S8_UINT && stencilFormat != VK_FORMAT_D32_SFLOAT_S8_UINT &&
            stencilFormat != VK_FORMAT_S8_UINT) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkResult supported = validate_compact_path_formats(physical);
    if (supported != VK_SUCCESS) return supported;
    device = value; storage = &memory; volkLoadDeviceTable(&api,device);
    // Purpose: reuse GLES's unit cover through the same packed12-byte binding.
    // Invocation: once per pipeline family. Contract: exact unit-square topology, not map
    // triangulation; cover has zero expansion/disk and is retained until readers retire.
    // Verification: local clip/stripe coverage and physical allocation accounting.
    auto bytes = unit_path_cover();
    VkResult result = storage->upload(bytes,VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,cover);
    VkShaderModule modules[2]{};
    VkShaderModuleCreateInfo module{}; module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    if (result == VK_SUCCESS) {
        module.codeSize = sizeof(pathVertex); module.pCode = pathVertex;
        result = api.vkCreateShaderModule(device,&module,nullptr,&modules[0]);
    }
    if (result == VK_SUCCESS) {
        module.codeSize = sizeof(pathFragment); module.pCode = pathFragment;
        result = api.vkCreateShaderModule(device,&module,nullptr,&modules[1]);
    }
    VkPushConstantRange range{}; range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT;
    range.size = sizeof(VulkanPathPush);
    VkPipelineLayoutCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    info.pushConstantRangeCount = 1; info.pPushConstantRanges = &range;
    if (result == VK_SUCCESS) result = api.vkCreatePipelineLayout(device,&info,nullptr,&layout);
    const VulkanPathMode modes[] = {VulkanPathMode::Blend,VulkanPathMode::Winding,VulkanPathMode::Union,VulkanPathMode::Cover};
    for (size_t i=0;i<4 && result==VK_SUCCESS;++i)
        result = create_path_pipeline(api,device,renderPass,samples,layout,modules,modes[i],&pipelines[i]);
    for (auto shader : modules) if (shader) api.vkDestroyShaderModule(device,shader,nullptr);
    if (result != VK_SUCCESS) shutdown();
    return result;
}
// Purpose: implement the exact direct-or-stencil sequence without opacity overlap darkening.
// Invocation: one shared ordered layer. Contract: zero alpha/count skips, pending rejects;
// whole-target stencil clear is semantically the existing projected-region clear, without
// touching depth/colour. Geometry sets union/winding; cover tests/zeros and applies stripe once.
// No range may be modified/freed until caller's last consuming submission completes.
// Verification: captured road joins, colour/alpha, clipping, stripe and camera image matrix.
void VulkanPathPass::draw(VkCommandBuffer command, uint32_t width, uint32_t height,
        const VulkanPathBinding& binding, VulkanPathPush push) {
    if (!device || !layout || !binding.published || !binding.vertices || !width || !height)
        throw std::logic_error("path_target_or_publication_unavailable");
    if (!binding.count || !(push.style[0]>>24)) return;
    bool direct = binding.direct && (push.style[0]>>24)==255;
    VkViewport viewport{0,0,static_cast<float>(width),static_cast<float>(height),0,1};
    VkRect2D rect{{0,0},{width,height}};
    api.vkCmdSetViewport(command,0,1,&viewport); api.vkCmdSetScissor(command,0,1,&rect);
    if (!direct) {
        VkClearAttachment clear{}; clear.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        VkClearRect region{rect,0,1}; api.vkCmdClearAttachments(command,1,&clear,1,&region);
    }
    api.vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipelines[direct ? 0 : binding.stroke ? 2 : 1]);
    push.style[2] = direct ? 1 : 0;
    api.vkCmdPushConstants(command,layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(push),&push);
    api.vkCmdBindVertexBuffers(command,0,1,&binding.vertices,&binding.vertexOffset);
    if (binding.indices) {
        api.vkCmdBindIndexBuffer(command,binding.indices,binding.indexOffset,binding.wide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        api.vkCmdDrawIndexed(command,binding.count,1,0,0,0);
    } else api.vkCmdDraw(command,binding.count,1,0,0);
    if (!direct) {
        push.style[1] = 0; push.style[2] = 1;
        api.vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipelines[3]);
        api.vkCmdPushConstants(command,layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(push),&push);
        api.vkCmdBindVertexBuffers(command,0,1,&cover.buffer,&cover.offset);
        api.vkCmdDraw(command,6,1,0,0);
    }
}
// Purpose: GLES groundTile (setCover(1), stencil off, straight-alpha blend) for the fade layer's tile ground.
// Invocation: VulkanMapPass layer list, draw id 0. Contract: same push camera/clip; the direct pipeline; six cover vertices.
// Verification: verify_vulkan_map fade cases against GLES beginLayer/groundTile/composite.
void VulkanPathPass::drawCover(VkCommandBuffer command, uint32_t width, uint32_t height, VulkanPathPush push) {
    if (!device || !layout || !cover.buffer || !width || !height) throw std::logic_error("path_target_unavailable");
    if (!(push.style[0]>>24)) return;
    VkViewport viewport{0,0,static_cast<float>(width),static_cast<float>(height),0,1};
    VkRect2D rect{{0,0},{width,height}};
    api.vkCmdSetViewport(command,0,1,&viewport); api.vkCmdSetScissor(command,0,1,&rect);
    api.vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipelines[0]);
    push.style[1] = 0; push.style[2] = 1;
    api.vkCmdPushConstants(command,layout,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(push),&push);
    api.vkCmdBindVertexBuffers(command,0,1,&cover.buffer,&cover.offset);
    api.vkCmdDraw(command,6,1,0,0);
}
void VulkanPathPass::shutdown() {
    for (auto& pipeline : pipelines) {
        if (pipeline) api.vkDestroyPipeline(device,pipeline,nullptr);
        pipeline = VK_NULL_HANDLE;
    }
    if (layout) api.vkDestroyPipelineLayout(device,layout,nullptr);
    layout = VK_NULL_HANDLE;
    if (storage) storage->destroy(cover);
    device = VK_NULL_HANDLE; storage = nullptr;
}
}
