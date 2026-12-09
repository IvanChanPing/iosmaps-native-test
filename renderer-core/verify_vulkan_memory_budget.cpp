// Reuse the flat verifier's real Target without importing unused path comparison helpers.
#define main verify_opaque_flat_entry
#include "verify_vulkan_flat.cpp"
#undef main

namespace {
// Purpose: retain the real device until every test allocation is released, including failures.
// Invocation: each budget case below. Contract: isolated host test only; no application waits
// or fake allocation results. Verification: scope exit destroys buffers/image before allocator.
struct BudgetScope {
    VulkanMemory memory;
    std::vector<VulkanMemory::Buffer> buffers;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation imageAllocation = VK_NULL_HANDLE;
    ~BudgetScope() {
        for (auto& buffer : buffers) memory.destroy(buffer);
        if (image) vmaDestroyImage(memory.handle(), image, imageAllocation);
        memory.shutdown();
    }
};
}

// Purpose: verify the combined VMA ceiling with actual driver allocations and captured map bytes.
// Invocation: verify_vulkan_memory_budget <existing real-flat fixture directory>.
// Contract: reuse the existing Vulkan Target; test both legacy bool modes with a deliberately
// small 2MiB test ceiling to reach real allocation pressure without exhausting the host.
// Check every reported heap quota, image+buffer committed total, unchanged payload/guards after
// refusal and successful allocation after release. No synthetic geometry or mocked GPU is used.
// Verification: this checks the available host topology, not an unobserved multi-heap device.
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        std::string prefix = std::string(argv[1]) + "/stroke";
        VulkanFlatGeometry geometry{read(prefix + ".vertices"), read(prefix + ".indices16"), false, true};
        Target target; target.initialize(geometry);
        VkPhysicalDeviceMemoryProperties actual{};
        vkGetPhysicalDeviceMemoryProperties(target.physical, &actual);
        constexpr VkDeviceSize limit = 2ull << 20;
        size_t refusals = 0, uploads = 0, pagedUploads = 0;
        for (int mode = 0; mode < 4; ++mode) {
            bool legacySplit = mode & 1, paged = mode & 2;   // paged: map mode's shared-page ranges
            BudgetScope scope;
            check(scope.memory.initialize(target.instance, target.physical, target.device, limit, legacySplit), "budget_init");
            if (paged) check(scope.memory.usePages(128 * 1024), "budget_pages");
            const VkPhysicalDeviceMemoryProperties* reported = nullptr;
            vmaGetMemoryProperties(scope.memory.handle(), &reported);
            require(reported->memoryHeapCount == actual.memoryHeapCount, "heap_count_changed");
            VkDeviceSize sum = 0;
            for (uint32_t i = 0; i < actual.memoryHeapCount; ++i) {
                VkDeviceSize quota = limit / actual.memoryHeapCount + (i < limit % actual.memoryHeapCount ? 1 : 0);
                require(reported->memoryHeaps[i].size == std::min(actual.memoryHeaps[i].size, quota), "heap_quota_mismatch");
                sum += reported->memoryHeaps[i].size;
            }
            require(sum <= limit, "heap_quotas_exceed_total");
            VkImageCreateInfo image{}; image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            image.imageType = VK_IMAGE_TYPE_2D; image.format = VK_FORMAT_R8G8B8A8_UNORM;
            image.extent = {size, size, 1}; image.mipLevels = image.arrayLayers = 1;
            image.samples = VK_SAMPLE_COUNT_1_BIT; image.tiling = VK_IMAGE_TILING_OPTIMAL;
            image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VmaAllocationCreateInfo allocation{}; allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            check(vmaCreateImage(scope.memory.handle(), &image, &allocation, &scope.image, &scope.imageAllocation, nullptr), "budget_image");
            bool refused = false;
            // Each successful allocation owns at least this many payload+guard bytes. One
            // more than this arithmetic bound must be refused; no unbounded stress loop.
            size_t maximum = static_cast<size_t>(limit / (geometry.vertices.size() + 32)) + 1;
            scope.buffers.reserve(maximum);
            for (size_t i = 0; i < maximum; ++i) {
                VulkanMemory::Buffer buffer;
                VkResult result = scope.memory.upload(geometry.vertices, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, buffer);
                require(scope.memory.committed() <= limit, "committed_blocks_exceed_total");
                if (result != VK_SUCCESS) {
                    require(result == VK_ERROR_OUT_OF_DEVICE_MEMORY, "unexpected_allocation_failure");
                    require(!buffer.buffer && !buffer.allocation, "failed_allocation_retained_handle");
                    refused = true; ++refusals; break;
                }
                if (buffer.page) ++pagedUploads;
                scope.buffers.push_back(buffer); ++uploads;
            }
            require(refused && !scope.buffers.empty(), "pressure_boundary_not_exercised");
            require(!paged || pagedUploads > 0, "paged_mode_used_no_pages");
            for (auto& buffer : scope.buffers) {
                const auto* data = static_cast<const uint8_t*>(buffer.mapped);
                require(std::memcmp(data + buffer.offset, geometry.vertices.data(), geometry.vertices.size()) == 0, "retained_payload_changed");
                for (size_t i = 0; i < 16; ++i)
                    require(data[buffer.rangeOffset + i] == 0xa5 && data[buffer.offset + geometry.vertices.size() + i] == 0xa5, "retained_guard_changed");
                scope.memory.destroy(buffer);
            }
            scope.buffers.clear();
            VulkanMemory::Buffer recovered;
            check(scope.memory.upload(geometry.vertices, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, recovered), "budget_recovery");
            scope.buffers.push_back(recovered);
            require(scope.memory.committed() <= limit, "recovery_exceeds_total");
        }
        std::cout << "VULKAN_MEMORY_BUDGET_PASS heaps=" << actual.memoryHeapCount << " modes=4 paged_uploads=" << pagedUploads << " refusals=" << refusals
                  << " real_uploads=" << uploads << " image_and_buffers quotas guards recovery\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n'; return 1;
    }
}
