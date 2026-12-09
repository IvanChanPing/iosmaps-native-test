#include "vulkan_probe.hpp"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <sstream>
#include <vector>

namespace iosmaps {
namespace {
// Purpose: consume the two-call enumeration contract even when its count changes.
// Invocation: extension/device queries below. Contract: bounded storage and four
// fresh count/data attempts; an unstable list is reported, never accepted partially.
// Verification: host dispatch changes count between calls and returns VK_INCOMPLETE.
template<class T, class Query>
VkResult enumerate(std::vector<T>& values, Query query) {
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
    values.clear();
    return VK_INCOMPLETE;
}
bool has(const std::vector<VkExtensionProperties>& extensions, const char* name) {
    for (const auto& extension : extensions)
        if (std::strcmp(extension.extensionName, name) == 0) return true;
    return false;
}
struct Instance {
    VkInstance handle = VK_NULL_HANDLE;
    ~Instance() { if (handle) vkDestroyInstance(handle, nullptr); }
};

// Purpose: reject devices that cannot represent the existing map's resource families.
// Invocation: each enumerated hardware device. Contract: format feature flags plus
// image-usage queries, stencil/MSAA intersection, shader ASTC feature and basic limits.
// No mapped-memory assumption or optional Vulkan1.3 feature is imposed.
// Verification: host matrix removes individual formats, features and queue capabilities.
bool inspect_device(VkPhysicalDevice device, VulkanProbeResult& out, bool allowCpu) {
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device, &properties);
    out.deviceVersion = properties.apiVersion; out.driverVersion = properties.driverVersion;
    out.device = properties.deviceName;
    out.stage = "device_api";
    if (properties.apiVersion < VK_API_VERSION_1_1) return false;
    out.stage = "hardware";
    out.cpuDevice = allowCpu && properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    if (!out.cpuDevice && properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
        properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) return false;
    out.stage = "device_extensions";
    std::vector<VkExtensionProperties> extensions;
    out.result = enumerate(extensions, [&](uint32_t* n, VkExtensionProperties* p) {
        return vkEnumerateDeviceExtensionProperties(device, nullptr, n, p);
    });
    if (out.result != VK_SUCCESS || !has(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) return false;
    out.stage = "graphics_queue";
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    if (!count || count > 4096) return false;
    std::vector<VkQueueFamilyProperties> queues(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, queues.data());
    queues.resize(count);
    bool graphics = false;
    for (const auto& q : queues) graphics |= q.queueCount && (q.queueFlags & VK_QUEUE_GRAPHICS_BIT);
    if (!graphics) return false;
    out.stage = "limits";
    const auto& limits = properties.limits;
    if (limits.maxImageDimension2D < 4096 || limits.maxUniformBufferRange < 16384 ||
        limits.maxPerStageDescriptorSamplers < 8 || limits.maxVertexInputAttributes < 8) return false;
    out.stage = "astc_feature";
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(device, &features);
    if (!features.textureCompressionASTC_LDR) return false;
    const VkFormat sampled[] = {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM,
        VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_ASTC_4x4_UNORM_BLOCK};
    for (VkFormat format : sampled) {
        out.stage = "sampled_format_" + std::to_string(format);
        VkFormatProperties flags{};
        vkGetPhysicalDeviceFormatProperties(device, format, &flags);
        const auto required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if ((flags.optimalTilingFeatures & required) != required) return false;
        VkImageFormatProperties image{};
        out.result = vkGetPhysicalDeviceImageFormatProperties(device, format, VK_IMAGE_TYPE_2D,
            VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, &image);
        if (out.result != VK_SUCCESS || image.maxExtent.width < 4096 || image.maxExtent.height < 4096) return false;
    }
    const VkFormat vertices[] = {VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16A16_SINT,
        VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
    for (VkFormat format : vertices) {
        out.stage = "vertex_format_" + std::to_string(format);
        VkFormatProperties flags{};
        vkGetPhysicalDeviceFormatProperties(device, format, &flags);
        if (!(flags.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) return false;
    }
    out.stage = "color_attachment";
    VkImageFormatProperties color{};
    out.result = vkGetPhysicalDeviceImageFormatProperties(device, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &color);
    if (out.result != VK_SUCCESS) return false;
    out.stage = "depth_stencil";
    const VkFormat depths[] = {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
    for (VkFormat format : depths) {
        VkImageFormatProperties depth{};
        out.result = vkGetPhysicalDeviceImageFormatProperties(device, format, VK_IMAGE_TYPE_2D,
            VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 0, &depth);
        if (out.result != VK_SUCCESS) continue;
        const auto samples = color.sampleCounts & depth.sampleCounts & limits.framebufferColorSampleCounts &
            limits.framebufferDepthSampleCounts & limits.framebufferStencilSampleCounts;
        if (!(samples & VK_SAMPLE_COUNT_1_BIT)) continue;
        out.depthFormat = format; out.samples = samples;
        out.ok = true; out.stage = "preliminary_ok"; out.result = VK_SUCCESS;
        return true;
    }
    return false;
}
}

VulkanProbeResult inspect_vulkan_loader(bool allowCpu) {
    VulkanProbeResult out;
    if (!vkCreateInstance || !vkEnumerateInstanceExtensionProperties) {
        out.result = VK_ERROR_INITIALIZATION_FAILED; return out;
    }
    out.stage = "loader_version"; out.loaderVersion = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion) {
        out.result = vkEnumerateInstanceVersion(&out.loaderVersion);
        if (out.result != VK_SUCCESS) return out;
    }
    if (out.loaderVersion < VK_API_VERSION_1_1) return out;
    out.stage = "instance_extensions";
    std::vector<VkExtensionProperties> extensions;
    out.result = enumerate(extensions, [](uint32_t* n, VkExtensionProperties* p) {
        return vkEnumerateInstanceExtensionProperties(nullptr, n, p);
    });
    if (out.result != VK_SUCCESS) return out;
    // Platform string is intentional: host tests query Android capability without
    // constructing an ANativeWindow. Production CMake enables the Android entrypoints.
    const char* required[] = {VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_android_surface"};
    for (const char* name : required) if (!has(extensions, name)) { out.stage += std::string("_") + name; return out; }
    out.stage = "create_instance";
    VkApplicationInfo app{}; app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "Native Map capability probe"; app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app; info.enabledExtensionCount = 2; info.ppEnabledExtensionNames = required;
    Instance instance;
    out.result = vkCreateInstance(&info, nullptr, &instance.handle);
    if (out.result != VK_SUCCESS) return out;
    volkLoadInstanceOnly(instance.handle);
    out.stage = "physical_devices";
    std::vector<VkPhysicalDevice> devices;
    out.result = enumerate(devices, [&](uint32_t* n, VkPhysicalDevice* p) {
        return vkEnumeratePhysicalDevices(instance.handle, n, p);
    });
    if (out.result != VK_SUCCESS || devices.empty()) return out;
    for (auto device : devices) {
        VulkanProbeResult candidate; candidate.loaderVersion = out.loaderVersion;
        if (inspect_device(device, candidate, allowCpu)) return candidate;
        out = std::move(candidate);
    }
    return out;
}

std::mutex& vulkan_dispatch_mutex() {
    static std::mutex mutex;
    return mutex;
}

VulkanProbeResult probe_vulkan(bool allowCpu) {
    std::lock_guard<std::mutex> lock(vulkan_dispatch_mutex());
    static const VkResult initialized = volkInitialize();
    if (initialized != VK_SUCCESS) { VulkanProbeResult out; out.result = initialized; return out; }
    return inspect_vulkan_loader(allowCpu);
}

std::string VulkanProbeResult::record() const {
    std::string safe = device.substr(0, 96);
    for (char& c : safe) if (c <= ' ' || c == '=') c = '_';
    std::ostringstream text;
    text << "ok=" << (ok ? 1 : 0) << " stage=" << stage << " result=" << result
         << " loader=" << loaderVersion << " deviceApi=" << deviceVersion
         << " driver=" << driverVersion << " device=" << safe
         << " depth=" << depthFormat << " samples=" << samples;
    if (cpuDevice) text << " cpu=1";
    return text.str();
}
}
