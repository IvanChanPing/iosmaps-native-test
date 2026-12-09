#pragma once
#include "davinci_lighting.hpp"
#include "vulkan_memory.hpp"
#include <array>

namespace iosmaps {
// Purpose: one canonical Vulkan implementation of the existing DaVinci sky cube and frame lighting.
// Invocation: building and detailed passes, each using its own instance and the same bounded allocator.
// Contract: descriptor set0 binding0=cube and binding1=80-byte std140 lighting; two immutable-per-submit
// frame slots. Prepare before recording, encode outside the render pass, submitted only after success,
// collect after observed fences. Discard abandoned command buffers before discardRecording/shutdown.
// No rendering, pipeline ownership, submission or waits here. Callers own pipeline/geometry lifetimes.
// Verification: the unchanged building and map-building host regression suites exercise this owner.
class VulkanDaVinciLighting {
public:
    VulkanDaVinciLighting() = default;
    VulkanDaVinciLighting(const VulkanDaVinciLighting&) = delete;
    VulkanDaVinciLighting& operator=(const VulkanDaVinciLighting&) = delete;
    VkResult initialize(VkPhysicalDevice physical, VkDevice device, VulkanMemory& memory);
    VkResult prepareFrame(uint32_t slot, uint64_t completedSerial, const DaVinciLighting& light);
    void encodeUploads(VkCommandBuffer command);
    void submitted(uint32_t slot, uint64_t serial);
    void discardRecording() { uploadRecorded = false; }
    void collect(uint64_t completedSerial);
    bool shutdown(uint64_t completedSerial, bool deviceLost = false);
    VkDescriptorSetLayout descriptorLayout() const { return descriptors; }
    bool ready(uint32_t slot) const {
        return slot < frames.size() && frames[slot].prepared && (uploadSerial || uploadRecorded);
    }
    VkDescriptorSet descriptor(uint32_t slot) const { return frames.at(slot).set; }
    float aoRadius(uint32_t slot) const { return frames.at(slot).aoRadius; }
    bool groundRelative(uint32_t slot) const { return frames.at(slot).groundRelative; }
private:
    struct Frame {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        void* mapped = nullptr;
        VkDescriptorSet set = VK_NULL_HANDLE;
        uint64_t lastUse = 0;
        bool prepared = false, groundRelative = false;
        float aoRadius = 0; // fallback only; per-tile values travel in immutable draw push constants
    };
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VulkanMemory* storage = nullptr;
    std::array<Frame, 2> frames{};
    VkImage cube = VK_NULL_HANDLE;
    VmaAllocation cubeAllocation = VK_NULL_HANDLE;
    VkImageView cubeView = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VulkanMemory::Buffer staging;
    VkDescriptorSetLayout descriptors = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    uint64_t uploadSerial = 0, lastUse = 0;
    bool uploadRecorded = false;
};
}
