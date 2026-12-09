// Purpose: exactly one implementation unit for the pinned VMA header.
// Invocation: optional Vulkan library and host verifiers. Contract: volk-only resolution,
// no libvulkan link dependency; third-party header uses the compiler's system include path.
// Verification: strict host compilation and actual mapped-memory tests.
#define VMA_IMPLEMENTATION
#include "vulkan_memory.hpp"
#include <array>
#include <cstring>
#include <chrono>

namespace iosmaps {
namespace {
uint64_t clockNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}
VkResult VulkanMemory::initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice device) {
    if (allocator) return VK_ERROR_INITIALIZATION_FAILED;
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    if (!properties.memoryHeapCount || properties.memoryHeapCount > VK_MAX_MEMORY_HEAPS)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    std::array<VkDeviceSize, VK_MAX_MEMORY_HEAPS> limits{};
    for (uint32_t i = 0; i < properties.memoryHeapCount; ++i) limits[i] = ceiling / properties.memoryHeapCount;
    VmaAllocatorCreateInfo info{};
    info.flags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT;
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
    if (bytes.empty() || bytes.size() > 8 * 1024 * 1024) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult result = allocate(bytes.size() + 32, usage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, out);
    if (result != VK_SUCCESS) return result;
    out.offset = 16;
    auto* mapped = static_cast<uint8_t*>(out.mapped);
    uint64_t started = clockNs();
    std::memset(mapped, 0xa5, 16);
    std::memcpy(mapped + 16, bytes.data(), bytes.size());
    std::memset(mapped + 16 + bytes.size(), 0xa5, 16);
    out.fillNs = clockNs() - started; started = clockNs();
    result = vmaFlushAllocation(allocator, out.allocation, 0, out.size);
    out.flushNs = clockNs() - started;
    if (result != VK_SUCCESS) destroy(out);
    return result;
}
VkResult VulkanMemory::readback(VkDeviceSize bytes, Buffer& out) {
    return allocate(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, out);
}
VkResult VulkanMemory::invalidate(const Buffer& buffer) {
    return vmaInvalidateAllocation(allocator, buffer.allocation, 0, buffer.size);
}
void VulkanMemory::destroy(Buffer& buffer) {
    if (buffer.buffer) vmaDestroyBuffer(allocator, buffer.buffer, buffer.allocation);
    buffer = {};
}
VkDeviceSize VulkanMemory::committed() const {
    if (!allocator) return 0;
    VmaTotalStatistics stats{}; vmaCalculateStatistics(allocator, &stats);
    return stats.total.statistics.blockBytes;
}
void VulkanMemory::shutdown() {
    if (allocator) vmaDestroyAllocator(allocator);
    allocator = VK_NULL_HANDLE;
}
}
