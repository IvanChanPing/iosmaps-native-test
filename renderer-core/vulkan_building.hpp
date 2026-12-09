#pragma once
#include "davinci_lighting.hpp"
#include "vulkan_flat_data.hpp"
#include "vulkan_memory.hpp"
#include <array>

namespace iosmaps {
// Purpose: retain the original building layouts and contiguous material order without repacking.
// Invocation: after building_mesh produces legacy12/terrain32 immutable bytes. Contract: metadata
// owns no GPU resources; caller keeps it through command recording and the vertex buffer through
// its last reader fence. Invalid stride, triangle runs and nonfinite terrain heights reject.
// Verification: real building_mesh output and material order against TileGpuRenderer.
struct VulkanBuildingMesh {
    struct Run { uint32_t first = 0, count = 0, material = 0; };
    uint32_t count = 0;
    bool terrain = false;
    std::vector<uint64_t> materials;
    std::vector<Run> runs;
    static VulkanBuildingMesh describe(const std::vector<uint8_t>& bytes, bool terrain);
};
struct VulkanBuildingBinding {
    VkBuffer vertices = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, bytes = 0;
    bool published = false;
};

// Purpose: preserve GLES camera/placement/height arithmetic inside the guaranteed push range.
// Invocation: each building draw; colour is selected per material run by the pass. Contract:
// matrix64, transform16, height16, style16, drawLight16 =128bytes; one Y flip, depth remap in the shader
// by default or the feature-enabled viewport for the optional host diagnostic.
// Verification: C++ offsets, SPIR-V offsets and real GLES/Vulkan pixels in all eight orientations.
struct alignas(16) VulkanBuildingPush {
    float camera[16], transform[4], height[4];
    uint32_t style[4]{}; // terrain, groundRelative, packed material colour (0 = vertex colour), enabled clip-control mode
    // NativeGpuRenderer.configureDaVinci computes radius from EACH tile span; -1 inherits frame defaults.
    float aoRadius = -1;
    float reserved[3]{};
};
static_assert(sizeof(VulkanBuildingPush) == 128 && offsetof(VulkanBuildingPush, height) == 80 &&
    offsetof(VulkanBuildingPush, style) == 96 && offsetof(VulkanBuildingPush, aoRadius) == 112, "building push ABI");
VulkanBuildingPush make_building_push(int width, int height, float pitch, float bearing,
    float tx, float ty, float unit, float lift, bool terrain,
    VkSurfaceTransformFlagBitsKHR transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);

// Purpose: port the complete existing building draw family, including sky cube/AO, material runs,
// absolute/ground-relative heights, LESS depth writes and navigation stencil bit0x80.
// Invocation: render owner under the existing dispatch lock, after the map's flat passes.
// Contract: shared VMA allocator; caller supplies published geometry and compatible depth+stencil
// render pass. No queue submission or waits here. initialize -> target -> prepareFrame and
// encodeUploads outside render pass -> draw inside pass -> submitted only after actual success.
// Two uniform slots match VulkanClearRenderer's two frame slots; an unobserved reader blocks reuse.
// collect retires cube staging after its submit fence. Before discarding an unsubmitted command
// buffer call discardRecording. Release/recreate pipelines or shutdown only after observed fences
// (or actual device loss). S8-only targets reject. This is a building component, not complete Step7.
// Verification: verify_vulkan_building uses actual captured buildings and unchanged GLES renderer.
class VulkanBuildingPass {
public:
    VulkanBuildingPass() = default;
    VulkanBuildingPass(const VulkanBuildingPass&) = delete;
    VulkanBuildingPass& operator=(const VulkanBuildingPass&) = delete;
    VkResult initialize(VkPhysicalDevice physical, VkDevice device, VulkanMemory& memory, bool depthClipControlEnabled = false);
    VkResult target(VkRenderPass pass, VkSampleCountFlagBits samples, VkFormat depthStencil, uint64_t completedSerial);
    VkResult prepareFrame(uint32_t slot, uint64_t completedSerial, const DaVinciLighting& lighting);
    void encodeUploads(VkCommandBuffer command);
    void draw(VkCommandBuffer command, uint32_t slot, uint32_t width, uint32_t height,
              const VulkanBuildingBinding& binding, const VulkanBuildingMesh& mesh,
              VulkanBuildingPush push, const std::vector<uint32_t>& palette = {});
    void submitted(uint32_t slot, uint64_t serial);
    void discardRecording() { uploadRecorded = false; }
    void collect(uint64_t completedSerial);
    bool releaseTarget(uint64_t completedSerial, bool deviceLost = false);
    bool shutdown(uint64_t completedSerial, bool deviceLost = false);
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
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipelines[2]{};
    uint64_t uploadSerial = 0, lastUse = 0;
    bool uploadRecorded = false;
    // Caller must have enabled VK_EXT_depth_clip_control and its feature on this logical device.
    bool depthClipControlEnabled = false;
    VkResult pipeline(VkRenderPass pass, VkSampleCountFlagBits samples, bool terrain,
                      const VkShaderModule* modules, VkPipeline& output);
};
}
