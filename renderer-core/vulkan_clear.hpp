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
class VulkanMapPass;
struct VulkanMapDraw;
struct VulkanMapComposite;
struct VulkanSatelliteDraw;
struct VulkanMapBuildingDraw;
struct VulkanMapTreeDraw;
struct DaVinciLighting;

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
    // allowCpu: N2 debug-only diagnostic route (see probe_vulkan); default rejects CPU devices.
    VulkanClearRenderer(SurfaceFactory factory, bool validation, bool allowCpu = false);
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
    // Purpose: Step 6a full ordered flat map mode (VulkanMapPass) instead of the diagnostic path.
    // Invocation: setMap once before initialize (exclusive with setFlat); the map* calls come from
    // the render-thread JNI (VulkanClearSession.map*), each under the shared dispatch mutex.
    // Contract: offer returns false on back-pressure or before initialization (Java retries);
    // events are +id published / -id failed. Draw adds a colour+stencil render pass, reports
    // observed frame-slot fence serials and marks used ids with the real submit serial.
    // Verification: host strict compile; Android pixels/parity via the emulator CI gate (pending).
    void setMap(std::unique_ptr<VulkanMapPass> pass);
    int mapOffer(uint64_t tile, uint64_t id, VulkanFlatGeometry geometry, bool triangles);
    void mapBegin();
    void mapTouch(uint64_t tile);
    std::vector<int64_t> mapEvicted();
    int mapPending();
    size_t mapTrim();
    void mapRetire(const std::vector<uint64_t>& ids);
    void mapFrame(float pitch, float bearing, uint32_t background, std::vector<VulkanMapDraw> draws, uint64_t uploadBudgetNs = UINT64_MAX);
    // Step 6b: the frame's fade layer + blends (after mapFrame, which clears them). See VulkanMapPass::fades.
    void mapFades(int layerKind, std::vector<VulkanMapDraw> layerDraws, std::vector<VulkanMapComposite> composites);
    std::vector<int64_t> mapEvents();
    // Step 9 Satellite mode (2026-12-10): VulkanSatelliteGpu's texture/quad calls (see VulkanMapPass::satUpload).
    uint64_t satUpload(uint64_t id, uint32_t width, uint32_t height, const uint8_t* rgb5551, size_t rgbBytes,
                       const uint8_t* rgba8, size_t rgbaBytes);
    void satDelete(uint64_t id);
    void satFrame(std::vector<VulkanSatelliteDraw> quads);
    // Step 7b (2026-12-10): 3D building meshes (VulkanMapPass::offerBuildings: 1 queued/published, 0 busy, -1 rejected) and
    // this frame's building draws (main pass + fade layer) with the frame's DaVinci lighting, after mapFrame/mapFades.
    int mapOfferBuildings(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes, bool terrain);
    void mapBuildings(std::vector<VulkanMapBuildingDraw> main, std::vector<VulkanMapBuildingDraw> layer, DaVinciLighting light);
    std::vector<uint64_t> mapBuildingMaterials(uint64_t id);
    // Step 7d trees (VulkanMapPass::offerTreeMesh / offerTreeInstances / trees), under the dispatch lock.
    int mapOfferTreeMesh(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes, std::vector<uint8_t> atlas);
    int mapOfferTreeInstances(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes);
    void mapTrees(std::vector<VulkanMapTreeDraw> main, std::vector<VulkanMapTreeDraw> layer);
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
        uint64_t serial = 0; // last successful submit serial using this slot (map retirement)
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
    bool allowCpuDevice = false;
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
    std::unique_ptr<VulkanMapPass> map;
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
