#pragma once
#include "third_party/volk/volk.h"
#include <initializer_list>

namespace iosmaps {
enum class VulkanPathMode { Opaque, Blend, Winding, Union, Cover };
// Purpose: one canonical capability gate before either compact-path pipeline family.
// Invocation: physical-device initialization under the caller's dispatch lock. Contract:
// all three exact typed vertex formats must support vertex-buffer usage; reject before
// pipeline creation, rather than relying on a driver/validation error from an invalid format.
// Verification: original opaque gate moved unchanged and real path-family host initialization.
inline VkResult validate_compact_path_formats(VkPhysicalDevice physical) {
    if (!physical) return VK_ERROR_INITIALIZATION_FAILED;
    for (VkFormat format : {VK_FORMAT_R32G32_SFLOAT,VK_FORMAT_R8G8_SNORM,VK_FORMAT_R8_UINT}) {
        VkFormatProperties properties{}; vkGetPhysicalDeviceFormatProperties(physical,format,&properties);
        if (!(properties.bufferFeatures&VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    return VK_SUCCESS;
}
// Purpose: one canonical compact-path vertex/raster pipeline definition for flat and stencil.
// Invocation: opaque diagnostic and complete2D path-family pipeline creation.
// Contract: preserve stride12 and original three formats, no cull/depth, dynamic viewport/scissor,
// traditional Vulkan1.1 render pass. Winding/union write only stencil; cover tests nonzero and
// zeros all outcomes. Straight-alpha factors match GLES for both RGB and alpha, including its
// source-alpha factor on alpha. Caller owns modules/layout/render-pass compatibility and cleanup.
// Verification: unchanged opaque432-case regression and actual stencil/translucent image tests.
inline VkResult create_path_pipeline(const VolkDeviceTable& api, VkDevice device, VkRenderPass renderPass,
        VkSampleCountFlagBits samples, VkPipelineLayout layout, const VkShaderModule* modules,
        VulkanPathMode mode, VkPipeline* pipeline) {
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
    if (mode == VulkanPathMode::Winding || mode == VulkanPathMode::Union || mode == VulkanPathMode::Cover) {
        depth.stencilTestEnable = VK_TRUE;
        depth.front.compareMask = depth.front.writeMask = 0xff;
        depth.front.reference = 1; depth.front.compareOp = VK_COMPARE_OP_ALWAYS;
        depth.front.failOp = depth.front.depthFailOp = VK_STENCIL_OP_KEEP;
        depth.front.passOp = mode == VulkanPathMode::Union ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_INCREMENT_AND_WRAP;
        depth.back = depth.front;
        if (mode == VulkanPathMode::Winding) depth.back.passOp = VK_STENCIL_OP_DECREMENT_AND_WRAP;
        if (mode == VulkanPathMode::Cover) {
            depth.front.reference = 0; depth.front.compareOp = VK_COMPARE_OP_NOT_EQUAL;
            depth.front.failOp = depth.front.passOp = depth.front.depthFailOp = VK_STENCIL_OP_ZERO;
            depth.back = depth.front;
        } else attachment.colorWriteMask = 0;
    }
    if (mode == VulkanPathMode::Blend || mode == VulkanPathMode::Cover) {
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        attachment.colorBlendOp = attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    }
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
    return api.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, pipeline);
}
}
