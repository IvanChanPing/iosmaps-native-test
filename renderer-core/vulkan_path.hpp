#pragma once
#include "vulkan_flat_data.hpp"
#include "vulkan_memory.hpp"
#include "vulkan_path_pipeline.hpp"

namespace iosmaps {
// Purpose: one canonical unit-square cover for stencil and sampled-layer composition.
// Invocation: target initialization only. Contract: six triangle-list vertices, exact packed
// stride12 with zero expansion/disk; no map topology is manufactured or repacked.
// Verification: complete path/fade images against GLES and unchanged boundary guards.
inline std::vector<uint8_t> unit_path_cover() {
    const float xy[][2] = {{0,0},{1,0},{0,1},{0,1},{1,0},{1,1}};
    std::vector<uint8_t> bytes(6*VulkanFlatGeometry::stride);
    for (size_t i=0;i<6;++i) std::memcpy(bytes.data()+i*12,xy[i],8);
    return bytes;
}
// Purpose: fit camera, stripe and full ARGB appearance into the guaranteed128-byte push range.
// Invocation: ordered2D path submission. Contract: same camera/clip math as opaque path;
// packed colour is unpacked once in shader, radius keeps exact float bits, mode is cover0/1.
// Verification: static offsets, SPIR-V validation and real GLES/Vulkan image comparisons.
struct alignas(16) VulkanPathPush {
    float camera[16], transform[4], clip[4], stripe[4];
    uint32_t style[4]{};
};
static_assert(sizeof(VulkanPathPush) == 128 && offsetof(VulkanPathPush,stripe) == 96 &&
    offsetof(VulkanPathPush,style) == 112,"path push ABI");
inline VulkanPathPush make_path_push(uint32_t width, uint32_t height, float pitch, float bearing,
        float tx, float ty, float unit, const float* clip, float radius, uint32_t colour,
        const float* stripe, VkSurfaceTransformFlagBitsKHR orientation = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) {
    if (!stripe) throw std::invalid_argument("path_stripe_missing");
    for (int i=0;i<4;++i) if (!std::isfinite(stripe[i])) throw std::invalid_argument("path_stripe_value");
    auto flat = orient_flat_push(make_flat_push(width,height,pitch,bearing,tx,ty,unit,clip,radius,colour|0xff000000),orientation);
    VulkanPathPush out{};
    std::memcpy(out.camera,flat.camera,64); std::memcpy(out.transform,flat.transform,16);
    std::memcpy(out.clip,flat.clip,16); std::memcpy(out.stripe,stripe,16);
    out.style[0] = colour; std::memcpy(&out.style[1],&radius,4);
    return out;
}
// Purpose: API-local binding of validated, host-published compact bytes.
// Invocation: resource adoption on render owner; queued tickets must leave published=false.
// Contract: caller retains buffers through their last-use fence; no GPU handle crosses to Java.
// Verification: nonpublished draw rejects before recording; actual16/32-bit payload readbacks.
struct VulkanPathBinding {
    VkBuffer vertices = VK_NULL_HANDLE, indices = VK_NULL_HANDLE;
    VkDeviceSize vertexOffset = 0, indexOffset = 0;
    uint32_t count = 0;
    bool wide = false, stroke = false, direct = false, published = false;
};
// Purpose: reusable direct/nonzero-winding/stroke-union/cover pipeline family for ordered2D.
// Invocation: compatible stencil-backed render pass after shared CPU layer ordering.
// Contract: one pipeline family and one canonical unit cover per target/device, same VMA
// allocator as geometry. Caller provides queried stencil format/sample support, owns pass
// ordering and fence-safe shutdown. Clear only stencil; geometry masking never writes colour;
// one straight-alpha cover prevents dark translucent joins. No queues or worker uploads here.
// This owner is host-exercised first; full Android tile/fade integration is still Step6 work.
// Verification: actual captured geometry against production GLES, including alpha/stripe/clips.
class VulkanPathPass {
public:
    VulkanPathPass() = default;
    VulkanPathPass(const VulkanPathPass&) = delete;
    VulkanPathPass& operator=(const VulkanPathPass&) = delete;
    VkResult initialize(VkPhysicalDevice physical, VkDevice value, VkRenderPass renderPass, VkSampleCountFlagBits samples,
                        VkFormat stencilFormat, VulkanMemory& memory);
    void draw(VkCommandBuffer command, uint32_t width, uint32_t height,
              const VulkanPathBinding& binding, VulkanPathPush push);
    // GLES TileGpuRenderer::groundTile: one tile's ground colour through its clip (the unit cover, no stencil), used by
    // the fade layer so only pixels a fading tile paints are blended back. Radius/stripe are ignored like GLES.
    void drawCover(VkCommandBuffer command, uint32_t width, uint32_t height, VulkanPathPush push);
    void shutdown();
private:
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VulkanMemory* storage = nullptr;
    VulkanMemory::Buffer cover;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipelines[4]{};
};
}
