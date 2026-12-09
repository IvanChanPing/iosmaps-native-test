#include "vulkan_flat.hpp"
#include "vulkan_path_pipeline.hpp"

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
    VkResult supported = validate_compact_path_formats(physical);
    if (supported != VK_SUCCESS) return supported;
    // Purpose: one memory-pressure retry at the same physical ceiling, before any submit.
    // Invocation: initial immutable destination reservation. Contract: trim all unreferenced buffers
    // and VMA blocks before retry; other errors do not masquerade as pressure. Preserve the
    // original reservation failure even if the second attempt reports another failure.
    // Verification: actual physical byte statistics; failure injection is the later recovery gate.
    for (int attempt = 0; attempt < 2; ++attempt) {
        VkResult result = storage.initialize(instance, physical, device);
        if (result == VK_SUCCESS) result = storage.reserveUpload(vertexBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, vertices);
        if (result == VK_SUCCESS && !geometry.indices.empty())
            result = storage.reserveUpload(indexBytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indices);
        if (result == VK_SUCCESS) {
            // Purpose: write only fresh disjoint mapped destinations off the render owner.
            // Invocation: one <=8MiB job after successful reservation. Contract: no queue,
            // command pool, Buffer observation or reuse until future publication. Release
            // temporary native source vectors on this worker before publishing completion.
            // Verification: held cancellation/publication tests and real GPU byte/guard images.
            return preparation.start(vertexBytes+indexBytes, [this, source = std::move(geometry)](const std::atomic<bool>& cancelled) mutable {
                VkResult filled = VK_SUCCESS;
                if (!cancelled.load()) filled = storage.fillUpload(source.vertices, vertices);
                if (filled == VK_SUCCESS && !source.indices.empty() && !cancelled.load())
                    filled = storage.fillUpload(source.indices, indices);
                std::vector<uint8_t>().swap(source.vertices); std::vector<uint8_t>().swap(source.indices);
                return filled;
            });
        }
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
        result = create_path_pipeline(api,device,renderPass,samples,layout,modules,VulkanPathMode::Opaque,&pipeline);
    }
    for (VkShaderModule shader : modules) if (shader) api.vkDestroyShaderModule(device, shader, nullptr);
    if (result != VK_SUCCESS) releaseTarget();
    return result;
}
void VulkanFlatPass::draw(VkCommandBuffer command, uint32_t width, uint32_t height, const VulkanFlatPush& push) {
    if (!pipeline || !preparation.published()) throw std::logic_error("flat_pipeline_or_publication_unavailable");
    VkViewport viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    VkRect2D scissor{{0, 0}, {width, height}};
    api.vkCmdSetViewport(command, 0, 1, &viewport); api.vkCmdSetScissor(command, 0, 1, &scissor);
    api.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    api.vkCmdPushConstants(command, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    api.vkCmdBindVertexBuffers(command, 0, 1, &vertices.buffer, &vertices.offset);
    if (indices.buffer) {
        api.vkCmdBindIndexBuffer(command, indices.buffer, indices.offset, indexWide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        api.vkCmdDrawIndexed(command, drawCount, 1, 0, 0, 0);
    } else api.vkCmdDraw(command, drawCount, 1, 0, 0);
}
void VulkanFlatPass::releaseTarget() {
    if (pipeline) api.vkDestroyPipeline(device, pipeline, nullptr);
    if (layout) api.vkDestroyPipelineLayout(device, layout, nullptr);
    pipeline = VK_NULL_HANDLE; layout = VK_NULL_HANDLE;
}
void VulkanFlatPass::shutdown() {
    if (!cancelPreparation()) throw std::logic_error("flat_writer_not_retired");
    releaseTarget(); storage.destroy(indices); storage.destroy(vertices); storage.shutdown(); device = VK_NULL_HANDLE;
}
std::string VulkanFlatPass::record() const {
    if (!preparation.published()) throw std::logic_error("flat_preparation_not_published");
    return "vk.upload mapped_copied_bytes=" + std::to_string(vertexBytes + indexBytes) +
        " produced_direct=0 staged=0 vertex_flags=" + std::to_string(vertices.flags) +
        " index_flags=" + std::to_string(indices.flags) + " geometry_committed=" + std::to_string(storage.committed()) +
        " allocation_us=" + std::to_string((vertices.allocationNs+indices.allocationNs)/1000) +
        " fill_us=" + std::to_string((vertices.fillNs+indices.fillNs)/1000) +
        " flush_us=" + std::to_string((vertices.flushNs+indices.flushNs)/1000) +
        " count=" + std::to_string(drawCount) + " index_bits=" + (indices.buffer ? indexWide ? "32" : "16" : "0") +
        " first_allocation_result=" + std::to_string(firstAllocationFailure);
}
}
