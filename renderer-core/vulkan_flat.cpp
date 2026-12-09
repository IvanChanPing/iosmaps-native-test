#include "vulkan_flat.hpp"

namespace iosmaps {
namespace {
const uint32_t vertexShader[] =
#include "flat.vert.inc"
;
const uint32_t fragmentShader[] =
#include "flat.frag.inc"
;
}
VkResult VulkanFlatPass::initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice value) {
    if (device) return VK_ERROR_INITIALIZATION_FAILED;
    device = value; volkLoadDeviceTable(&api, device);
    for (VkFormat format : {VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8_UINT}) {
        VkFormatProperties properties{}; vkGetPhysicalDeviceFormatProperties(physical, format, &properties);
        if (!(properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    // Purpose: one memory-pressure retry at the same physical ceiling, before any submit.
    // Invocation: initial immutable geometry upload. Contract: trim all unreferenced buffers
    // and VMA blocks before retry; other errors do not masquerade as pressure. Preserve the
    // original reservation failure even if the second attempt reports another failure.
    // Verification: actual physical byte statistics; failure injection is the later recovery gate.
    for (int attempt = 0; attempt < 2; ++attempt) {
        VkResult result = storage.initialize(instance, physical, device);
        if (result == VK_SUCCESS) result = storage.upload(geometry.vertices, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, vertices);
        if (result == VK_SUCCESS && !geometry.indices.empty())
            result = storage.upload(geometry.indices, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indices);
        if (result == VK_SUCCESS) return VK_SUCCESS;
        storage.destroy(indices); storage.destroy(vertices); storage.shutdown();
        bool pressure = result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY;
        if (!pressure) return firstAllocationFailure == VK_SUCCESS ? result : firstAllocationFailure;
        if (firstAllocationFailure == VK_SUCCESS) firstAllocationFailure = result;
    }
    return firstAllocationFailure;
}
VkResult VulkanFlatPass::target(VkRenderPass renderPass, VkSampleCountFlagBits samples) {
    if (!device || !vertices.buffer || pipeline || layout) return VK_ERROR_INITIALIZATION_FAILED;
    VkShaderModule modules[2]{};
    VkShaderModuleCreateInfo module{}; module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    module.codeSize = sizeof(vertexShader); module.pCode = vertexShader;
    VkResult result = api.vkCreateShaderModule(device, &module, nullptr, &modules[0]);
    if (result == VK_SUCCESS) {
        module.codeSize = sizeof(fragmentShader); module.pCode = fragmentShader;
        result = api.vkCreateShaderModule(device, &module, nullptr, &modules[1]);
    }
    VkPushConstantRange range{}; range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    range.size = sizeof(VulkanFlatPush);
    VkPipelineLayoutCreateInfo layoutInfo{}; layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.pushConstantRangeCount = 1; layoutInfo.pPushConstantRanges = &range;
    if (result == VK_SUCCESS) result = api.vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout);
    if (result == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stages[2]{};
        for (int i = 0; i < 2; ++i) {
            stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[i].stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[i].module = modules[i]; stages[i].pName = "main";
        }
        VkVertexInputBindingDescription binding{0, 12, VK_VERTEX_INPUT_RATE_VERTEX};
        VkVertexInputAttributeDescription attributes[] = {
            {0, 0, VK_FORMAT_R32G32_SFLOAT, 0}, {1, 0, VK_FORMAT_R8G8_SNORM, 8}, {2, 0, VK_FORMAT_R8_UINT, 10}};
        VkPipelineVertexInputStateCreateInfo input{}; input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        input.vertexBindingDescriptionCount = 1; input.pVertexBindingDescriptions = &binding;
        input.vertexAttributeDescriptionCount = 3; input.pVertexAttributeDescriptions = attributes;
        VkPipelineInputAssemblyStateCreateInfo assembly{}; assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport{}; viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewport.viewportCount = 1; viewport.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster{}; raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.polygonMode = VK_POLYGON_MODE_FILL; raster.cullMode = VK_CULL_MODE_NONE;
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; raster.lineWidth = 1.f;
        VkPipelineMultisampleStateCreateInfo multisample{}; multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = samples;
        VkPipelineDepthStencilStateCreateInfo depth{}; depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        VkPipelineColorBlendAttachmentState attachment{}; attachment.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo blend{}; blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        blend.attachmentCount = 1; blend.pAttachments = &attachment;
        VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamic{}; dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dynamic.dynamicStateCount = 2; dynamic.pDynamicStates = states;
        VkGraphicsPipelineCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        info.stageCount = 2; info.pStages = stages; info.pVertexInputState = &input; info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport; info.pRasterizationState = &raster; info.pMultisampleState = &multisample;
        info.pDepthStencilState = &depth; info.pColorBlendState = &blend; info.pDynamicState = &dynamic;
        info.layout = layout; info.renderPass = renderPass;
        result = api.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    }
    for (VkShaderModule shader : modules) if (shader) api.vkDestroyShaderModule(device, shader, nullptr);
    if (result != VK_SUCCESS) releaseTarget();
    return result;
}
void VulkanFlatPass::draw(VkCommandBuffer command, uint32_t width, uint32_t height, const VulkanFlatPush& push) {
    if (!pipeline) throw std::logic_error("flat_pipeline_unavailable");
    VkViewport viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    VkRect2D scissor{{0, 0}, {width, height}};
    api.vkCmdSetViewport(command, 0, 1, &viewport); api.vkCmdSetScissor(command, 0, 1, &scissor);
    api.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    api.vkCmdPushConstants(command, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    api.vkCmdBindVertexBuffers(command, 0, 1, &vertices.buffer, &vertices.offset);
    if (indices.buffer) {
        api.vkCmdBindIndexBuffer(command, indices.buffer, indices.offset, geometry.wide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        api.vkCmdDrawIndexed(command, geometry.count(), 1, 0, 0, 0);
    } else api.vkCmdDraw(command, geometry.count(), 1, 0, 0);
}
void VulkanFlatPass::releaseTarget() {
    if (pipeline) api.vkDestroyPipeline(device, pipeline, nullptr);
    if (layout) api.vkDestroyPipelineLayout(device, layout, nullptr);
    pipeline = VK_NULL_HANDLE; layout = VK_NULL_HANDLE;
}
void VulkanFlatPass::shutdown() {
    releaseTarget(); storage.destroy(indices); storage.destroy(vertices); storage.shutdown(); device = VK_NULL_HANDLE;
}
std::string VulkanFlatPass::record() const {
    return "vk.upload mapped_copied_bytes=" + std::to_string(geometry.vertices.size() + geometry.indices.size()) +
        " produced_direct=0 staged=0 vertex_flags=" + std::to_string(vertices.flags) +
        " index_flags=" + std::to_string(indices.flags) + " geometry_committed=" + std::to_string(storage.committed()) +
        " allocation_us=" + std::to_string((vertices.allocationNs+indices.allocationNs)/1000) +
        " fill_us=" + std::to_string((vertices.fillNs+indices.fillNs)/1000) +
        " flush_us=" + std::to_string((vertices.flushNs+indices.flushNs)/1000) +
        " count=" + std::to_string(geometry.count()) + " index_bits=" + (indices.buffer ? geometry.wide ? "32" : "16" : "0") +
        " first_allocation_result=" + std::to_string(firstAllocationFailure);
}
}
