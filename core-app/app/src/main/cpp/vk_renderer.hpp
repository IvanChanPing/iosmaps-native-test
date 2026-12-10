#pragma once
// vk_renderer — the fresh Vulkan renderer of iOS Maps Core (slice 1, 2026-12-10). Owns instance/device/swapchain for one
// ANativeWindow and draws a SceneGeometry (stencil-winding fills + extruded lines) fitted to the screen.
// Kept from the old app as KNOWLEDGE (vulkan_clear.cpp / vulkan_flat_data.hpp, proven on emulator and phone): FIFO present,
// UNORM swapchain format, opaque composite alpha, Android pre-rotation (surface transform applied in the vertex shader,
// image extent swapped for 90/270), minImageCount + 1 images. Everything else is new and minimal.
// Threading: every method is called on the core's render thread only.
#include "camera.hpp"
#include "scene.hpp"
#include <android/native_window.h>
#include <volk.h>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace iosmaps::core {
class VkRenderer {
public:
    explicit VkRenderer(ANativeWindow* window);   // the window must stay valid until the renderer is destroyed
    ~VkRenderer();
    VkRenderer(const VkRenderer&) = delete;
    VkRenderer& operator=(const VkRenderer&) = delete;

    bool init(std::string& error);
    bool recreateSwapchain(std::string& error);
    enum class Result { Presented, Retry, Recreate, Failed };
    const std::string& describe() const { return description_; }
    void setDensity(float density) { density_ = density > 0 ? density : 1.f; }   // pixels per point (Android dpi / 160)
    // True once after the first presented frame that carries a newly uploaded tile (core logs time since start).
    bool takeJustPresentedScene() { const bool v = justPresentedScene_; justPresentedScene_ = false; return v; }
    float logicalWidth() const { return static_cast<float>(logical_.width); }
    float logicalHeight() const { return static_cast<float>(logical_.height); }

    // Slice 3a: every tile of every layer has its own GPU geometry (charter rule 3: one vertex buffer per tile).
    struct TileId {
        std::uint8_t layer;   // 0 = base areas (style 1), 1 = roads (style 20)
        TileKey key;
        bool operator<(const TileId& o) const { return layer != o.layer ? layer < o.layer : key < o.key; }
        bool operator==(const TileId& o) const { return layer == o.layer && key == o.key; }
    };
    // Copies the geometry into a new vertex buffer and frees the CPU copy (charter rule 1); an older upload of the same tile
    // is destroyed once no frame in flight uses it. Logs one "vk upload tile" line.
    bool uploadTile(const TileId& id, int styleZoom, std::shared_ptr<const SceneGeometry> geometry, std::string& error);
    int tileStyleZoom(const TileId& id) const;   // style zoom of the tile's GPU geometry, -1 = not on the GPU
    std::size_t tileCount() const { return tiles_.size(); }
    // Drops least recently drawn tiles beyond `keep` (never ones drawn in the last 2 frames); destroyed after their fence.
    void evict(std::size_t keep);
    struct DrawItem {
        TileId id;
        float transform[4];   // tile -> logical clip (camera.cpp tileTransform)
        bool clip;            // fallback ancestor: draw only inside `rect` (iOS fallback node for one missing tile)
        float rect[4];        // logical pixels x0, y0, x1, y1
    };
    struct FrameStats { std::size_t tiles = 0, batches = 0, vertices = 0; };
    // Areas tile by tile, then road casing and road fill, each pass stable-sorted by Apple order over all drawn tiles.
    Result drawTiles(const std::vector<DrawItem>& items, std::uint32_t background, std::string& error, double& cpuMs,
                     FrameStats& stats);

private:
    bool createSwapchain(std::string& error);
    void destroySwapchain();
    bool createPipelines(std::string& error);
    std::uint32_t memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const;
    void retire(VkBuffer buffer, VkDeviceMemory memory, std::uint64_t lastFrame);
    void destroyRetired(bool all);
    bool physicalScissor(const float rect[4], VkRect2D& out) const;

    ANativeWindow* window_;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    std::uint32_t queueFamily_ = 0;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkFormat colorFormat_ = VK_FORMAT_UNDEFINED, stencilFormat_ = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR colorSpace_ = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkSurfaceTransformFlagBitsKHR transform_ = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    VkExtent2D extent_{}, logical_{};
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    std::vector<VkImage> images_;
    std::vector<VkImageView> views_;
    std::vector<VkFramebuffer> framebuffers_;
    std::vector<VkSemaphore> rendered_;
    VkImage stencilImage_ = VK_NULL_HANDLE;
    VkDeviceMemory stencilMemory_ = VK_NULL_HANDLE;
    VkImageView stencilView_ = VK_NULL_HANDLE;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline stencilPipe_ = VK_NULL_HANDLE, coverPipe_ = VK_NULL_HANDLE, linePipe_ = VK_NULL_HANDLE,
               lineMaskPipe_ = VK_NULL_HANDLE;
    struct Frame { VkCommandPool pool = VK_NULL_HANDLE; VkCommandBuffer cmd = VK_NULL_HANDLE; VkSemaphore acquired = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; };
    Frame frames_[2];
    std::uint32_t frame_ = 0;
    struct GpuTile {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        std::vector<DrawBatch> batches;   // what frames need after upload: the small batch list
        std::size_t vertexCount = 0;
        int styleZoom = -1;
        std::uint64_t lastFrame = 0;      // frame number that last drew it (0 = never)
    };
    std::map<TileId, GpuTile> tiles_;
    struct Retired { VkBuffer buffer; VkDeviceMemory memory; std::uint64_t lastFrame; };
    std::vector<Retired> retired_;
    std::uint64_t frameNumber_ = 0;       // frames submitted so far; frame N's fence is waited before frame N+2 records
    bool newTileSincePresent_ = false;
    std::chrono::steady_clock::time_point lastPresentLog_{};
    bool justPresentedScene_ = false;
    float density_ = 1.f;
    std::string description_;
};
}  // namespace iosmaps::core
