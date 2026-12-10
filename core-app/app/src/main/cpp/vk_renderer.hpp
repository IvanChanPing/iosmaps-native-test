#pragma once
// vk_renderer — the fresh Vulkan renderer of iOS Maps Core (slice 1, 2026-12-10). Owns instance/device/swapchain for one
// ANativeWindow and draws a SceneGeometry (stencil-winding fills + extruded lines) fitted to the screen.
// Kept from the old app as KNOWLEDGE (vulkan_clear.cpp / vulkan_flat_data.hpp, proven on emulator and phone): FIFO present,
// UNORM swapchain format, opaque composite alpha, Android pre-rotation (surface transform applied in the vertex shader,
// image extent swapped for 90/270), minImageCount + 1 images. Everything else is new and minimal.
// Threading: every method is called on the core's render thread only.
#include "scene.hpp"
#include <android/native_window.h>
#include <volk.h>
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
    void setScene(std::shared_ptr<const SceneGeometry> scene);
    enum class Result { Presented, Retry, Recreate, Failed };
    Result draw(std::string& error, double& cpuMs);
    const std::string& describe() const { return description_; }
    void setDensity(float density) { density_ = density > 0 ? density : 1.f; }   // pixels per point (Android dpi / 160)
    // True once after the first presented frame that carries a newly uploaded scene (core logs time since start).
    bool takeJustPresentedScene() { const bool v = justPresentedScene_; justPresentedScene_ = false; return v; }

private:
    bool createSwapchain(std::string& error);
    void destroySwapchain();
    bool createPipelines(std::string& error);
    bool uploadScene(std::string& error);
    std::uint32_t memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const;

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
    std::shared_ptr<const SceneGeometry> scene_;   // held only until uploaded; then released (charter rule 1)
    std::vector<DrawBatch> batches_;               // what the frames need after upload: the small batch list
    std::uint32_t background_ = 0;
    std::size_t vertexCount_ = 0;
    bool justPresentedScene_ = false;
    float density_ = 1.f;
    bool uploaded_ = false;
    bool scenePresented_ = false;   // logged once per upload: proof a frame with the tile geometry was presented
    VkBuffer vertexBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory vertexMemory_ = VK_NULL_HANDLE;
    std::string description_;
};
}  // namespace iosmaps::core
