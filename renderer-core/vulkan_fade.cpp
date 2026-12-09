#include "vulkan_fade.hpp"

namespace iosmaps {
namespace {
const uint32_t fadeVertex[] =
#include "fade.vert.inc"
;
const uint32_t fadeFragment[] =
#include "fade.frag.inc"
;
}
// Purpose: create a frame-owned image/view through the existing device allocator.
// Invocation: fade target initialization only. Contract: queried format, single-sample,
// optimal tiling; all physical blocks count against VulkanMemory's actual ceiling.
// Verification: real sampled/stencil rendering and allocator statistics, including cleanup.
VkResult VulkanFadeLayer::image(VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, Image& out) {
    VkImageCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D; info.format = format; info.extent = {width,height,1};
    info.mipLevels = info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL; info.usage = usage; info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo allocation{}; allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkResult result = vmaCreateImage(storage->handle(),&info,&allocation,&out.image,&out.allocation,nullptr);
    if (result != VK_SUCCESS) return result;
    VkImageViewCreateInfo view{}; view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view.image = out.image; view.viewType = VK_IMAGE_VIEW_TYPE_2D; view.format = format;
    view.subresourceRange = {aspect,0,1,0,1};
    return api.vkCreateImageView(device,&view,nullptr,&out.view);
}
VkResult VulkanFadeLayer::initialize(VkPhysicalDevice physical, VkDevice value, VkRenderPass destination,
        uint32_t w, uint32_t h, VkFormat depthFormat, VulkanMemory& memory) {
    if (device || !value || !destination || !w || !h) return VK_ERROR_INITIALIZATION_FAILED;
    // Same three formats VulkanMapPass::chooseStencil may pick (S8 has no depth aspect).
    if (depthFormat != VK_FORMAT_D24_UNORM_S8_UINT && depthFormat != VK_FORMAT_D32_SFLOAT_S8_UINT && depthFormat != VK_FORMAT_S8_UINT)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkPhysicalDeviceProperties limits{}; vkGetPhysicalDeviceProperties(physical,&limits);
    if (w>limits.limits.maxImageDimension2D || h>limits.limits.maxImageDimension2D) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkFormatProperties format{}; vkGetPhysicalDeviceFormatProperties(physical,VK_FORMAT_R8G8B8A8_UNORM,&format);
    const VkFormatFeatureFlags colourFeatures = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if ((format.optimalTilingFeatures&colourFeatures)!=colourFeatures) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    vkGetPhysicalDeviceFormatProperties(physical,depthFormat,&format);
    if (!(format.optimalTilingFeatures&VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    device = value; storage = &memory; width = w; height = h; volkLoadDeviceTable(&api,device);
    VkResult result = image(VK_FORMAT_R8G8B8A8_UNORM,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT,colour);
    if (result==VK_SUCCESS) result = image(depthFormat,VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,depthFormat==VK_FORMAT_S8_UINT ?
        VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT,depth);
    VkAttachmentDescription attachments[2]{};
    attachments[0].format = VK_FORMAT_R8G8B8A8_UNORM; attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; attachments[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    attachments[1].format = depthFormat; attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[1].loadOp = attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[1].storeOp = attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference colourRef{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},depthRef{1,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{}; subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1; subpass.pColorAttachments = &colourRef; subpass.pDepthStencilAttachment = &depthRef;
    VkSubpassDependency dependencies[2]{};
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL; dependencies[0].dstSubpass = 0;
    dependencies[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT|VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT|
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dependencies[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT|VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dependencies[1].srcSubpass = 0; dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT; dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    VkRenderPassCreateInfo render{}; render.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    render.attachmentCount = 2; render.pAttachments = attachments; render.subpassCount = 1; render.pSubpasses = &subpass;
    render.dependencyCount = 2; render.pDependencies = dependencies;
    if (result==VK_SUCCESS) result = api.vkCreateRenderPass(device,&render,nullptr,&renderPass);
    VkImageView views[]{colour.view,depth.view};
    VkFramebufferCreateInfo frame{}; frame.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    frame.renderPass = renderPass; frame.attachmentCount = 2; frame.pAttachments = views;
    frame.width = width; frame.height = height; frame.layers = 1;
    if (result==VK_SUCCESS) result = api.vkCreateFramebuffer(device,&frame,nullptr,&framebuffer);
    VkDescriptorSetLayoutBinding binding{}; binding.binding = 0; binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1; binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo descriptor{}; descriptor.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    descriptor.bindingCount = 1; descriptor.pBindings = &binding;
    if (result==VK_SUCCESS) result = api.vkCreateDescriptorSetLayout(device,&descriptor,nullptr,&descriptors);
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1};
    VkDescriptorPoolCreateInfo poolInfo{}; poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1; poolInfo.poolSizeCount = 1; poolInfo.pPoolSizes = &poolSize;
    if (result==VK_SUCCESS) result = api.vkCreateDescriptorPool(device,&poolInfo,nullptr,&pool);
    VkDescriptorSetAllocateInfo sets{}; sets.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    sets.descriptorPool = pool; sets.descriptorSetCount = 1; sets.pSetLayouts = &descriptors;
    if (result==VK_SUCCESS) result = api.vkAllocateDescriptorSets(device,&sets,&set);
    VkSamplerCreateInfo sampling{}; sampling.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampling.magFilter = sampling.minFilter = VK_FILTER_NEAREST; sampling.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampling.addressModeU = sampling.addressModeV = sampling.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (result==VK_SUCCESS) result = api.vkCreateSampler(device,&sampling,nullptr,&sampler);
    VkDescriptorImageInfo sampled{sampler,colour.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{}; write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set; write.dstBinding = 0; write.descriptorCount = 1; write.descriptorType = binding.descriptorType; write.pImageInfo = &sampled;
    if (result==VK_SUCCESS) api.vkUpdateDescriptorSets(device,1,&write,0,nullptr);
    if (result==VK_SUCCESS) result = storage->upload(unit_path_cover(),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,cover);
    VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(float)};
    VkPipelineLayoutCreateInfo pipelineInfo{}; pipelineInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineInfo.setLayoutCount = 1; pipelineInfo.pSetLayouts = &descriptors;
    pipelineInfo.pushConstantRangeCount = 1; pipelineInfo.pPushConstantRanges = &range;
    if (result==VK_SUCCESS) result = api.vkCreatePipelineLayout(device,&pipelineInfo,nullptr,&layout);
    VkShaderModule modules[2]{};
    VkShaderModuleCreateInfo module{}; module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    if (result==VK_SUCCESS) {
        module.codeSize = sizeof(fadeVertex); module.pCode = fadeVertex; result = api.vkCreateShaderModule(device,&module,nullptr,&modules[0]);
    }
    if (result==VK_SUCCESS) {
        module.codeSize = sizeof(fadeFragment); module.pCode = fadeFragment; result = api.vkCreateShaderModule(device,&module,nullptr,&modules[1]);
    }
    if (result==VK_SUCCESS) result = create_path_pipeline(api,device,destination,VK_SAMPLE_COUNT_1_BIT,layout,modules,VulkanPathMode::Blend,&pipeline);
    for (auto shader : modules) if(shader) api.vkDestroyShaderModule(device,shader,nullptr);
    if (result!=VK_SUCCESS) shutdown();
    return result;
}
// Purpose: start painting the one shared layer for this frame (both frames in flight use the same layer).
// Invocation: before the destination render pass, on the single graphics queue. Contract: reuse while an earlier
// submission still samples or writes the layer is ordered on the GPU by this pass's external dependency (2026-12-10):
// its first scope is every command earlier in submission order (Vulkan-Docs renderpass.adoc), write-after-read needs
// only that execution dependency (synchronization.adoc), and Khronos' synchronization example for a render pass that
// re-uses an attachment uses exactly this EXTERNAL->0 form; the map's one stencil image is shared on the same basis.
// The completed serial is therefore no longer a gate here; only destruction (shutdown) waits for the last reader's
// fence. A nested begin or a missing target still rejects before any command.
// Verification: verify_vulkan_fade / verify_vulkan_map repeated frames; Android via the emulator and phone gate.
void VulkanFadeLayer::begin(VkCommandBuffer command,uint64_t,const VkClearColorValue& background) {
    if (!device || !framebuffer || painting) throw std::logic_error("fade_target_not_ready");
    VkClearValue clears[2]{}; clears[0].color = background; clears[1].depthStencil = {1,0};
    VkRenderPassBeginInfo render{}; render.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    render.renderPass = renderPass; render.framebuffer = framebuffer; render.renderArea.extent = {width,height};
    render.clearValueCount = 2; render.pClearValues = clears;
    api.vkCmdBeginRenderPass(command,&render,VK_SUBPASS_CONTENTS_INLINE); painting = true; readable = false;
}
void VulkanFadeLayer::end(VkCommandBuffer command) {
    if (!painting) throw std::logic_error("fade_layer_not_begun");
    api.vkCmdEndRenderPass(command); painting = false; readable = true;
}
// Purpose: reproduce the exact existing sampled-RGB and painted-coverage fade rule.
// Invocation: separate destination pass after end(). Contract: reject feedback, nonfinite
// alpha/scissor errors; use supplied projected scissor and clamp alpha0..1. No depth/stencil
// data is modified. Submission marking remains distinct from command recording.
// Verification: real GLES fade pixels at multiple cameras/alphas and transparent boundaries.
void VulkanFadeLayer::composite(VkCommandBuffer command,VkFramebuffer destination,float alpha,VkRect2D scissor) {
    if (!pipeline || !readable || painting || destination==framebuffer || !std::isfinite(alpha) ||
            scissor.offset.x<0 || scissor.offset.y<0 || !scissor.extent.width || !scissor.extent.height ||
            static_cast<uint64_t>(scissor.offset.x)+scissor.extent.width>width ||
            static_cast<uint64_t>(scissor.offset.y)+scissor.extent.height>height)
        throw std::logic_error("fade_composite_target_or_alpha");
    alpha = std::clamp(alpha,0.f,1.f);
    VkViewport viewport{0,0,static_cast<float>(width),static_cast<float>(height),0,1};
    api.vkCmdSetViewport(command,0,1,&viewport); api.vkCmdSetScissor(command,0,1,&scissor);
    api.vkCmdBindPipeline(command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline);
    api.vkCmdBindDescriptorSets(command,VK_PIPELINE_BIND_POINT_GRAPHICS,layout,0,1,&set,0,nullptr);
    api.vkCmdPushConstants(command,layout,VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(alpha),&alpha);
    api.vkCmdBindVertexBuffers(command,0,1,&cover.buffer,&cover.offset); api.vkCmdDraw(command,6,1,0,0);
}
// Purpose: retain the entire target family until its final reader completes or true device loss.
// Invocation: render-owner retirement/failed initialization. Contract: false does not free any
// resource. Caller still retires ordinary GPU work for synthetic failures on a healthy device.
// Verification: stale serial rejects destruction; host GPU idle precedes failure-scope cleanup.
bool VulkanFadeLayer::shutdown(uint64_t completedSerial,bool deviceLost) {
    if (!deviceLost && completedSerial<lastUse) return false;
    if (pipeline) api.vkDestroyPipeline(device,pipeline,nullptr);
    if (layout) api.vkDestroyPipelineLayout(device,layout,nullptr);
    if (pool) api.vkDestroyDescriptorPool(device,pool,nullptr);
    if (descriptors) api.vkDestroyDescriptorSetLayout(device,descriptors,nullptr);
    if (sampler) api.vkDestroySampler(device,sampler,nullptr);
    if (framebuffer) api.vkDestroyFramebuffer(device,framebuffer,nullptr);
    if (renderPass) api.vkDestroyRenderPass(device,renderPass,nullptr);
    for(auto* item : {&colour,&depth}) {
        if(item->view)api.vkDestroyImageView(device,item->view,nullptr);
        if(item->image)vmaDestroyImage(storage->handle(),item->image,item->allocation);
        *item = {};
    }
    if(storage)storage->destroy(cover);
    device = VK_NULL_HANDLE; storage = nullptr; pipeline = VK_NULL_HANDLE; layout = VK_NULL_HANDLE;
    pool = VK_NULL_HANDLE; set = VK_NULL_HANDLE; descriptors = VK_NULL_HANDLE; sampler = VK_NULL_HANDLE;
    framebuffer = VK_NULL_HANDLE; renderPass = VK_NULL_HANDLE; lastUse = 0; painting = readable = false;
    return true;
}
}
