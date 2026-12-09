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
// second allocator. Invocation: render-owner reservations and exclusive mapped-fill worker.
// Contract: one allocator/device, Vulkan1.1 volk import, sum of hard heap quotas equals
// the configured total (32MiB by default); unused shares cannot move between heaps.
// Uploads prefer device-local HOST_VISIBLE memory but do not require combined flags.
// VMA uses its default internal allocator synchronization and rounds noncoherent flushes.
// One allocation has only one host accessor until CPU publication. Guards are stored bytes,
// payload offset16. No free or allocator shutdown until writers and GPU readers retire.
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
    // total: combined VMA committed-block ceiling, partitioned across the device's heaps.
    // The legacy split parameter is retained for existing callers; both values now enforce
    // the same combined ceiling. Images allocated through handle() are included; device
    // memory outside this allocator (including swapchain storage) is not included.
    VkResult initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice device, VkDeviceSize total = ceiling,
                        bool split = true);
    VkResult upload(const std::vector<uint8_t>& bytes, VkBufferUsageFlags usage, Buffer& out);
    // Purpose: reserve before asynchronous publication, preserving the original allocator.
    // Invocation: render-owner admission then one exclusive worker fill. Contract: reserve
    // changes no payload bytes; fill requires exact size and flushes before publication.
    // Verification: async cancellation, actual byte/guard copies and physical ceiling checks.
    VkResult reserveUpload(size_t bytes, VkBufferUsageFlags usage, Buffer& out);
    VkResult fillUpload(const std::vector<uint8_t>& bytes, Buffer& out);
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
