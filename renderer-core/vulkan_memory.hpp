#pragma once

#include "third_party/volk/volk.h"
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#define VMA_VULKAN_VERSION 1001000
#include <vk_mem_alloc.h>
#include <cstdint>
#include <vector>

namespace iosmaps {
// Purpose: use pinned VMA for bounded, mapped immutable diagnostic geometry, not a
// second allocator. Invocation: VulkanFlatPass on its serial native render owner.
// Contract: one allocator/device, Vulkan1.1 volk import, sum of hard heap limits <=32MiB.
// Uploads prefer device-local HOST_VISIBLE memory but do not require combined flags.
// VMA rounds noncoherent flushes. Buffer guards are real stored bytes, payload offset16.
// No free or allocator shutdown until the caller proves completed readers/device loss.
// Verification: real Vulkan buffer-copy/readback, guard and heap-statistics checks.
class VulkanMemory {
public:
    static constexpr VkDeviceSize ceiling = 32 * 1024 * 1024;
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        void* mapped = nullptr;
        VkDeviceSize size = 0, offset = 0;
        VkMemoryPropertyFlags flags = 0;
        // CPU elapsed intervals: VMA create/bind/map, payload+guard fill, cache flush.
        uint64_t allocationNs = 0, fillNs = 0, flushNs = 0;
    };
    VkResult initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice device);
    VkResult upload(const std::vector<uint8_t>& bytes, VkBufferUsageFlags usage, Buffer& out);
    VkResult readback(VkDeviceSize bytes, Buffer& out);
    VkResult invalidate(const Buffer& buffer);
    void destroy(Buffer& buffer);
    void shutdown();
    VkDeviceSize committed() const;
    // Offscreen test attachments use this same allocator, never a parallel raw allocator.
    VmaAllocator handle() const { return allocator; }
private:
    VmaAllocator allocator = VK_NULL_HANDLE;
    VkResult allocate(VkDeviceSize bytes, VkBufferUsageFlags usage, bool read, Buffer& out);
};
}
