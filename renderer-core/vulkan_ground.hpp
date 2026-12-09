#pragma once
#include "vulkan_memory.hpp"
#include <atomic>

namespace iosmaps {
// Purpose: upload one canonical MaterialRaster index image without adding another queue or allocator.
// Invocation: render owner reserves; the existing queue's exclusive fill worker writes decoded pixels;
// render owner waits for that job's publication before pin/encode/draw/submitted. One open recording only.
// Contract: immutable R8_UNORM, source row0=north, no resampling or flip; shader applies (x,1-y).
// Worker may call fill only; it must finish before shutdown even on device loss. Pins retain prepared
// draws before submission. Upload/read flags retain recordings until submit or explicit discard.
// Serial fences retain submitted images/staging. Shared VulkanMemory/device outlive this owner.
// Verification: real chapter155 bytes, allocator/extent/fill guards, discard/re-record and fence retirement;
// detailed-pass sampling verifies orientation and indices separately.
class VulkanGroundRaster {
public:
    VulkanGroundRaster() = default;
    VulkanGroundRaster(const VulkanGroundRaster&) = delete;
    VulkanGroundRaster& operator=(const VulkanGroundRaster&) = delete;
    VkResult reserve(VkPhysicalDevice physical, VkDevice device, VulkanMemory& memory, uint32_t width, uint32_t height);
    VkResult fill(const std::vector<uint8_t>& pixels);
    bool published() const { return filled.load(std::memory_order_acquire); }
    void pin();
    void unpin();
    void encodeUploads(VkCommandBuffer command);
    void markRead();
    void submitted(uint64_t serial);
    void discardRecording();
    void collect(uint64_t completedSerial);
    bool shutdown(uint64_t completedSerial, bool deviceLost = false);
    VkImageView view() const { return imageView; }
    uint32_t width() const { return imageWidth; }
    uint32_t height() const { return imageHeight; }
    bool ready() const { return published() && (uploadSerial || uploadRecorded); }
private:
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VulkanMemory* storage = nullptr;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageView imageView = VK_NULL_HANDLE;
    VulkanMemory::Buffer staging;
    uint32_t imageWidth = 0, imageHeight = 0, pins = 0;
    uint64_t uploadSerial = 0, lastUse = 0;
    std::atomic<bool> filled{false};
    bool uploadRecorded = false, readRecorded = false;
};
}
