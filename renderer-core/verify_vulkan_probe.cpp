#include "vulkan_probe.hpp"
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <vector>

// Purpose: test production Vulkan queries through volk's documented custom loader.
// Invocation: host g++ with vulkan_probe.cpp and pinned volk.c, no Android build.
// Contract: no fabricated map fixtures; only driver capabilities are injected. Each
// failure must identify its precise stage and release every created instance.
// Verification: missing loader/version/devices/extensions/queues/formats/features,
// changing enumeration, exact VkResult, multi-device choice and bounded diagnostics.
namespace {
struct Scenario {
    bool versionEntry = true, instanceExtension = true, deviceExtension = true;
    bool graphics = true, astc = true, noDevices = false, cpu = false, secondHardware = false;
    bool incompleteOnce = false, incompleteAlways = false, limits = true;
    VkFormat missingFormat = VK_FORMAT_UNDEFINED;
    uint32_t version = VK_API_VERSION_1_1, deviceVersion = VK_API_VERSION_1_1;
    VkResult create = VK_SUCCESS, enumeration = VK_SUCCESS;
    int dataCalls = 0, created = 0, destroyed = 0;
} scenario;
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
VKAPI_ATTR VkResult VKAPI_CALL version(uint32_t* value) { *value = scenario.version; return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL instance_extensions(const char*, uint32_t* n, VkExtensionProperties* p) {
    const uint32_t total = scenario.instanceExtension ? 2 : 1;
    if (!p) { *n = total; return VK_SUCCESS; }
    const char* names[] = {VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_android_surface"};
    for (uint32_t i = 0; i < std::min(*n, total); ++i) std::strcpy(p[i].extensionName, names[i]);
    *n = total; return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks*, VkInstance* instance) {
    require(info->pApplicationInfo->apiVersion == VK_API_VERSION_1_1, "Requested too high version");
    require(info->enabledExtensionCount == 2, "Required extensions not enabled");
    if (scenario.create != VK_SUCCESS) return scenario.create;
    *instance = reinterpret_cast<VkInstance>(1); scenario.created++; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroy_instance(VkInstance, const VkAllocationCallbacks*) { scenario.destroyed++; }
VKAPI_ATTR VkResult VKAPI_CALL devices(VkInstance, uint32_t* n, VkPhysicalDevice* p) {
    if (scenario.enumeration != VK_SUCCESS) return scenario.enumeration;
    uint32_t total = scenario.noDevices ? 0 : scenario.secondHardware ? 2 : 1;
    if (!p) { *n = total; return VK_SUCCESS; }
    if (scenario.incompleteAlways || (scenario.incompleteOnce && scenario.dataCalls++ == 0)) return VK_INCOMPLETE;
    for (uint32_t i = 0; i < std::min(*n, total); ++i) p[i] = reinterpret_cast<VkPhysicalDevice>(uintptr_t(i + 1));
    *n = total; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL properties(VkPhysicalDevice device, VkPhysicalDeviceProperties* p) {
    *p = {};
    p->apiVersion = scenario.deviceVersion; p->driverVersion = 42;
    p->deviceType = scenario.cpu && device == reinterpret_cast<VkPhysicalDevice>(1)
        ? VK_PHYSICAL_DEVICE_TYPE_CPU : VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    std::strcpy(p->deviceName, "test device=with space");
    p->limits.maxImageDimension2D = scenario.limits ? 4096 : 2048;
    p->limits.maxUniformBufferRange = 16384; p->limits.maxPerStageDescriptorSamplers = 8;
    p->limits.maxVertexInputAttributes = 8;
    p->limits.framebufferColorSampleCounts = p->limits.framebufferDepthSampleCounts =
        p->limits.framebufferStencilSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
}
VKAPI_ATTR VkResult VKAPI_CALL device_extensions(VkPhysicalDevice, const char*, uint32_t* n, VkExtensionProperties* p) {
    if (!p) { *n = scenario.deviceExtension ? 1 : 0; return VK_SUCCESS; }
    std::strcpy(p[0].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME); *n = 1; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL queues(VkPhysicalDevice, uint32_t* n, VkQueueFamilyProperties* p) {
    if (!p) { *n = 1; return; }
    *p = {}; p->queueCount = 1;
    p->queueFlags = scenario.graphics ? VK_QUEUE_GRAPHICS_BIT : VK_QUEUE_COMPUTE_BIT; *n = 1;
}
VKAPI_ATTR void VKAPI_CALL features(VkPhysicalDevice, VkPhysicalDeviceFeatures* p) {
    *p = {}; p->textureCompressionASTC_LDR = scenario.astc;
}
VKAPI_ATTR void VKAPI_CALL formats(VkPhysicalDevice, VkFormat format, VkFormatProperties* p) {
    *p = {};
    if (format == scenario.missingFormat) return;
    p->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    p->bufferFeatures = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
}
VKAPI_ATTR VkResult VKAPI_CALL images(VkPhysicalDevice, VkFormat format, VkImageType, VkImageTiling,
        VkImageUsageFlags, VkImageCreateFlags, VkImageFormatProperties* p) {
    if (format == scenario.missingFormat) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    *p = {}; p->maxExtent = {4096, 4096, 1};
    p->sampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT; return VK_SUCCESS;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL entry(VkInstance, const char* name) {
#define ENTRY(n, f) if (std::strcmp(name, n) == 0) return reinterpret_cast<PFN_vkVoidFunction>(f)
    if (scenario.versionEntry) { ENTRY("vkEnumerateInstanceVersion", version); }
    ENTRY("vkCreateInstance", create_instance);
    ENTRY("vkEnumerateInstanceExtensionProperties", instance_extensions);
    ENTRY("vkDestroyInstance", destroy_instance);
    ENTRY("vkEnumeratePhysicalDevices", devices);
    ENTRY("vkGetPhysicalDeviceProperties", properties);
    ENTRY("vkEnumerateDeviceExtensionProperties", device_extensions);
    ENTRY("vkGetPhysicalDeviceQueueFamilyProperties", queues);
    ENTRY("vkGetPhysicalDeviceFeatures", features);
    ENTRY("vkGetPhysicalDeviceFormatProperties", formats);
    ENTRY("vkGetPhysicalDeviceImageFormatProperties", images);
#undef ENTRY
    return nullptr;
}
int cases = 0;
void check(const char* stage, bool ok = false, bool allowCpu = false) {
    volkInitializeCustom(entry);
    auto result = iosmaps::inspect_vulkan_loader(allowCpu);
    require(result.ok == ok && result.stage == stage, result.record().c_str());
    // N2: only an allowed CPU device is accepted and marked cpu=1 (debug-only TESTAPP_VK_ALLOW_CPU; never Auto).
    bool cpuChosen = allowCpu && scenario.cpu && ok;
    require(result.cpuDevice == cpuChosen && (result.record().find(" cpu=1") != std::string::npos) == cpuChosen,
            "CPU device marking wrong");
    require(scenario.created == scenario.destroyed, "Leaked instance");
    require(result.record().size() < 500 && result.record().find('\n') == std::string::npos, "Unbounded diagnostic");
    cases++;
}
}
int main() {
    try {
        vkCreateInstance = nullptr; vkEnumerateInstanceExtensionProperties = nullptr;
        require(iosmaps::inspect_vulkan_loader().stage == "loader", "Missing loader accepted"); cases++;
        scenario = {}; check("preliminary_ok", true);
        scenario = {}; scenario.versionEntry = false; check("loader_version");
        scenario = {}; scenario.version = VK_API_VERSION_1_0; check("loader_version");
        scenario = {}; scenario.instanceExtension = false; check("instance_extensions_VK_KHR_android_surface");
        scenario = {}; scenario.create = VK_ERROR_INCOMPATIBLE_DRIVER; check("create_instance");
        scenario = {}; scenario.noDevices = true; check("physical_devices");
        scenario = {}; scenario.enumeration = VK_ERROR_OUT_OF_HOST_MEMORY; check("physical_devices");
        scenario = {}; scenario.cpu = true; check("hardware");
        scenario = {}; scenario.cpu = true; check("preliminary_ok", true, true);   // N2: same CPU device, allowed
        scenario = {}; scenario.cpu = true; scenario.secondHardware = true; check("preliminary_ok", true);
        scenario = {}; scenario.deviceVersion = VK_API_VERSION_1_0; check("device_api");
        scenario = {}; scenario.deviceExtension = false; check("device_extensions");
        scenario = {}; scenario.graphics = false; check("graphics_queue");
        scenario = {}; scenario.limits = false; check("limits");
        scenario = {}; scenario.astc = false; check("astc_feature");
        scenario = {}; scenario.missingFormat = VK_FORMAT_R8G8_UNORM;
        check(("sampled_format_" + std::to_string(VK_FORMAT_R8G8_UNORM)).c_str());
        scenario = {}; scenario.missingFormat = VK_FORMAT_R32G32B32_SFLOAT;
        check(("vertex_format_" + std::to_string(VK_FORMAT_R32G32B32_SFLOAT)).c_str());
        scenario = {}; scenario.incompleteOnce = true; check("preliminary_ok", true);
        scenario = {}; scenario.incompleteAlways = true; check("physical_devices");
        require(iosmaps::inspect_vulkan_loader().result == VK_INCOMPLETE, "Enumeration result lost");
        std::cout << "VULKAN_PROBE_PASS cases=" << cases << " instance_cleanup=PASS bounded_records=PASS\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
