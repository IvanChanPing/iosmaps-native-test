// Purpose: exactly one implementation unit for the pinned VMA header.
// Invocation: optional Vulkan library and host verifiers. Contract: volk-only resolution,
// no libvulkan link dependency; third-party header uses the compiler's system include path.
// Verification: strict host compilation and actual mapped-memory tests.
#define VMA_IMPLEMENTATION
#include "vulkan_memory.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <chrono>

namespace iosmaps {
namespace {
uint64_t clockNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}
VkResult VulkanMemory::initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice device, VkDeviceSize total,
        bool /* split */) {
    if (allocator || !total) return VK_ERROR_INITIALIZATION_FAILED;
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    if (!properties.memoryHeapCount || properties.memoryHeapCount > VK_MAX_MEMORY_HEAPS)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    VkPhysicalDeviceProperties device_properties{};
    vkGetPhysicalDeviceProperties(physical, &device_properties);
    // Paged ranges start on this boundary so a non-coherent flush never reaches a neighbour (VMA asserts pow2).
    atom = std::max<VkDeviceSize>(16, device_properties.limits.nonCoherentAtomSize);
    std::array<VkDeviceSize, VK_MAX_MEMORY_HEAPS> limits{};
    // Purpose: enforce one combined committed-block ceiling before any driver allocation.
    // Invocation: every allocator, including map mode's legacy split=false call.
    // Contract: VMA atomically reserves actual block bytes against each heap quota; their
    // sum is exactly total. Buffers and images using handle() share these same quotas.
    // Quotas are fixed: unused capacity on another heap is not borrowed. This bounds VMA
    // device-memory blocks, not swapchain/driver allocations outside this allocator.
    // Verification: verify_vulkan_memory_budget exercises real allocation failure/recovery
    // and checks the reported heap quotas, committed bytes and retained geometry guards.
    for (uint32_t i = 0; i < properties.memoryHeapCount; ++i)
        limits[i] = total / properties.memoryHeapCount + (i < total % properties.memoryHeapCount ? 1 : 0);
    VmaAllocatorCreateInfo info{};
    info.flags = 0; // Default VMA synchronization permits disjoint worker/render allocations.
    info.instance = instance; info.physicalDevice = physical; info.device = device;
    info.vulkanApiVersion = VK_API_VERSION_1_1;
    info.preferredLargeHeapBlockSize = 4 * 1024 * 1024;
    info.pHeapSizeLimit = limits.data();
    VmaVulkanFunctions functions{};
    VkResult result = vmaImportVulkanFunctionsFromVolk(&info, &functions);
    if (result != VK_SUCCESS) return result;
    info.pVulkanFunctions = &functions;
    return vmaCreateAllocator(&info, &allocator);
}
VkResult VulkanMemory::allocate(VkDeviceSize bytes, VkBufferUsageFlags usage, bool read, Buffer& out) {
    if (!allocator || out.buffer || !bytes || bytes > 8 * 1024 * 1024 + 32) return VK_ERROR_INITIALIZATION_FAILED;
    VkBufferCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = bytes; info.usage = usage; info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo allocation{};
    allocation.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | (read ?
        VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    allocation.usage = read ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    allocation.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    VmaAllocationInfo mapped{};
    uint64_t started = clockNs();
    VkResult result = vmaCreateBuffer(allocator, &info, &allocation, &out.buffer, &out.allocation, &mapped);
    out.allocationNs = clockNs() - started;
    if (result != VK_SUCCESS) return result;
    out.size = bytes; out.mapped = mapped.pMappedData;
    vmaGetAllocationMemoryProperties(allocator, out.allocation, &out.flags);
    if (!out.mapped || !(out.flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
        destroy(out); return VK_ERROR_MEMORY_MAP_FAILED;
    }
    return VK_SUCCESS;
}
VkResult VulkanMemory::upload(const std::vector<uint8_t>& bytes, VkBufferUsageFlags usage, Buffer& out) {
    VkResult result = reserveUpload(bytes.size(), usage, out);
    if (result != VK_SUCCESS) return result;
    result = fillUpload(bytes, out);
    if (result != VK_SUCCESS) destroy(out);
    return result;
}
VkResult VulkanMemory::reserveUpload(size_t bytes, VkBufferUsageFlags usage, Buffer& out) {
    if (!bytes || bytes > 8 * 1024 * 1024) return VK_ERROR_INITIALIZATION_FAILED;
    // Purpose: preserve fatal page-allocation results instead of replacing them with a retry.
    // Invocation: queue/flat upload reservation on the render owner. Contract: only host/device
    // memory pressure permits a smaller dedicated allocation. An atom-rounded range too large
    // for a page goes directly to dedicated storage; it is not an allocation failure. If both
    // attempts fail from pressure, preserve the first result; a later fatal error takes priority.
    // Verification: injected dispatch-result regression plus real paged/dedicated budget checks.
    auto pressure = [](VkResult result) {
        return result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY;
    };
    VkResult pageResult = VK_SUCCESS;
    if (pageBytes && !out.buffer && !((usage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT) & ~pageUsage) &&
            ((static_cast<VkDeviceSize>(bytes) + 32 + atom - 1) & ~(atom - 1)) <= pageBytes) {
        pageResult = reservePaged(bytes, out);
        if (pageResult == VK_SUCCESS || !pressure(pageResult)) return pageResult;
    }
    VkResult result = allocate(bytes + 32, usage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, out);
    if (result != VK_SUCCESS) return pageResult != VK_SUCCESS && pressure(result) ? pageResult : result;
    out.offset = 16;
    return VK_SUCCESS;
}
VkResult VulkanMemory::fillUpload(const std::vector<uint8_t>& bytes, Buffer& out) {
    if (!out.buffer || !out.mapped || out.size != bytes.size()+32 || out.offset != out.rangeOffset+16)
        return VK_ERROR_INITIALIZATION_FAILED;
    auto* mapped = static_cast<uint8_t*>(out.mapped) + out.rangeOffset;
    uint64_t started = clockNs();
    std::memset(mapped, 0xa5, 16);
    std::memcpy(mapped + 16, bytes.data(), bytes.size());
    std::memset(mapped + 16 + bytes.size(), 0xa5, 16);
    out.fillNs = clockNs() - started; started = clockNs();
    // Offset is relative to the allocation (the page for paged ranges); VMA rounds to the atom inside it.
    VkResult result = vmaFlushAllocation(allocator, out.allocation, out.rangeOffset, out.size);
    out.flushNs = clockNs() - started;
    return result;
}
VkResult VulkanMemory::readback(VkDeviceSize bytes, Buffer& out) {
    return allocate(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, out);
}
VkResult VulkanMemory::invalidate(const Buffer& buffer) {
    return vmaInvalidateAllocation(allocator, buffer.allocation, 0, buffer.size);
}
void VulkanMemory::destroy(Buffer& buffer) {
    if (buffer.page) {
        auto* page = static_cast<Page*>(buffer.page);
        vmaVirtualFree(page->block, buffer.range);
        --page->live; --ranges;
        buffer = {};
        if (!page->live) dropPage(page);
        return;
    }
    if (buffer.buffer) vmaDestroyBuffer(allocator, buffer.buffer, buffer.allocation);
    buffer = {};
}
VkResult VulkanMemory::usePages(VkDeviceSize bytes) {
    if (!allocator || pageBytes || !pages.empty() || bytes < 64 * 1024 || bytes > 8 * 1024 * 1024 || (atom & (atom - 1)))
        return VK_ERROR_INITIALIZATION_FAILED;
    pageBytes = bytes;
    return VK_SUCCESS;
}
// Purpose: one upload reservation as a range of a shared page (first page with room, else a new page).
// Invocation: reserveUpload on the render owner only. Contract: failure leaves `out` empty and no new
// page. Only pressure results permit the caller's dedicated fallback; allocationNs covers search + page creation.
VkResult VulkanMemory::reservePaged(size_t bytes, Buffer& out) {
    uint64_t started = clockNs();
    VmaVirtualAllocationCreateInfo info{};
    info.size = (static_cast<VkDeviceSize>(bytes) + 32 + atom - 1) & ~(atom - 1);
    info.alignment = atom;
    if (info.size > pageBytes) return VK_ERROR_INITIALIZATION_FAILED;
    Page* chosen = nullptr; VmaVirtualAllocation range = VK_NULL_HANDLE; VkDeviceSize at = 0;
    for (auto& page : pages)
        if (vmaVirtualAllocate(page->block, &info, &range, &at) == VK_SUCCESS) { chosen = page.get(); break; }
    if (!chosen) {
        std::unique_ptr<Page> page;
        try { page = std::make_unique<Page>(); } catch (const std::bad_alloc&) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
        VkResult result = allocate(pageBytes, pageUsage, false, page->storage);
        if (result != VK_SUCCESS) return result;
        VmaVirtualBlockCreateInfo block{}; block.size = pageBytes;
        result = vmaCreateVirtualBlock(&block, &page->block);
        if (result == VK_SUCCESS) result = vmaVirtualAllocate(page->block, &info, &range, &at);
        if (result == VK_SUCCESS) {
            try { pages.push_back(std::move(page)); chosen = pages.back().get(); }
            catch (const std::bad_alloc&) { vmaVirtualFree(page->block, range); result = VK_ERROR_OUT_OF_HOST_MEMORY; }
        }
        if (result != VK_SUCCESS) {
            if (page->block) vmaDestroyVirtualBlock(page->block);
            destroy(page->storage);
            return result;
        }
    }
    out = {};
    out.buffer = chosen->storage.buffer; out.allocation = chosen->storage.allocation; out.mapped = chosen->storage.mapped;
    out.flags = chosen->storage.flags; out.size = bytes + 32; out.rangeOffset = at; out.offset = at + 16;
    out.page = chosen; out.range = range; ++chosen->live; ++ranges;
    out.allocationNs = clockNs() - started;
    return VK_SUCCESS;
}
// Purpose: return an empty page's memory unless it is the only empty one (kept to avoid churn).
// Invocation: destroy() after a page's last range was freed. Contract: no reader/writer holds a
// range of an empty page; erase only moves owning pointers, so live Buffers keep valid page pointers.
void VulkanMemory::dropPage(Page* page) {
    for (auto& other : pages) if (other.get() != page && !other->live) {
        vmaDestroyVirtualBlock(page->block); page->block = VK_NULL_HANDLE;
        destroy(page->storage);
        for (auto it = pages.begin(); it != pages.end(); ++it) if (it->get() == page) { pages.erase(it); break; }
        return;
    }
}
VkDeviceSize VulkanMemory::committed() const {
    if (!allocator) return 0;
    VmaTotalStatistics stats{}; vmaCalculateStatistics(allocator, &stats);
    return stats.total.statistics.blockBytes;
}
void VulkanMemory::shutdown() {
    // Callers retire every range first (queue shutdown, cover release); pages go before the allocator.
    for (auto& page : pages) { if (page->block) vmaDestroyVirtualBlock(page->block); destroy(page->storage); }
    pages.clear(); ranges = 0; pageBytes = 0;
    if (allocator) vmaDestroyAllocator(allocator);
    allocator = VK_NULL_HANDLE;
}
}
