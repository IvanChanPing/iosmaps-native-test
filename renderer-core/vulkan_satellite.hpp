#pragma once
#include "vulkan_memory.hpp"
#include "vulkan_flat_data.hpp"
#include <string>
#include <unordered_map>
#include <vector>

namespace iosmaps {
// Purpose: one satellite quad, exactly GLES SatelliteTiles.draw's per-placement uniforms (Build 2 Step 9 subset, 2026-12-10).
// Contract: x/y/span = tile top-left and size in centred logical px (y up), u/v/du/dv = the ancestor crop.
struct VulkanSatelliteDraw {
    uint64_t texture = 0;
    float x = 0, y = 0, span = 0, u = 0, v = 0, du = 1, dv = 1;
};

// Purpose: the Vulkan side of the satellite raster pass (GLES SatelliteTiles upload/draw), so Satellite mode draws on Vulkan.
// Invocation: VulkanMapPass on the render owner, under the dispatch mutex. The Java SatelliteTiles keeps every policy (fetch,
// decode, GPU budget, LRU, nearest-ancestor crop, stand-ins first); this owner only holds images and records commands.
// Contract (sources read 2026-12-10: Khronos Vulkan-Samples texture_mipmap_generation, Vulkan-Tutorial "Images" and
// "Generating Mipmaps"): pixels go through a host-visible staging range (VulkanMemory::upload), level 0 is copied with
// vkCmdCopyBufferToImage, the chain is built level by level with linear vkCmdBlitImage (GLES glGenerateMipmap), all levels
// end in SHADER_READ_ONLY. Format: R5G5B5A1_UNORM_PACK16 = the GLES RGB5_A1 / UNSIGNED_SHORT_5_5_5_1 bytes when the device
// samples, linearly filters, blits and copies it (no spec guarantee: formats.adoc mandatory table is empty for it), else
// R8G8B8A8_UNORM (mandatory) from the RGBA8 copy — the GLES RGB5551 -> RGBA8 fallback. Sampler: linear, linear mip, clamp,
// full LOD range (GLES LINEAR_MIPMAP_LINEAR / LINEAR / CLAMP_TO_EDGE). Uploads are recorded before the swapchain render pass
// in the same submission that first draws them; images and staging ranges are freed only after their last submit's fence.
// Verification: verify_vulkan_satellite (llvmpipe Vulkan vs the GLES program strings); Android via CI/phone.
class VulkanSatellitePass {
public:
    VulkanSatellitePass() = default;
    VulkanSatellitePass(const VulkanSatellitePass&) = delete;
    VulkanSatellitePass& operator=(const VulkanSatellitePass&) = delete;
    // allowPacked=false forces the RGBA8 path (host test of both formats).
    VkResult initialize(VkPhysicalDevice physical, VkDevice device, VulkanMemory& memory, bool allowPacked = true);
    VkResult target(VkRenderPass renderPass);
    void releaseTarget();
    // Returns the image's full mip-chain bytes. Throws std::invalid_argument for bad input, std::runtime_error with the
    // failing operation for a Vulkan failure (the caller logs it and retries like GLES upload failures).
    uint64_t upload(uint64_t id, uint32_t width, uint32_t height, const uint8_t* rgb5551, size_t rgbBytes,
                    const uint8_t* rgba8, size_t rgbaBytes);
    void remove(uint64_t id);
    void frame(std::vector<VulkanSatelliteDraw> list) { draws = std::move(list); }
    void encodeUploads(VkCommandBuffer command);
    void draw(VkCommandBuffer command, uint32_t width, uint32_t height, uint32_t logicalWidth, uint32_t logicalHeight,
              VkSurfaceTransformFlagBitsKHR transform, float pitch, float bearing);
    void submitted(uint64_t serial);
    void collect(uint64_t completedSerial);
    // Caller guarantees every submission finished (or the device is lost): destroys everything.
    void shutdown();
    bool ready() const { return device != VK_NULL_HANDLE; }
    VkFormat packedFormat() const { return packed; }
    std::string stats() const;
private:
    struct Texture {
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        uint32_t width = 0, height = 0, levels = 1;
        uint64_t bytes = 0, lastUse = 0;
        VulkanMemory::Buffer staging;
        uint64_t stagingUse = 0;          // submission that read the staging range
        bool recorded = false;            // upload commands recorded (drawable from that submission on)
    };
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VulkanMemory* storage = nullptr;
    VkFormat packed = VK_FORMAT_UNDEFINED;   // R5G5B5A1 when fully supported, else UNDEFINED (RGBA8 path)
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptors = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, Texture> textures;
    std::vector<uint64_t> pending;           // uploads not yet recorded
    std::vector<uint64_t> recordedNow, usedNow;
    std::vector<Texture> retired;            // removed, waiting for lastUse/stagingUse fences
    std::vector<VulkanSatelliteDraw> draws;
    uint64_t uploads = 0, drawn = 0, missing = 0, failedUploads = 0, liveBytes = 0;
    void destroy(Texture& texture);
    static bool supports(VkPhysicalDevice physical, VkFormat format);
};
}
