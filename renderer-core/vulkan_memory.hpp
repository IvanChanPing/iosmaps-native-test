#pragma once

#include "third_party/volk/volk.h"
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#define VMA_VULKAN_VERSION 1001000
#include <vk_mem_alloc.h>
#include <cstdint>
#include <memory>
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
// Paged mode (usePages, map mode only; Claude 2026-12-10): small upload reservations become ranges
// of shared persistently-mapped page buffers managed by a VMA virtual block, so a reservation is CPU
// bookkeeping instead of a driver buffer+bind per path (emulator run 48353755384: 14.0 s of
// vmaCreateBuffer for 541 paths, ~26 ms each). Ranges start on max(16, nonCoherentAtomSize) so a
// flush never touches a neighbour; guards stay 16 bytes before/after each payload. Pages, ranges
// and virtual blocks are render-owner only (VMA: a virtual block is not thread-safe); the fill
// worker only writes its own range and flushes it. Empty pages are freed, keeping one spare.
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
        // Paged reservation: `buffer`/`allocation`/`mapped` belong to the shared page (never freed through
        // this Buffer); the leading guard starts at rangeOffset and offset = rangeOffset + 16. Dedicated
        // buffers keep page null and rangeOffset 0.
        void* page = nullptr;
        VmaVirtualAllocation range = VK_NULL_HANDLE;
        VkDeviceSize rangeOffset = 0;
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
    // Purpose: switch later upload reservations to shared pages of `bytes` (64KiB..8MiB).
    // Invocation: once after initialize, before any reservation (VulkanMapPass::initialize).
    // Contract: larger atom-rounded requests, other usages and host/device allocation pressure
    // fall back to a dedicated buffer. Other page failures propagate unchanged without retry.
    // Verification: paged queue/budget checks plus injected error-result propagation cases.
    VkResult usePages(VkDeviceSize bytes);
    size_t pageCount() const { return pages.size(); }
    size_t rangeCount() const { return ranges; }
    // Offscreen test attachments use this same allocator, never a parallel raw allocator.
    VmaAllocator handle() const { return allocator; }
private:
    struct Page {
        Buffer storage;                 // dedicated page buffer, persistently mapped
        VmaVirtualBlock block = VK_NULL_HANDLE;
        size_t live = 0;
    };
    static constexpr VkBufferUsageFlags pageUsage =
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VmaAllocator allocator = VK_NULL_HANDLE;
    VkDeviceSize atom = 16, pageBytes = 0;
    std::vector<std::unique_ptr<Page>> pages;
    size_t ranges = 0;
    VkResult allocate(VkDeviceSize bytes, VkBufferUsageFlags usage, bool read, Buffer& out);
    VkResult reservePaged(size_t bytes, Buffer& out);
    void dropPage(Page* page);
};
}
