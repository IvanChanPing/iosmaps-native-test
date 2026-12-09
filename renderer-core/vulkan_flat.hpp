#pragma once

#include "vulkan_flat_data.hpp"
#include "vulkan_memory.hpp"
#include <functional>
#include <string>

namespace iosmaps {
// Purpose: first opaque fill/indexed stroke Vulkan pass using exact TilePath payloads.
// Invocation: optional diagnostic session, after hardware/WSI selection; offscreen verifier
// uses the same pipeline/resource owner. Contract: immutable geometry, viewport/camera-only
// push updates. Upload once before first submit; retain until fence-safe shutdown. Pipeline
// compatibility follows the render pass/sample count and is rebuilt only after retirement.
// Validation and errors retain exact VkResults; caller routes failures through WSI fallback.
// Verification: actual Vulkan offscreen images, packed byte/guard copies and GLES comparison.
class VulkanFlatPass {
public:
    explicit VulkanFlatPass(VulkanFlatGeometry value) : geometry(std::move(value)) { geometry.validate(); }
    VkResult initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice device);
    VkResult target(VkRenderPass renderPass, VkSampleCountFlagBits samples);
    void draw(VkCommandBuffer command, uint32_t width, uint32_t height, const VulkanFlatPush& push);
    void releaseTarget();
    void shutdown();
    std::string record() const;
    VulkanMemory& memory() { return storage; }
    const VulkanMemory::Buffer& vertexBuffer() const { return vertices; }
    const VulkanMemory::Buffer& indexBuffer() const { return indices; }
private:
    VulkanFlatGeometry geometry;
    VulkanMemory storage;
    VulkanMemory::Buffer vertices, indices;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkResult firstAllocationFailure = VK_SUCCESS;
};
}
