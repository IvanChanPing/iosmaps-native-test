#include "vulkan_clear.hpp"
#include "vulkan_flat.hpp"
#include "vulkan_map.hpp"
#include <algorithm>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <chrono>

namespace iosmaps {
namespace {
// Purpose: bound driver enumeration storage/retries rather than accepting partial capability lists.
// Invocation: WSI initialization. Contract: VK_INCOMPLETE restarts the entire two-call query.
// Verification: injected host driver changes counts and returns exact failure VkResults.
template<class T, class Query> VkResult list(std::vector<T>& values, Query query) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        uint32_t count = 0;
        VkResult result = query(&count, nullptr);
        if (result != VK_SUCCESS) return result;
        if (count > 4096) return VK_ERROR_OUT_OF_HOST_MEMORY;
        values.resize(count);
        if (!count) return VK_SUCCESS;
        result = query(&count, values.data());
        if (result == VK_SUCCESS) { values.resize(count); return result; }
        if (result != VK_INCOMPLETE) return result;
    }
    return VK_INCOMPLETE;
}
bool has(const std::vector<VkExtensionProperties>& values, const char* name) {
    for (const auto& value : values) if (std::strcmp(value.extensionName, name) == 0) return true;
    return false;
}
// One display interval bounds each normal GPU fence wait. Retain redraw on timeout;
// it is never evidence of device loss or permission to destroy a pending resource.
constexpr uint64_t kWaitNs = 16'000'000;
// Image acquisition is the FIFO back-pressure wait: on Android it is BufferQueue dequeueBuffer (libvulkan
// swapchain.cpp passes the timeout to NATIVE_WINDOW_SET_DEQUEUE_TIMEOUT), normally lasting until the next
// vsync frees a buffer. 16 ms cut that off just before a 60 Hz buffer freed (phone log 2026-12-09: timeout
// 21 ms after the last present, success 2 ms later). Bounded like Apple's CAMetalLayer nextDrawable
// (allowsNextDrawableTimeout, default YES: gives up after one second) and Flutter Impeller's earlier Android
// swapchain (acquireNextImageKHR 1'000'000'000 ns). Still finite, so a stalled compositor still defers.
constexpr uint64_t kAcquireWaitNs = 1'000'000'000;
}

std::string WsiResult::record() const {
    return "action=" + std::to_string(static_cast<int>(action)) + " op=" + operation +
        " result=" + std::to_string(result);
}
VulkanClearRenderer::VulkanClearRenderer(SurfaceFactory factory, bool enableValidation, bool allowCpu)
    : surfaceFactory(std::move(factory)), validation(enableValidation), allowCpuDevice(allowCpu) {}
