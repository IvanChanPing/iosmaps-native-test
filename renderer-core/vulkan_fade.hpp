#pragma once
#include "vulkan_path.hpp"
#include <algorithm>

namespace iosmaps {
// Purpose: preserve GLES's transparent tile/whole-picture fade layer without a feedback loop.
// Invocation: render owner records this layer before its separate destination render pass,
// then composites it at the shared coordinator's fade alpha. Contract: same VMA allocator,
// queried RGBA8 sampled colour and depth/stencil, nearest/clamped sampling and original
// t.a>0 coverage rule. Colour-write->fragment-read dependency publishes the sampled image.
// Caller holds the existing dispatch lock for setup, marks only successful submission serials,
// and provides authoritative completed serials before target destruction (reuse is GPU-ordered, see begin). Pending readers
// retain all images/pipelines; real device loss uses the caller's separate lost-device path.
// Visual: only painted pixels fade; untouched transparent areas cannot wash out neighbours.
// Verification: real GLES layer/pixel comparisons, repeated frames and fence-reuse guards.
class VulkanFadeLayer {
public:
    VulkanFadeLayer() = default;
    VulkanFadeLayer(const VulkanFadeLayer&) = delete;
    VulkanFadeLayer& operator=(const VulkanFadeLayer&) = delete;
    VkResult initialize(VkPhysicalDevice physical, VkDevice value, VkRenderPass destination,
                        uint32_t width, uint32_t height, VkFormat depthFormat, VulkanMemory& memory);
    void begin(VkCommandBuffer command, uint64_t completedSerial, const VkClearColorValue& background);
    void end(VkCommandBuffer command);
    void composite(VkCommandBuffer command, VkFramebuffer destination, float alpha, VkRect2D scissor);
    void submitted(uint64_t serial) { lastUse = std::max(lastUse,serial); }
    bool shutdown(uint64_t completedSerial = 0, bool deviceLost = false);
    VkRenderPass pass() const { return renderPass; }
private:
    struct Image { VkImage image = VK_NULL_HANDLE; VmaAllocation allocation = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; };
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VulkanMemory* storage = nullptr;
    Image colour, depth;
    VulkanMemory::Buffer cover;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptors = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    uint64_t lastUse = 0;
    bool painting = false, readable = false;
    VkResult image(VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, Image& out);
};
}
