#pragma once
#include "vulkan_flat_data.hpp"
#include "vulkan_memory.hpp"
#include <unordered_map>
#include <vector>

namespace iosmaps {
// Name: "Vulkan trees" (Build 2 Step 7d, Claude 2026-12-10) — the iOS 3D trees / landmarks of 3D mode on the Vulkan map.
// Purpose: port of TileGpuRenderer::addTreeMesh / addTreeInstances / drawTrees (GLES): instanced library models (DVas,
// TreeAssets.buildMesh) drawn inside the building pass so trees and buildings share one depth buffer.
// Data (unchanged GLES layouts): mesh vertex 28 B = f32 x,y,z (model units, z up) | snorm8 normal x,y,z + textured flag
// (127 = sample the atlas) | unorm8 r,g,b,pad | f32 u,v; instance 28 B = f32 x,y (tile units, y up) | yaw (rad), sx, sy, sz
// (tile units) | f32 absolute base z (tile units). Atlas = TreeAssets.atlas: one ASTC 8x8 .astc file (16-byte header).
// Lighting is the GLES tree shader's own (ambient + Lambert to a fixed sun), not the DaVinci building lighting.
// Verification: verify_vulkan_tree (real DVas models + real Central Park instances vs the unchanged GLES drawTrees).

// Caller-owned vertex data (published queue ranges in the map); bytes bound the draw.
struct VulkanTreeBinding {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, bytes = 0;
};
// camera64 | transform16 | draw16 (lift, camera distance, textured, height mode) | light16 (ambient, sun, clip-control) = 112 B.
struct alignas(16) VulkanTreePush {
    float camera[16], transform[4], draw[4], light[4];
};
static_assert(sizeof(VulkanTreePush) == 112 && offsetof(VulkanTreePush, transform) == 64 &&
    offsetof(VulkanTreePush, draw) == 80 && offsetof(VulkanTreePush, light) == 96, "tree push ABI");
// heightMode: 0 = legacy (no terrain: height clamped to 0.9 like GLES), 1 = stand on the flat map (TESTAPP_TERRAIN 1),
// 2 = absolute source base (TESTAPP_TERRAIN 2). lift = unit px / camera distance (NativeGpuRenderer.drawTileTrees).
VulkanTreePush make_tree_push(int width, int height, float pitch, float bearing, float tx, float ty, float unit, float lift,
    int heightMode, float ambient, float sun, VkSurfaceTransformFlagBitsKHR transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);

// Purpose: the GLES tree program as Vulkan pipelines + shared ASTC atlas textures.
// Invocation: render owner under the dispatch lock: initialize -> target(slot) for each render pass it draws into (map:
// slot 0 = swapchain pass, slot 1 = fade layer pass; both share the atlases) -> texture() for each mesh atlas ->
// encodeUploads outside any render pass -> draw(slot) inside that render pass -> submitted(serial) after a successful submit.
// Contract: shared VMA allocator; no waits. Textures are shared by content (FNV-1a of the .astc bytes, as GLES), counted by
// texture()/releaseTexture(), and freed only after their last reader's fence (collect). Without ASTC LDR (feature not enabled
// or format unsupported) or with invalid bytes texture() returns 0 and the draw is untextured — the GLES treeTexture false
// branch. Before discarding an unsubmitted recording call discardRecording (uploads re-record). S8-only targets reject.
class VulkanTreePass {
public:
    VulkanTreePass() = default;
    VulkanTreePass(const VulkanTreePass&) = delete;
    VulkanTreePass& operator=(const VulkanTreePass&) = delete;
    VkResult initialize(VkPhysicalDevice physical, VkDevice device, VulkanMemory& memory, bool astcEnabled,
                        bool depthClipControlEnabled = false);
    // slot < slots; re-targeting one slot keeps the other's pipeline. VK_NOT_READY = the old pipeline's reader is unobserved.
    VkResult target(uint32_t slot, VkRenderPass pass, VkSampleCountFlagBits samples, VkFormat depthStencil, uint64_t completedSerial);
    // Returns a texture handle (> 0) or 0 (draw untextured). Throws std::bad_alloc only.
    uint64_t texture(const std::vector<uint8_t>& astc);
    void releaseTexture(uint64_t handle);
    void encodeUploads(VkCommandBuffer command);
    void draw(VkCommandBuffer command, uint32_t slot, uint32_t width, uint32_t height, const VulkanTreeBinding& mesh,
              const VulkanTreeBinding& instances, uint64_t texture, VulkanTreePush push);
    void submitted(uint64_t serial);
    void discardRecording();
    void collect(uint64_t completedSerial);
    bool releaseTarget(uint64_t completedSerial, bool deviceLost = false);
    bool shutdown(uint64_t completedSerial, bool deviceLost = false);
    bool astc() const { return astcEnabled; }
    bool initialized() const { return device != VK_NULL_HANDLE; }
    size_t textures() const { return atlases.size(); }
    static constexpr uint32_t meshStride = 28, instanceStride = 28, slots = 2;
    bool targeted(uint32_t slot) const { return slot < slots && pipelines[slot]; }
private:
    struct Atlas {
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VulkanMemory::Buffer staging;
        uint32_t width = 0, height = 0, refs = 0;
        uint64_t key = 0, uploadSerial = 0, lastUse = 0;
        bool recorded = false, used = false;  // unsubmitted upload/read pins the atlas until submit or discard
    };
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VulkanMemory* storage = nullptr;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptors = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipelines[slots]{};
    std::unordered_map<uint64_t, Atlas> atlases;          // handle -> texture (handle 1 = the 1x1 white untextured stand-in)
    std::unordered_map<uint64_t, uint64_t> byKey;          // content key -> handle
    uint64_t nextHandle = 1, lastUse = 0;
    bool astcEnabled = false, depthClipControlEnabled = false;
    VkResult createAtlas(Atlas& atlas, VkFormat format, const uint8_t* bytes, size_t size);
    void destroyAtlas(Atlas& atlas);
};
}