VulkanClearRenderer::~VulkanClearRenderer() {
    // The JNI owner deletes only after shutdown acknowledges quiescence. Initialization
    // failures also use shutdown, so a partially created owner cannot leak device children.
    // Do not turn a finite retirement timeout into an unlimited destructor wait.
}
void VulkanClearRenderer::setFlat(VulkanFlatGeometry geometry) {
    if (instance || flat || map) throw std::logic_error("flat_configure_after_start");
    flat = std::make_unique<VulkanFlatPass>(std::move(geometry));
}
void VulkanClearRenderer::setMap(std::unique_ptr<VulkanMapPass> pass) {
    if (instance || flat || map || !pass) throw std::logic_error("map_configure_after_start");
    map = std::move(pass);
}
// Map calls share the dispatch mutex with draw: offer reserves VMA memory and pump/encode read the
// same queue. VMA owns its own device table, so no volk global reload is needed per offer.
int VulkanClearRenderer::mapOffer(uint64_t tile, uint64_t id, VulkanFlatGeometry geometry, bool triangles) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->offer(tile, id, std::move(geometry), triangles);
}
// Native residency (VulkanMapPass): frame start (drops stale incomplete tiles), per-tile touch, evicted keys, pending bits.
void VulkanClearRenderer::mapBegin() {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    map->beginFrame();
}
void VulkanClearRenderer::mapTouch(uint64_t tile) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    map->touch(tile);
}
std::vector<int64_t> VulkanClearRenderer::mapEvicted() {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->takeEvicted();
}
int VulkanClearRenderer::mapPending() {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->pending();
}
size_t VulkanClearRenderer::mapTrim() {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->trim();
}
void VulkanClearRenderer::mapRetire(const std::vector<uint64_t>& ids) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    map->retire(ids);
}
void VulkanClearRenderer::mapFrame(float pitch, float bearing, uint32_t background, std::vector<VulkanMapDraw> draws,
        uint64_t uploadBudgetNs) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    map->frame(pitch, bearing, background, std::move(draws), uploadBudgetNs);
}
void VulkanClearRenderer::mapFades(int layerKind, std::vector<VulkanMapDraw> layerDraws, std::vector<VulkanMapComposite> composites) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    map->fades(layerKind, std::move(layerDraws), std::move(composites));
}
std::vector<int64_t> VulkanClearRenderer::mapEvents() {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->takeEvents();
}
// Satellite textures/quads share the dispatch mutex with draw: upload reserves VMA memory, draw records/collects the same set.
uint64_t VulkanClearRenderer::satUpload(uint64_t id, uint32_t width, uint32_t height, const uint8_t* rgb5551, size_t rgbBytes,
        const uint8_t* rgba8, size_t rgbaBytes) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->satUpload(id, width, height, rgb5551, rgbBytes, rgba8, rgbaBytes);
}
void VulkanClearRenderer::satDelete(uint64_t id) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    map->satRemove(id);
}
void VulkanClearRenderer::satFrame(std::vector<VulkanSatelliteDraw> quads) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    map->satFrame(std::move(quads));
}
// Step 7b: building meshes join the map's queue/residency (same mutex: admission reserves VMA memory like mapOffer).
int VulkanClearRenderer::mapOfferBuildings(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes, bool terrain) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->offerBuildings(tile, id, std::move(bytes), terrain);
}
void VulkanClearRenderer::mapBuildings(std::vector<VulkanMapBuildingDraw> main, std::vector<VulkanMapBuildingDraw> layer,
        DaVinciLighting light) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    map->buildings(std::move(main), std::move(layer), light);
}
int VulkanClearRenderer::mapOfferTreeMesh(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes, std::vector<uint8_t> atlas) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->offerTreeMesh(tile, id, std::move(bytes), atlas);
}
int VulkanClearRenderer::mapOfferTreeInstances(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->offerTreeInstances(tile, id, std::move(bytes));
}
void VulkanClearRenderer::mapTrees(std::vector<VulkanMapTreeDraw> main, std::vector<VulkanMapTreeDraw> layer) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    map->trees(std::move(main), std::move(layer));
}
std::vector<uint64_t> VulkanClearRenderer::mapBuildingMaterials(uint64_t id) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!map) throw std::logic_error("map_not_configured");
    return map->buildingMaterials(id);
}
void VulkanClearRenderer::setFlatView(VulkanFlatView camera) {
    if (!flat) throw std::logic_error("flat_camera_without_geometry");
    flatView = camera;
}
void VulkanClearRenderer::record(std::string text) {
    std::lock_guard<std::mutex> lock(recordsMutex);
    if (records.size() == 32) records.pop_front();
    records.push_back(text.substr(0, 480));
}
std::vector<std::string> VulkanClearRenderer::takeRecords() {
    std::lock_guard<std::mutex> lock(recordsMutex);
    std::vector<std::string> out(records.begin(), records.end());
    records.clear(); return out;
}
VKAPI_ATTR VkBool32 VKAPI_CALL VulkanClearRenderer::debug(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
    auto* owner = static_cast<VulkanClearRenderer*>(user);
    // Callbacks can arrive on driver threads; cap both total count and retained bytes.
    std::lock_guard<std::mutex> lock(owner->recordsMutex);
    if (owner->validationCount++ < 16) {
        if (owner->records.size() == 32) owner->records.pop_front();
        std::string id = data && data->pMessageIdName ? data->pMessageIdName : "no_id";
        owner->records.push_back("vk.validation severity=" + std::to_string(severity) +
            " id=" + id.substr(0, 160));
    }
    return VK_FALSE;
}
// Purpose: classify every failed WSI query/create through the same recovery gate.
// Invocation: initialization, swapchain queries, acquisition and presentation errors.
// Contract: surface loss never poisons the device; OUT_OF_DATE schedules recreation;
// finite waits/enumeration churn defer. Only other errors enter fatal fallback.
// Verification: injected failures at each query's count/data phases and swapchain creation.
WsiResult VulkanClearRenderer::failure(const char* operation, VkResult result) {
    WsiAction action = WsiAction::Fatal;
    if (result == VK_ERROR_SURFACE_LOST_KHR) { surfaceLost = true; action = WsiAction::SurfaceLost; }
    else if (result == VK_ERROR_OUT_OF_DATE_KHR) { recreate = true; action = WsiAction::Recreate; }
    else if (result == VK_TIMEOUT || result == VK_NOT_READY || result == VK_INCOMPLETE) action = WsiAction::Deferred;
    if (result == VK_ERROR_DEVICE_LOST) deviceLost = true;
    WsiResult out{action, result, operation}; record("vk.result " + out.record()); return out;
}

