#pragma once

#include "vulkan_probe.hpp"
#include "vulkan_flat_data.hpp"
#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

namespace iosmaps {
class VulkanFlatPass;

// Purpose: development Vulkan WSI with an optional immutable opaque path, independent of JNI.
// Invocation: VulkanMapSurface's serial render owner supplies a surface factory retaining its
// ANativeWindow. Host tests use that same entry with injected Vulkan dispatch functions.
// Contract: one owner thread; all Vulkan work shares the probe's dispatch mutex. Two frame
// slots protect command/acquire resources; present semaphores/fences belong to swapchain images.
// A diagnostic path implies no map-mode parity. No EGL object or GLES name enters this owner.
// Verification: injected WSI result/retirement matrix; real Android presentation is a CI gate.
enum class WsiAction { Presented, Deferred, Recreate, SurfaceLost, Fatal };
struct WsiResult {
    WsiAction action = WsiAction::Deferred;
    VkResult result = VK_SUCCESS;
    const char* operation = "suspended";
    std::string record() const;
};

class VulkanClearRenderer {
public:
    using SurfaceFactory = std::function<VkResult(VkInstance, VkSurfaceKHR*)>;
    VulkanClearRenderer(SurfaceFactory factory, bool validation);
    ~VulkanClearRenderer();
    VulkanClearRenderer(const VulkanClearRenderer&) = delete;
    VulkanClearRenderer& operator=(const VulkanClearRenderer&) = delete;
    WsiResult initialize(uint32_t width, uint32_t height, bool forceFailure = false);
    WsiResult draw(uint32_t width, uint32_t height);
    WsiResult shutdown();
    std::vector<std::string> takeRecords();
    // Purpose: attach one immutable diagnostic path before initialization, then publish
    // only its camera. Invocation: render-thread JNI. Contract: no late payload replacement;
    // native resource lifetime uses this owner's existing retirement gates.
    // Verification: real flat GPU tests and WSI lifecycle matrix.
    void setFlat(VulkanFlatGeometry geometry);
    void setFlatView(VulkanFlatView camera);
    // Purpose: nonblocking callback observation while draw holds the dispatch mutex.
    // Contract: caller pins this owner; never synchronizes or cancels presentation.
    bool presentInFlight() const { return presenting.load(); }

private:
    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer command = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
        VkFence submitted = VK_NULL_HANDLE;
        bool submitPending = false, acquirePending = false, suboptimal = false;
        uint32_t acquiredIndex = 0;
    };
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VkSemaphore rendered = VK_NULL_HANDLE;
        VkFence presented = VK_NULL_HANDLE;
        bool presentPending = false;
    };
    SurfaceFactory surfaceFactory;
    bool validation, maintenance = false, deviceLost = false, surfaceLost = false, recreate = false;
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0, currentFrame = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkExtent2D logicalExtent{};
    VkSurfaceTransformFlagBitsKHR preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    uint32_t requestedWidth = 0, requestedHeight = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::array<Frame, 2> frames{};
    std::vector<Image> images;
    std::mutex recordsMutex;
    std::deque<std::string> records;
    unsigned validationCount = 0;
    std::atomic<bool> presenting{false};
    std::unique_ptr<VulkanFlatPass> flat;
    VulkanFlatView flatView;
    uint64_t submitSerial = 0, lastSubmitReport = 0;

    void record(std::string text);
    WsiResult failure(const char* operation, VkResult result);
    WsiResult initializeLocked(uint32_t width, uint32_t height, bool forceFailure);
    WsiResult restoreSurface(uint32_t width, uint32_t height);
    WsiResult makeSwapchain(uint32_t width, uint32_t height);
    WsiResult retireSwapchain();
    WsiResult shutdownLocked();
    static VKAPI_ATTR VkBool32 VKAPI_CALL debug(VkDebugUtilsMessageSeverityFlagBitsEXT,
        VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT*, void*);
};
}