// Purpose: construct the loader/instance/surface/device and optional diagnostic path.
// Invocation: serial render thread after the preliminary probe; forceFailure is diagnostic-only.
// Contract: no UI/GL work; exact failed operation survives. Initialization does not select Vulkan
// globally. Partial objects are retained until shutdown; missing validation rejects a validation test.
// Verification: actual function-pointer dispatch is exercised by verify_vulkan_clear.
WsiResult VulkanClearRenderer::initialize(uint32_t width, uint32_t height, bool forceFailure) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    return initializeLocked(width, height, forceFailure);
}
WsiResult VulkanClearRenderer::initializeLocked(uint32_t width, uint32_t height, bool forceFailure) {
    if (instance) return failure("duplicate_initialize", VK_ERROR_INITIALIZATION_FAILED);
    if (forceFailure) return failure("forced_initialize", VK_ERROR_INITIALIZATION_FAILED);
    if (!vkCreateInstance) {
        VkResult result = volkInitialize();
        if (result != VK_SUCCESS) return failure("loader", result);
    }
    uint32_t version = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion) {
        VkResult result = vkEnumerateInstanceVersion(&version);
        if (result != VK_SUCCESS) return failure("loader_version", result);
    }
    if (version < VK_API_VERSION_1_1) return failure("loader_api", VK_ERROR_INCOMPATIBLE_DRIVER);
    std::vector<VkExtensionProperties> extensions;
    VkResult result = list(extensions, [](uint32_t* n, VkExtensionProperties* p) {
        return vkEnumerateInstanceExtensionProperties(nullptr, n, p);
    });
    if (result != VK_SUCCESS) return failure("instance_extensions", result);
    std::vector<const char*> enabled{VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_android_surface"};
    for (const char* name : enabled) if (!has(extensions, name)) return failure("instance_extension_missing", VK_ERROR_EXTENSION_NOT_PRESENT);
    bool surfaceMaintenance = has(extensions, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME) &&
        has(extensions, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    if (surfaceMaintenance) {
        enabled.push_back(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
        enabled.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    }
    const char* layer = "VK_LAYER_KHRONOS_validation";
    if (validation) {
        std::vector<VkLayerProperties> layers;
        result = list(layers, [](uint32_t* n, VkLayerProperties* p) { return vkEnumerateInstanceLayerProperties(n, p); });
        if (result != VK_SUCCESS) return failure("validation_layers", result);
        bool found = false;
        for (const auto& value : layers) found |= std::strcmp(value.layerName, layer) == 0;
        if (!found) return failure("validation_layer_missing", VK_ERROR_LAYER_NOT_PRESENT);
        if (!has(extensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) return failure("debug_utils_missing", VK_ERROR_EXTENSION_NOT_PRESENT);
        enabled.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }
    VkDebugUtilsMessengerCreateInfoEXT debugInfo{};
    debugInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    debugInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    debugInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    debugInfo.pfnUserCallback = debug; debugInfo.pUserData = this;
    VkApplicationInfo app{}; app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "Native Map development clear"; app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app; info.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
    info.ppEnabledExtensionNames = enabled.data();
    if (validation) { info.enabledLayerCount = 1; info.ppEnabledLayerNames = &layer; info.pNext = &debugInfo; }
    result = vkCreateInstance(&info, nullptr, &instance);
    if (result != VK_SUCCESS) return failure("create_instance", result);
    volkLoadInstanceOnly(instance);
    if (validation) {
        result = vkCreateDebugUtilsMessengerEXT(instance, &debugInfo, nullptr, &messenger);
        if (result != VK_SUCCESS) return failure("create_debug_messenger", result);
    }
    result = surfaceFactory(instance, &surface);
    if (result != VK_SUCCESS) return failure("create_surface", result);
    std::vector<VkPhysicalDevice> devices;
    result = list(devices, [&](uint32_t* n, VkPhysicalDevice* p) { return vkEnumeratePhysicalDevices(instance, n, p); });
    if (result != VK_SUCCESS) return failure("physical_devices", result);
    for (VkPhysicalDevice candidate : devices) {
        VkPhysicalDeviceProperties properties{}; vkGetPhysicalDeviceProperties(candidate, &properties);
        bool cpu = allowCpuDevice && properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;   // N2 debug route only
        if (properties.apiVersion < VK_API_VERSION_1_1 || (!cpu &&
                properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
                properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)) continue;
        std::vector<VkExtensionProperties> deviceExtensions;
        result = list(deviceExtensions, [&](uint32_t* n, VkExtensionProperties* p) {
            return vkEnumerateDeviceExtensionProperties(candidate, nullptr, n, p);
        });
        if (result != VK_SUCCESS) return failure("device_extensions", result);
        if (!has(deviceExtensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;
        uint32_t count = 0; vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
        if (!count || count > 4096) continue;
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, families.data()); families.resize(count);
        for (uint32_t i = 0; i < count; ++i) {
            VkBool32 present = VK_FALSE;
            result = vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface, &present);
            if (result != VK_SUCCESS) return failure("present_support", result);
            if (!families[i].queueCount || !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !present) continue;
            physical = candidate; queueFamily = i;
            if (surfaceMaintenance && has(deviceExtensions, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
                VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT feature{};
                feature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
                VkPhysicalDeviceFeatures2 features{}; features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                features.pNext = &feature; vkGetPhysicalDeviceFeatures2(physical, &features);
                maintenance = feature.swapchainMaintenance1;
            }
            record("vk.device api=" + std::to_string(properties.apiVersion) + " driver=" +
                std::to_string(properties.driverVersion) + " queue=" + std::to_string(i) +
                " presentFence=" + std::to_string(maintenance) + (cpu ? " cpu=1" : ""));
            break;
        }
        if (physical) break;
    }
    if (!physical) return failure("hardware_graphics_present", VK_ERROR_FEATURE_NOT_PRESENT);
    float priority = 1.f;
    VkDeviceQueueCreateInfo queueInfo{}; queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = queueFamily; queueInfo.queueCount = 1; queueInfo.pQueuePriorities = &priority;
    const char* deviceExtensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME};
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT feature{};
    feature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT; feature.swapchainMaintenance1 = maintenance;
    VkDeviceCreateInfo deviceInfo{}; deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    deviceInfo.queueCreateInfoCount = 1; deviceInfo.pQueueCreateInfos = &queueInfo;
    deviceInfo.enabledExtensionCount = maintenance ? 2 : 1; deviceInfo.ppEnabledExtensionNames = deviceExtensions;
    if (maintenance) deviceInfo.pNext = &feature;
    // Step 7d: tree atlases are ASTC 8x8 files (TreeAssets.atlas). Enable the core feature when the device has it (Vulkan
    // features.adoc: textureCompressionASTC_LDR guarantees ASTC SAMPLED/LINEAR optimal-tiling support); absent = untextured
    // trees, the GLES treeTexture false branch. pEnabledFeatures is allowed here: the pNext chain holds no Features2.
    VkPhysicalDeviceFeatures supportedFeatures{}; vkGetPhysicalDeviceFeatures(physical, &supportedFeatures);
    VkPhysicalDeviceFeatures enabledFeatures{};
    enabledFeatures.textureCompressionASTC_LDR = supportedFeatures.textureCompressionASTC_LDR;
    deviceInfo.pEnabledFeatures = &enabledFeatures;
    result = vkCreateDevice(physical, &deviceInfo, nullptr, &device);
    if (result != VK_SUCCESS) return failure("create_device", result);
    record("vk.features astc=" + std::to_string(enabledFeatures.textureCompressionASTC_LDR));
    volkLoadDeviceTable(&api, device); api.vkGetDeviceQueue(device, queueFamily, 0, &queue);
    if (flat) {
        result = flat->initialize(instance, physical, device);
        if (result != VK_SUCCESS) return failure("flat_allocate", result);
        record("vk.prepare phase=reserved jobs=1 result=0");
    }
    if (map) {
        result = map->initialize(instance, physical, device, enabledFeatures.textureCompressionASTC_LDR == VK_TRUE);
        if (result != VK_SUCCESS) return failure("map_allocate", result);
        record("vk.map phase=initialized stencil_format=" + std::to_string(map->stencilFormat()));
    }
    for (auto& frame : frames) {
        VkCommandPoolCreateInfo pool{}; pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO; pool.queueFamilyIndex = queueFamily;
        result = api.vkCreateCommandPool(device, &pool, nullptr, &frame.pool);
        if (result != VK_SUCCESS) return failure("create_command_pool", result);
        VkCommandBufferAllocateInfo allocate{}; allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocate.commandPool = frame.pool; allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; allocate.commandBufferCount = 1;
        result = api.vkAllocateCommandBuffers(device, &allocate, &frame.command);
        if (result != VK_SUCCESS) return failure("allocate_commands", result);
        VkSemaphoreCreateInfo semaphore{}; semaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        result = api.vkCreateSemaphore(device, &semaphore, nullptr, &frame.acquired);
        if (result != VK_SUCCESS) return failure("create_acquire_semaphore", result);
        VkFenceCreateInfo fence{}; fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO; fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        result = api.vkCreateFence(device, &fence, nullptr, &frame.submitted);
        if (result != VK_SUCCESS) return failure("create_submit_fence", result);
    }
    return makeSwapchain(width, height);
}

// Purpose: replace only lost surface children while retaining a healthy logical device.
// Invocation: first redraw after the Java surface owner confirms a usable holder again.
// Contract: retire readers before surface destruction; recheck presentation on the replacement.
// A loss before device creation restarts initialization after partial-owner cleanup. No stale
// swapchain is reused, and an unavailable replacement stays SurfaceLost until a later callback.
// Verification: injected query/acquire/present losses check surface replacement and device identity.
WsiResult VulkanClearRenderer::restoreSurface(uint32_t width, uint32_t height) {
    if (!device) {
        WsiResult retired = shutdownLocked();
        if (retired.action != WsiAction::Presented) return retired;
        surfaceLost = false;
        return initializeLocked(width, height, false);
    }
    WsiResult retired = retireSwapchain();
    if (retired.action != WsiAction::Presented) return retired;
    if (surface) vkDestroySurfaceKHR(instance, surface, nullptr);
    surface = VK_NULL_HANDLE;
    VkResult result = surfaceFactory(instance, &surface);
    if (result != VK_SUCCESS) return failure("recreate_surface", result);
    VkBool32 supported = VK_FALSE;
    result = vkGetPhysicalDeviceSurfaceSupportKHR(physical, queueFamily, surface, &supported);
    if (result != VK_SUCCESS) return failure("recreated_present_support", result);
    if (!supported) return failure("recreated_present_unsupported", VK_ERROR_FEATURE_NOT_PRESENT);
    surfaceLost = false;
    record("vk.lifecycle op=recreate_surface device_retained=1 result=0");
    return makeSwapchain(width, height);
}

// Purpose: query every WSI choice and rebuild only after the previous generation retires.
// Invocation: initialize/resize/OUT_OF_DATE/SUBOPTIMAL on render owner. Contract: zero extent
// suspends; FIFO and UNORM avoid accidental gamma conversion. This diagnostic render pass
// has one sample/no depth; full stencil/depth/MSAA/composition belong to later gates.
// Verification: host extent/image-count/alpha/transform and partial-allocation failure checks.
WsiResult VulkanClearRenderer::makeSwapchain(uint32_t width, uint32_t height) {
    if (!width || !height) return {WsiAction::Deferred, VK_SUCCESS, "zero_extent"};
    WsiResult retired = retireSwapchain();
    if (retired.action != WsiAction::Presented) return retired;
    VkSurfaceCapabilitiesKHR caps{};
    VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps);
    if (result != VK_SUCCESS) return failure("surface_capabilities", result);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return failure("surface_color_usage", VK_ERROR_FORMAT_NOT_SUPPORTED);
    extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (!extent.width || !extent.height) return {WsiAction::Deferred, VK_SUCCESS, "zero_surface_extent"};
    // Purpose: match Android's pre-rotation tag with both target axes and clip geometry.
    // Invocation: every swapchain recreation. Contract: capabilities describe logical window
    // size; quarter-turn image dimensions use natural orientation. Reject unspecified tags.
    // Verification: Android CTS sizing contract, eight-way WSI and projection tests.
    preTransform = caps.currentTransform;
    if (!known_surface_transform(preTransform) || !(caps.supportedTransforms & preTransform))
        return failure("surface_transform", VK_ERROR_FEATURE_NOT_PRESENT);
    logicalExtent = extent;
    if (surface_swaps_axes(preTransform)) std::swap(extent.width,extent.height);
    if (extent.width < caps.minImageExtent.width || extent.height < caps.minImageExtent.height ||
            extent.width > caps.maxImageExtent.width || extent.height > caps.maxImageExtent.height)
        return failure("surface_transform_extent", VK_ERROR_FORMAT_NOT_SUPPORTED);
    std::vector<VkSurfaceFormatKHR> formats;
    result = list(formats, [&](uint32_t* n, VkSurfaceFormatKHR* p) { return vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, n, p); });
    if (result != VK_SUCCESS) return failure("surface_formats", result);
    VkSurfaceFormatKHR selected{}; selected.format = VK_FORMAT_UNDEFINED;
    for (const auto& candidate : formats) {
        if (candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
                (candidate.format == VK_FORMAT_B8G8R8A8_UNORM || candidate.format == VK_FORMAT_R8G8B8A8_UNORM ||
                 (formats.size() == 1 && candidate.format == VK_FORMAT_UNDEFINED))) {
            selected = candidate;
            if (selected.format == VK_FORMAT_UNDEFINED) selected.format = VK_FORMAT_R8G8B8A8_UNORM;
            break;
        }
    }
    if (selected.format == VK_FORMAT_UNDEFINED) return failure("surface_unorm_format", VK_ERROR_FORMAT_NOT_SUPPORTED);
    format = selected.format;
    std::vector<VkPresentModeKHR> modes;
    result = list(modes, [&](uint32_t* n, VkPresentModeKHR* p) { return vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, n, p); });
    if (result != VK_SUCCESS) return failure("present_modes", result);
    if (std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_FIFO_KHR) == modes.end()) return failure("fifo_missing", VK_ERROR_INITIALIZATION_FAILED);
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (auto candidate : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
        if (caps.supportedCompositeAlpha & candidate) { alpha = candidate; break; }
    if (!(caps.supportedCompositeAlpha & alpha)) return failure("surface_alpha", VK_ERROR_INITIALIZATION_FAILED);
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);
    VkSwapchainCreateInfoKHR info{}; info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = surface; info.minImageCount = count; info.imageFormat = format; info.imageColorSpace = selected.colorSpace;
    info.imageExtent = extent; info.imageArrayLayers = 1; info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE; info.preTransform = preTransform;
    info.compositeAlpha = alpha; info.presentMode = VK_PRESENT_MODE_FIFO_KHR; info.clipped = VK_TRUE;
    result = api.vkCreateSwapchainKHR(device, &info, nullptr, &swapchain);
    if (result != VK_SUCCESS) return failure("create_swapchain", result);
    std::vector<VkImage> handles;
    result = list(handles, [&](uint32_t* n, VkImage* p) { return api.vkGetSwapchainImagesKHR(device, swapchain, n, p); });
    if (result != VK_SUCCESS || handles.empty()) return failure("swapchain_images", result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result);
    images.resize(handles.size());
    VkAttachmentDescription color{}; color.format = format; color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference reference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{}; subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1; subpass.pColorAttachments = &reference;
    VkSubpassDependency dependency{}; dependency.srcSubpass = VK_SUBPASS_EXTERNAL; dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    // Map mode: one stencil image per swapchain extent, shared by both frame slots. Its load-op clear
    // and the path pipelines' stencil writes must wait for the previous submission's stencil writes
    // (Khronos synchronization example "swapchain image with depth attachment"): external->0 over the
    // early+late fragment-test stages. The stencil is never stored or sampled after the pass.
    VkAttachmentDescription attachments[2]{color, {}};
    VkAttachmentReference stencilReference{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDependency dependencies[2]{dependency, {}};
    if (map) {
        attachments[1].format = map->stencilFormat(); attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[1].loadOp = attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachments[1].storeOp = attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachments[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        subpass.pDepthStencilAttachment = &stencilReference;
        dependencies[1].srcSubpass = VK_SUBPASS_EXTERNAL; dependencies[1].dstSubpass = 0;
        dependencies[1].srcStageMask = dependencies[1].dstStageMask =
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dependencies[1].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dependencies[1].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    VkRenderPassCreateInfo pass{}; pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    pass.attachmentCount = map ? 2 : 1; pass.pAttachments = attachments; pass.subpassCount = 1; pass.pSubpasses = &subpass;
    pass.dependencyCount = map ? 2 : 1; pass.pDependencies = dependencies;
    result = api.vkCreateRenderPass(device, &pass, nullptr, &renderPass);
    if (result != VK_SUCCESS) return failure("create_render_pass", result);
    if (map) {
        result = map->target(renderPass, extent.width, extent.height);
        if (result != VK_SUCCESS) return failure("map_target", result);
    }
    for (size_t i = 0; i < handles.size(); ++i) {
        Image& image = images[i]; image.image = handles[i];
        VkImageViewCreateInfo view{}; view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image = image.image; view.viewType = VK_IMAGE_VIEW_TYPE_2D; view.format = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        result = api.vkCreateImageView(device, &view, nullptr, &image.view);
        if (result != VK_SUCCESS) return failure("create_image_view", result);
        VkFramebufferCreateInfo framebuffer{}; framebuffer.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        VkImageView views[2]{image.view, map ? map->stencilView() : VK_NULL_HANDLE};
        framebuffer.renderPass = renderPass; framebuffer.attachmentCount = map ? 2 : 1; framebuffer.pAttachments = views;
        framebuffer.width = extent.width; framebuffer.height = extent.height; framebuffer.layers = 1;
        result = api.vkCreateFramebuffer(device, &framebuffer, nullptr, &image.framebuffer);
        if (result != VK_SUCCESS) return failure("create_framebuffer", result);
        VkSemaphoreCreateInfo semaphore{}; semaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        result = api.vkCreateSemaphore(device, &semaphore, nullptr, &image.rendered);
        if (result != VK_SUCCESS) return failure("create_present_semaphore", result);
        if (maintenance) {
            VkFenceCreateInfo fence{}; fence.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            result = api.vkCreateFence(device, &fence, nullptr, &image.presented);
            if (result != VK_SUCCESS) return failure("create_present_fence", result);
        }
    }
    if (flat) {
        result = flat->target(renderPass, VK_SAMPLE_COUNT_1_BIT);
        if (result != VK_SUCCESS) return failure("flat_pipeline", result);
    }
    recreate = false;
    requestedWidth = width; requestedHeight = height;
    record("vk.swapchain width=" + std::to_string(extent.width) + " height=" + std::to_string(extent.height) +
        " format=" + std::to_string(format) + " colorspace=" + std::to_string(selected.colorSpace) +
        " images=" + std::to_string(images.size()) + " samples=1 clear_only=" + std::to_string(flat || map ? 0 : 1) +
        " map=" + std::to_string(map ? 1 : 0) +
        " logical_w=" + std::to_string(logicalExtent.width) + " logical_h=" + std::to_string(logicalExtent.height) +
        " transform=" + std::to_string(preTransform));
    return {WsiAction::Presented, VK_SUCCESS, "swapchain_ready"};
}

// Purpose: submit one clear without blocking the UI or declaring a timeout fatal.
// Invocation: coalesced on-demand render callback. Contract: consume SUBOPTIMAL acquisition,
// defer on finite waits, reset fence only immediately before submit, image-indexed present signal.
// Verification: host result matrix asserts calls/order and no reset on failed acquisition.
WsiResult VulkanClearRenderer::draw(uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    if (!width || !height) return {WsiAction::Deferred, VK_SUCCESS, "suspended"};
    if (instance) volkLoadInstanceOnly(instance);
    if (deviceLost) return failure("device_lost", VK_ERROR_DEVICE_LOST);
    if (surfaceLost) {
        WsiResult restored = restoreSurface(width, height);
        if (restored.action != WsiAction::Presented) return restored;
    }
    if (!device || !surface) return {WsiAction::Deferred, VK_SUCCESS, "suspended"};
    if (flat) {
        VkResult prepared = flat->ready();
        if (prepared == VK_NOT_READY) return {WsiAction::Deferred, prepared, "flat_prepare"};
        if (prepared != VK_SUCCESS) return failure("flat_prepare", prepared);
        if (!submitSerial) record(flat->record());
    }
    if (!swapchain || recreate || width != requestedWidth || height != requestedHeight) {
        WsiResult made = makeSwapchain(width, height);
        if (made.action != WsiAction::Presented) return made;
    }
    Frame& frame = frames[currentFrame];
    VkResult result = VK_SUCCESS;
    if (frame.submitPending) {
        result = api.vkWaitForFences(device, 1, &frame.submitted, VK_TRUE, kWaitNs);
        if (result == VK_TIMEOUT) return {WsiAction::Deferred, result, "submit_fence"};
        if (result != VK_SUCCESS) return failure("submit_fence", result);
        frame.submitPending = false;
    }
    // Map mode: this slot's fence is observed, so every submit up to its serial finished (one queue,
    // in-order). Publish finished fills, start the next one, free fence-retired paths.
    if (map) {
        map->completed(frame.serial);
        map->pump();
        if (map->failure() != VK_SUCCESS) return failure("map_prepare", map->failure());
    }
    if (!frame.acquirePending) {
        result = api.vkAcquireNextImageKHR(device, swapchain, kAcquireWaitNs, frame.acquired, VK_NULL_HANDLE, &frame.acquiredIndex);
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) return failure("acquire", result);
        frame.acquirePending = true; frame.suboptimal = result == VK_SUBOPTIMAL_KHR;
    }
    uint32_t index = frame.acquiredIndex;
    if (index >= images.size()) return failure("acquire_index", VK_ERROR_INITIALIZATION_FAILED);
    Image& image = images[index];
    // Reacquiring this image and consuming its acquire signal protects its present semaphore.
    // An enabled present fence must also complete before resetting that fence itself.
    if (maintenance && image.presentPending) {
        result = api.vkWaitForFences(device, 1, &image.presented, VK_TRUE, kWaitNs);
        // Keep this acquired slot across finite waits. A later draw resumes it, rather
        // than acquiring again with an already signaled semaphore or declaring failure.
        if (result == VK_TIMEOUT) return {WsiAction::Deferred, result, "acquired_present_fence"};
        if (result != VK_SUCCESS) return failure("acquired_present_fence", result);
        image.presentPending = false;
    }
    result = api.vkResetCommandPool(device, frame.pool, 0);
    if (result != VK_SUCCESS) return failure("reset_command_pool", result);
    VkCommandBufferBeginInfo begin{}; begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    result = api.vkBeginCommandBuffer(frame.command, &begin);
    if (result != VK_SUCCESS) return failure("begin_commands", result);
    VkClearValue clear{}; clear.color.float32[0] = 0.08f; clear.color.float32[1] = 0.22f;
    clear.color.float32[2] = 0.34f; clear.color.float32[3] = 1.f;
    if (flat) { clear.color.float32[0] = 249.f/255; clear.color.float32[1] = 245.f/255; clear.color.float32[2] = 237.f/255; }
    if (map) {
        uint32_t c = map->clearColour();
        clear.color.float32[0] = ((c >> 16) & 255) / 255.f; clear.color.float32[1] = ((c >> 8) & 255) / 255.f;
        clear.color.float32[2] = (c & 255) / 255.f;
    }
    VkClearValue clears[2]{clear, {}};
    clears[1].depthStencil = {1.f, 0};
    VkRenderPassBeginInfo render{}; render.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    render.renderPass = renderPass; render.framebuffer = image.framebuffer; render.renderArea.extent = extent;
    render.clearValueCount = map ? 2 : 1; render.pClearValues = clears;
    // Step 9: new Satellite textures (copy + mip blits) are recorded first, outside any render pass.
    // Step 7b: the frame slot picks the building lighting uniform slot (two, like `frames`). VK_NOT_READY (a slot still read
    // by an unobserved submit; the map recorded nothing) puts this frame off like acquired_present_fence; any other result is
    // fatal (requested 3D buildings are never dropped). The recording is ended before the next draw's pool reset (NVIDIA
    // guidance in Mesa MR 27220: End, then Reset, a recording command buffer) and the map forgets its prepared slots.
    if (map) {
        VkResult uploads = map->encodeUploads(frame.command, currentFrame);
        if (uploads != VK_SUCCESS) {
            // Codex review 2026-12-10: an end failure must not hide behind the transient VK_NOT_READY (Dawn wraps
            // vkEndCommandBuffer in CheckVkSuccess; a failed end leaves the buffer invalid, reset by the next pool reset).
            const VkResult ended = api.vkEndCommandBuffer(frame.command); map->discardRecording();
            if (ended != VK_SUCCESS) {
                record("vk.map encode_uploads=" + std::to_string(uploads) + " end=" + std::to_string(ended));
                return failure("map_end_after_uploads", ended);
            }
            if (uploads == VK_NOT_READY) return {WsiAction::Deferred, uploads, "map_building_slot"};
            return failure("map_encode_uploads", uploads);
        }
    }
    // Step 6b fades: the layer pass (GLES beginLayer..endLayer) is recorded before the swapchain pass.
    if (map) map->encodeLayer(frame.command, extent.width, extent.height, logicalExtent.width, logicalExtent.height, preTransform);
    api.vkCmdBeginRenderPass(frame.command, &render, VK_SUBPASS_CONTENTS_INLINE);
    if (flat) flat->draw(frame.command, extent.width, extent.height, flatView.push(logicalExtent.width,logicalExtent.height,preTransform));
    if (map) map->encode(frame.command, extent.width, extent.height, logicalExtent.width, logicalExtent.height, preTransform);
    // GLES composite(): fading tiles over their predecessors, then the outgoing scene over everything.
    if (map) map->composite(frame.command, image.framebuffer, extent.width, extent.height, logicalExtent.width,
                            logicalExtent.height, preTransform);
    api.vkCmdEndRenderPass(frame.command);
    result = api.vkEndCommandBuffer(frame.command);
    // Step 7b: a recorded-but-never-submitted command buffer must not count as the building sky-cube upload.
    if (result != VK_SUCCESS) { if (map) map->discardRecording(); return failure("end_commands", result); }
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit{}; submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.waitSemaphoreCount = 1; submit.pWaitSemaphores = &frame.acquired; submit.pWaitDstStageMask = &stage;
    submit.commandBufferCount = 1; submit.pCommandBuffers = &frame.command;
    submit.signalSemaphoreCount = 1; submit.pSignalSemaphores = &image.rendered;
    result = api.vkResetFences(device, 1, &frame.submitted);
    if (result != VK_SUCCESS) { if (map) map->discardRecording(); return failure("reset_submit_fence", result); }
    result = api.vkQueueSubmit(queue, 1, &submit, frame.submitted);
    if (result != VK_SUCCESS) { if (map) map->discardRecording(); return failure("submit", result); }
    frame.submitPending = true; frame.acquirePending = false;
    // Purpose: correlate actual submissions with protected frame/image slots, without
    // per-draw upload logging. Invocation: successful submit, first and once per second.
    // Contract: serial increments only after queue success; this is not display completion.
    // Verification: injected submit failures and real flat draw/readback checks.
    ++submitSerial;
    frame.serial = submitSerial;
    if (map) map->submitted(submitSerial);
    uint64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (!lastSubmitReport || now - lastSubmitReport >= 1'000'000'000) {
        record("vk.submit serial=" + std::to_string(submitSerial) + " frame_slot=" + std::to_string(currentFrame) +
            " image_slot=" + std::to_string(index) + " geometry_draws=" + std::to_string(flat ? 1 : 0) + " result=0");
        if (map) {
            record(map->stats());
            if (auto queueRecord = map->queueStats(); !queueRecord.empty()) record(queueRecord);
            record(map->satelliteStats());
        }
        lastSubmitReport = now;
    }
    VkSwapchainPresentFenceInfoEXT presentFence{}; presentFence.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT;
    presentFence.swapchainCount = 1; presentFence.pFences = &image.presented;
    if (maintenance) {
        result = api.vkResetFences(device, 1, &image.presented);
        if (result != VK_SUCCESS) return failure("reset_present_fence", result);
    }
    VkPresentInfoKHR present{}; present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present.waitSemaphoreCount = 1; present.pWaitSemaphores = &image.rendered;
    present.swapchainCount = 1; present.pSwapchains = &swapchain; present.pImageIndices = &index;
    if (maintenance) present.pNext = &presentFence;
    presenting.store(true);
    result = api.vkQueuePresentKHR(queue, &present);
    presenting.store(false);
    currentFrame = (currentFrame + 1) % frames.size();
    // OUT_OF_DATE/SURFACE_LOST present requests still enqueue their semaphore waits.
    image.presentPending = maintenance && (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR ||
        result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR);
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) return failure("present", result);
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR || frame.suboptimal) {
        recreate = true; return {WsiAction::Recreate, result, "present"};
    }
    return {WsiAction::Presented, result, "present"};
}

// Purpose: central retirement gate shared by resize, loss, pause, switch and detach.
// Invocation: render owner only. Contract: finite fence checks preserve pending objects;
// present-fence extension provides WSI completion, otherwise documented idle compatibility
// is used off UI. DEVICE_LOST cancels normal completion waits, never reuses mapped data.
// Verification: injected cleanup order and timeout retention; physical driver hangs cannot
// be recovered in process and may prevent the driver's idle compatibility call returning.
WsiResult VulkanClearRenderer::retireSwapchain() {
    if (!device) return {WsiAction::Presented, VK_SUCCESS, "no_device"};
    if (!deviceLost) {
        for (auto& frame : frames) {
            // A reset fence whose submit failed has no signal operation. Never wait on it.
            // Acquired signals are external work: consume them in a fence-protected empty
            // submission even when recording/submit failed or a resize cancels this frame.
            if (frame.acquirePending) {
                VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                VkSubmitInfo drain{}; drain.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                drain.waitSemaphoreCount = 1; drain.pWaitSemaphores = &frame.acquired; drain.pWaitDstStageMask = &stage;
                VkResult result = api.vkResetFences(device, 1, &frame.submitted);
                if (result == VK_SUCCESS) result = api.vkQueueSubmit(queue, 1, &drain, frame.submitted);
                if (result == VK_ERROR_DEVICE_LOST) { deviceLost = true; break; }
                if (result != VK_SUCCESS) return failure("retire_acquire_drain", result);
                frame.acquirePending = false; frame.submitPending = true;
            }
            if (frame.submitPending) {
                VkResult result = api.vkWaitForFences(device, 1, &frame.submitted, VK_TRUE, kWaitNs);
                if (result == VK_TIMEOUT) return {WsiAction::Deferred, result, "retire_submit"};
                if (result == VK_ERROR_DEVICE_LOST) { deviceLost = true; break; }
                if (result != VK_SUCCESS) return failure("retire_submit", result);
                frame.submitPending = false;
            }
        }
        for (const auto& image : images) if (!deviceLost && image.presentPending) {
            VkResult result = api.vkWaitForFences(device, 1, &image.presented, VK_TRUE, kWaitNs);
            if (result == VK_TIMEOUT) return {WsiAction::Deferred, result, "retire_present"};
            if (result == VK_ERROR_DEVICE_LOST) { deviceLost = true; break; }
            if (result != VK_SUCCESS) return failure("retire_present", result);
        }
        if (!deviceLost && !maintenance && swapchain) {
            VkResult result = api.vkQueueWaitIdle(queue);
            if (result == VK_ERROR_DEVICE_LOST) deviceLost = true;
            else if (result != VK_SUCCESS) return failure("retire_idle", result);
        }
        // Every frame-slot submit fence above was observed, so every map submission has finished.
        if (map && !deviceLost) map->completed(submitSerial);
    }
    // Purpose: identify immutable geometry's last submission only after retirement gates.
    // Invocation: successful retirement, before destroying readers. Contract: device loss
    // is distinguished from completed fences; this never claims displayed pixels.
    // Verification: WSI wait/destroy-order matrix and real flat byte/guard tests.
    if (swapchain) record("vk.retire last_use_serial=" + std::to_string(submitSerial) +
        " completion=" + (deviceLost ? "device_lost" : "fences_complete"));
    for (auto& image : images) {
        if (image.framebuffer) api.vkDestroyFramebuffer(device, image.framebuffer, nullptr);
        if (image.view) api.vkDestroyImageView(device, image.view, nullptr);
        if (image.rendered) api.vkDestroySemaphore(device, image.rendered, nullptr);
        if (image.presented) api.vkDestroyFence(device, image.presented, nullptr);
    }
    images.clear();
    if (flat) flat->releaseTarget();
    if (map) map->releaseTarget();
    if (renderPass) api.vkDestroyRenderPass(device, renderPass, nullptr);
    renderPass = VK_NULL_HANDLE;
    if (swapchain) api.vkDestroySwapchainKHR(device, swapchain, nullptr);
    swapchain = VK_NULL_HANDLE;
    return {WsiAction::Presented, VK_SUCCESS, "retired"};
}
WsiResult VulkanClearRenderer::shutdownLocked() {
    if (flat && !flat->cancelPreparation()) return {WsiAction::Deferred, VK_NOT_READY, "retire_mapped_writer"};
    if (instance) volkLoadInstanceOnly(instance);
    WsiResult retired = retireSwapchain();
    if (retired.action != WsiAction::Presented) return retired;
    // Map queue keeps an active fill writer / unfinished readers alive; retry close on a later call.
    if (map && !map->shutdown(deviceLost)) return {WsiAction::Deferred, VK_NOT_READY, "retire_map_writer"};
    if (flat) flat->shutdown();
    if (device) {
        for (auto& frame : frames) {
            if (frame.pool) api.vkDestroyCommandPool(device, frame.pool, nullptr);
            if (frame.acquired) api.vkDestroySemaphore(device, frame.acquired, nullptr);
            if (frame.submitted) api.vkDestroyFence(device, frame.submitted, nullptr);
            frame = {};
        }
        api.vkDestroyDevice(device, nullptr); device = VK_NULL_HANDLE;
    }
    if (surface) vkDestroySurfaceKHR(instance, surface, nullptr);
    surface = VK_NULL_HANDLE;
    if (messenger) vkDestroyDebugUtilsMessengerEXT(instance, messenger, nullptr);
    messenger = VK_NULL_HANDLE;
    if (instance) vkDestroyInstance(instance, nullptr);
    instance = VK_NULL_HANDLE;
    record("vk.lifecycle op=destroy result=0");
    return {WsiAction::Presented, VK_SUCCESS, "destroyed"};
}
WsiResult VulkanClearRenderer::shutdown() {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    return shutdownLocked();
}
}
