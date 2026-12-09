#include "vulkan_clear.hpp"
#include <cstring>
#include <chrono>
#include <future>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>

// Purpose: exercise the production WSI owner with deterministic Vulkan dispatch results.
// Invocation: existing C++17 host recipe with vulkan_clear/probe and pinned volk, no Android build.
// Contract: injected driver only; no fabricated map fixtures or claims about phone pixels. Track
// every owned object, semaphore consumption, fence resets and destruction order. Host handles
// model immediate GPU completion, with explicit timeout/loss injections for pending paths.
// Verification: this executable fails on the first resource/order/result regression.
namespace {
using namespace iosmaps;
struct Driver {
    uintptr_t next = 100;
    std::map<uintptr_t, std::string> alive;
    std::map<VkFence, bool> fences;
    std::map<VkSemaphore, bool> semaphores;
    std::set<VkSemaphore> acquired;
    VkResult acquire = VK_SUCCESS, present = VK_SUCCESS, submit = VK_SUCCESS;
    VkResult formatResult = VK_SUCCESS;
    VkResult supportResult = VK_SUCCESS, capsResult = VK_SUCCESS, modesResult = VK_SUCCESS, createResult = VK_SUCCESS;
    bool queryDataOnly = false;
    bool maintenance = false, noPresent = false, cpu = false, missingLayer = false;
    bool undefinedExtent = false, zeroExtent = false, noFormat = false, failFramebuffer = false;
    int acquireCalls = 0, submits = 0, drains = 0, presents = 0, resets = 0, idle = 0, creates = 0;
    int deviceCreates = 0, surfaceCreates = 0;
    int timeoutWaits = 0;
    int deviceIdle = 0;
    std::set<VkFence> presentFences;
    std::vector<std::string> retirementEvents;
    VkSurfaceTransformFlagBitsKHR transform = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
    VkSurfaceTransformFlagsKHR transforms = 0xff;
    VkExtent2D createdExtent{};
    uint32_t imageIndex = 0;
} driver;
// Purpose: hold an actual production draw inside injected presentation to exercise teardown
// ordering. Invocation: the final concurrency case only. Contract: install before starting
// either worker and remove after joining both; never alter dispatch during an active call.
// Verification: shutdown cannot complete or destroy objects until the presenting call returns.
std::function<void()> presentBarrier;
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<class T> T make(const char* type) {
    auto key = ++driver.next; driver.alive[key] = type; return reinterpret_cast<T>(key);
}
template<class T> void drop(T value, const char* type) {
    auto found = driver.alive.find(reinterpret_cast<uintptr_t>(value));
    require(found != driver.alive.end() && found->second == type, "invalid/double object destruction");
    driver.alive.erase(found);
}
VKAPI_ATTR VkResult VKAPI_CALL version(uint32_t* p) { *p = VK_API_VERSION_1_1; return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL extensions(const char*, uint32_t* n, VkExtensionProperties* p) {
    const char* names[] = {"VK_KHR_surface", "VK_KHR_android_surface", "VK_EXT_debug_utils",
        "VK_EXT_surface_maintenance1", "VK_KHR_get_surface_capabilities2"};
    uint32_t count = driver.maintenance ? 5 : 3;
    if (p) for (uint32_t i = 0; i < count; ++i) std::strcpy(p[i].extensionName, names[i]);
    *n = count; return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL layers(uint32_t* n, VkLayerProperties* p) {
    *n = driver.missingLayer ? 0 : 1;
    if (p && *n) std::strcpy(p[0].layerName, "VK_LAYER_KHRONOS_validation");
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL createInstance(const VkInstanceCreateInfo* p, const VkAllocationCallbacks*, VkInstance* out) {
    require(p->pApplicationInfo->apiVersion == VK_API_VERSION_1_1, "instance API");
    *out = make<VkInstance>("instance"); return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyInstance(VkInstance value, const VkAllocationCallbacks*) { drop(value, "instance"); }
VKAPI_ATTR VkResult VKAPI_CALL physicalDevices(VkInstance, uint32_t* n, VkPhysicalDevice* p) {
    *n = 1; if (p) *p = reinterpret_cast<VkPhysicalDevice>(42); return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL properties(VkPhysicalDevice, VkPhysicalDeviceProperties* p) {
    *p = {}; p->apiVersion = VK_API_VERSION_1_1;
    p->deviceType = driver.cpu ? VK_PHYSICAL_DEVICE_TYPE_CPU : VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
}
// Step 7d (2026-12-10): VulkanClearRenderer queries core features for textureCompressionASTC_LDR. This fake device has no
// optional features (the Khronos mock ICD fills every bool; here all stay VK_FALSE so the untextured path is exercised).
VKAPI_ATTR void VKAPI_CALL features10(VkPhysicalDevice, VkPhysicalDeviceFeatures* p) { *p = {}; }
VKAPI_ATTR void VKAPI_CALL features(VkPhysicalDevice, VkPhysicalDeviceFeatures2* p) {
    static_cast<VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT*>(p->pNext)->swapchainMaintenance1 = VK_TRUE;
}
VKAPI_ATTR VkResult VKAPI_CALL deviceExtensions(VkPhysicalDevice, const char*, uint32_t* n, VkExtensionProperties* p) {
    *n = driver.maintenance ? 2 : 1;
    if (p) { std::strcpy(p[0].extensionName, "VK_KHR_swapchain");
        if (*n > 1) std::strcpy(p[1].extensionName, "VK_EXT_swapchain_maintenance1"); }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL queues(VkPhysicalDevice, uint32_t* n, VkQueueFamilyProperties* p) {
    *n = 1; if (p) { *p = {}; p->queueCount = 1; p->queueFlags = VK_QUEUE_GRAPHICS_BIT; }
}
VKAPI_ATTR VkResult VKAPI_CALL support(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* p) {
    *p = !driver.noPresent; return driver.supportResult;
}
VKAPI_ATTR VkResult VKAPI_CALL capabilities(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR* p) {
    if (driver.capsResult != VK_SUCCESS) return driver.capsResult;
    *p = {}; p->minImageCount = 2; p->maxImageCount = 3;
    p->currentExtent = driver.zeroExtent ? VkExtent2D{0, 0} : driver.undefinedExtent ? VkExtent2D{UINT32_MAX, UINT32_MAX} : VkExtent2D{640, 480};
    p->minImageExtent = {1, 1}; p->maxImageExtent = {4096, 4096};
    p->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    p->currentTransform = driver.transform; p->supportedTransforms = driver.transforms;
    p->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL formats(VkPhysicalDevice, VkSurfaceKHR, uint32_t* n, VkSurfaceFormatKHR* p) {
    if (driver.formatResult != VK_SUCCESS && (!driver.queryDataOnly || p)) return driver.formatResult;
    *n = 1; if (p) *p = {driver.noFormat ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL modes(VkPhysicalDevice, VkSurfaceKHR, uint32_t* n, VkPresentModeKHR* p) {
    if (driver.modesResult != VK_SUCCESS && (!driver.queryDataOnly || p)) return driver.modesResult;
    *n = 1; if (p) *p = VK_PRESENT_MODE_FIFO_KHR; return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL createDevice(VkPhysicalDevice, const VkDeviceCreateInfo* p, const VkAllocationCallbacks*, VkDevice* out) {
    require(p->queueCreateInfoCount == 1 && p->enabledExtensionCount == (driver.maintenance ? 2u : 1u), "device contract");
    require(!p->pEnabledFeatures || !p->pEnabledFeatures->textureCompressionASTC_LDR, "enabled a feature the device lacks");
    *out = make<VkDevice>("device"); driver.deviceCreates++; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyDevice(VkDevice value, const VkAllocationCallbacks*) { drop(value, "device"); }
VKAPI_ATTR void VKAPI_CALL getQueue(VkDevice, uint32_t, uint32_t, VkQueue* out) { *out = reinterpret_cast<VkQueue>(43); }
VKAPI_ATTR VkResult VKAPI_CALL createSwapchain(VkDevice, const VkSwapchainCreateInfoKHR* p, const VkAllocationCallbacks*, VkSwapchainKHR* out) {
    if (driver.createResult != VK_SUCCESS) return driver.createResult;
    require(p->presentMode == VK_PRESENT_MODE_FIFO_KHR && p->minImageCount == 3 &&
        p->preTransform == driver.transform && (driver.transforms & p->preTransform) && p->compositeAlpha == VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        "unqueried WSI choice");
    driver.createdExtent = p->imageExtent;
    *out = make<VkSwapchainKHR>("swapchain"); driver.creates++; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroySwapchain(VkDevice, VkSwapchainKHR value, const VkAllocationCallbacks*) {
    driver.retirementEvents.push_back("swapchain"); drop(value, "swapchain");
}
VKAPI_ATTR VkResult VKAPI_CALL images(VkDevice, VkSwapchainKHR, uint32_t* n, VkImage* p) {
    *n = 3; if (p) for (int i = 0; i < 3; ++i) p[i] = reinterpret_cast<VkImage>(uintptr_t(50 + i)); return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL createSemaphore(VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* out) {
    *out = make<VkSemaphore>("semaphore"); driver.semaphores[*out] = false; return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroySemaphore(VkDevice, VkSemaphore value, const VkAllocationCallbacks*) {
    require(!driver.acquired.count(value), "destroyed unconsumed acquisition"); drop(value, "semaphore"); driver.semaphores.erase(value);
}
VKAPI_ATTR VkResult VKAPI_CALL createFence(VkDevice, const VkFenceCreateInfo* p, const VkAllocationCallbacks*, VkFence* out) {
    *out = make<VkFence>("fence"); driver.fences[*out] = (p->flags & VK_FENCE_CREATE_SIGNALED_BIT); return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyFence(VkDevice, VkFence value, const VkAllocationCallbacks*) { drop(value, "fence"); driver.fences.erase(value); }
VKAPI_ATTR VkResult VKAPI_CALL wait(VkDevice, uint32_t n, const VkFence* p, VkBool32, uint64_t timeout) {
    require(timeout != UINT64_MAX && timeout > 0, "unbounded fence wait");
    if (driver.timeoutWaits > 0) { driver.timeoutWaits--; return VK_TIMEOUT; }
    for (uint32_t i = 0; i < n; ++i) {
        require(driver.fences.at(p[i]), "waited on unsignaled unsubmitted fence");
        if (driver.presentFences.count(p[i])) driver.retirementEvents.push_back("present_complete");
    }
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL reset(VkDevice, uint32_t n, const VkFence* p) {
    driver.resets++; for (uint32_t i = 0; i < n; ++i) driver.fences.at(p[i]) = false; return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL acquire(VkDevice, VkSwapchainKHR, uint64_t timeout, VkSemaphore sem, VkFence, uint32_t* p) {
    driver.acquireCalls++; require(timeout != UINT64_MAX, "unbounded acquire");
    require(timeout > 16'666'667, "acquire timeout shorter than one 60 Hz frame");
    require(!driver.semaphores.at(sem), "reused signaled acquire semaphore");
    if (driver.acquire == VK_SUCCESS || driver.acquire == VK_SUBOPTIMAL_KHR) {
        driver.semaphores[sem] = true; driver.acquired.insert(sem); *p = driver.imageIndex;
    }
    return driver.acquire;
}
VKAPI_ATTR VkResult VKAPI_CALL submit(VkQueue, uint32_t n, const VkSubmitInfo* p, VkFence fence) {
    require(n == 1 && !driver.fences.at(fence), "submission fence not reset");
    if (p->commandBufferCount && driver.submit != VK_SUCCESS) return driver.submit;
    for (uint32_t i = 0; i < p->waitSemaphoreCount; ++i) {
        require(driver.semaphores.at(p->pWaitSemaphores[i]), "wait without signal");
        driver.semaphores[p->pWaitSemaphores[i]] = false; driver.acquired.erase(p->pWaitSemaphores[i]);
    }
    for (uint32_t i = 0; i < p->signalSemaphoreCount; ++i) {
        require(!driver.semaphores.at(p->pSignalSemaphores[i]), "double semaphore signal");
        driver.semaphores[p->pSignalSemaphores[i]] = true;
    }
    driver.fences[fence] = true;
    if (p->commandBufferCount) driver.submits++; else driver.drains++;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL present(VkQueue, const VkPresentInfoKHR* p) {
    if (presentBarrier) presentBarrier();
    driver.presents++; require(p->waitSemaphoreCount == 1, "missing render wait");
    require(driver.semaphores.at(*p->pWaitSemaphores), "present without render signal");
    driver.semaphores[*p->pWaitSemaphores] = false;
    if (p->pNext) {
        auto* info = static_cast<const VkSwapchainPresentFenceInfoEXT*>(p->pNext);
        require(!driver.fences.at(*info->pFences), "present fence not reset"); driver.fences[*info->pFences] = true;
        driver.presentFences.insert(*info->pFences);
    }
    return driver.present;
}
VKAPI_ATTR VkResult VKAPI_CALL idle(VkDevice) { driver.deviceIdle++; return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL queueIdle(VkQueue queue) {
    require(queue != VK_NULL_HANDLE, "idle without presentation queue");
    driver.idle++; driver.retirementEvents.push_back("queue_idle"); return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL pool(VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* out) {
    *out = make<VkCommandPool>("pool"); return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyPool(VkDevice, VkCommandPool value, const VkAllocationCallbacks*) { drop(value, "pool"); }
VKAPI_ATTR VkResult VKAPI_CALL allocate(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer* out) {
    *out = reinterpret_cast<VkCommandBuffer>(44); return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL resetPool(VkDevice, VkCommandPool, VkCommandPoolResetFlags) { return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL begin(VkCommandBuffer, const VkCommandBufferBeginInfo*) { return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL end(VkCommandBuffer) { return VK_SUCCESS; }
VKAPI_ATTR void VKAPI_CALL beginPass(VkCommandBuffer, const VkRenderPassBeginInfo* p, VkSubpassContents) {
    require(p->clearValueCount == 1 && p->pClearValues->color.float32[3] == 1.f, "clear alpha");
}
VKAPI_ATTR void VKAPI_CALL endPass(VkCommandBuffer) {}
VKAPI_ATTR VkResult VKAPI_CALL pass(VkDevice, const VkRenderPassCreateInfo* p, const VkAllocationCallbacks*, VkRenderPass* out) {
    require(p->pAttachments[0].finalLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, "missing present layout");
    *out = make<VkRenderPass>("pass"); return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyPass(VkDevice, VkRenderPass value, const VkAllocationCallbacks*) { drop(value, "pass"); }
VKAPI_ATTR VkResult VKAPI_CALL view(VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView* out) {
    *out = make<VkImageView>("view"); return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyView(VkDevice, VkImageView value, const VkAllocationCallbacks*) { drop(value, "view"); }
VKAPI_ATTR VkResult VKAPI_CALL framebuffer(VkDevice, const VkFramebufferCreateInfo*, const VkAllocationCallbacks*, VkFramebuffer* out) {
    if (driver.failFramebuffer) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *out = make<VkFramebuffer>("framebuffer"); return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyFramebuffer(VkDevice, VkFramebuffer value, const VkAllocationCallbacks*) { drop(value, "framebuffer"); }
VKAPI_ATTR void VKAPI_CALL destroySurface(VkInstance, VkSurfaceKHR value, const VkAllocationCallbacks*) {
    for (const auto& pair : driver.alive) require(pair.second != "swapchain", "surface before swapchain");
    driver.retirementEvents.push_back("surface");
    drop(value, "surface");
}
VKAPI_ATTR VkResult VKAPI_CALL debug(VkInstance, const VkDebugUtilsMessengerCreateInfoEXT*, const VkAllocationCallbacks*, VkDebugUtilsMessengerEXT* out) {
    *out = make<VkDebugUtilsMessengerEXT>("messenger"); return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroyDebug(VkInstance, VkDebugUtilsMessengerEXT value, const VkAllocationCallbacks*) { drop(value, "messenger"); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceProc(VkDevice, const char* name);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL proc(VkInstance, const char* name) {
#define ENTRY(api, function) if (std::strcmp(name, #api) == 0) return reinterpret_cast<PFN_vkVoidFunction>(function)
    ENTRY(vkEnumerateInstanceVersion, version); ENTRY(vkEnumerateInstanceExtensionProperties, extensions);
    ENTRY(vkEnumerateInstanceLayerProperties, layers); ENTRY(vkCreateInstance, createInstance);
    ENTRY(vkDestroyInstance, destroyInstance); ENTRY(vkEnumeratePhysicalDevices, physicalDevices);
    ENTRY(vkGetPhysicalDeviceProperties, properties); ENTRY(vkGetPhysicalDeviceFeatures2, features);
    ENTRY(vkGetPhysicalDeviceFeatures, features10);
    ENTRY(vkEnumerateDeviceExtensionProperties, deviceExtensions); ENTRY(vkGetPhysicalDeviceQueueFamilyProperties, queues);
    ENTRY(vkGetPhysicalDeviceSurfaceSupportKHR, support); ENTRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR, capabilities);
    ENTRY(vkGetPhysicalDeviceSurfaceFormatsKHR, formats); ENTRY(vkGetPhysicalDeviceSurfacePresentModesKHR, modes);
    ENTRY(vkCreateDevice, createDevice); ENTRY(vkDestroyDevice, destroyDevice); ENTRY(vkGetDeviceProcAddr, deviceProc);
    ENTRY(vkGetDeviceQueue, getQueue); ENTRY(vkCreateSwapchainKHR, createSwapchain); ENTRY(vkDestroySwapchainKHR, destroySwapchain);
    ENTRY(vkGetSwapchainImagesKHR, images); ENTRY(vkCreateSemaphore, createSemaphore); ENTRY(vkDestroySemaphore, destroySemaphore);
    ENTRY(vkCreateFence, createFence); ENTRY(vkDestroyFence, destroyFence); ENTRY(vkWaitForFences, wait); ENTRY(vkResetFences, reset);
    ENTRY(vkAcquireNextImageKHR, acquire); ENTRY(vkQueueSubmit, submit); ENTRY(vkQueuePresentKHR, present); ENTRY(vkDeviceWaitIdle, idle);
    ENTRY(vkQueueWaitIdle, queueIdle);
    ENTRY(vkCreateCommandPool, pool); ENTRY(vkDestroyCommandPool, destroyPool); ENTRY(vkAllocateCommandBuffers, allocate);
    ENTRY(vkResetCommandPool, resetPool); ENTRY(vkBeginCommandBuffer, begin); ENTRY(vkEndCommandBuffer, end);
    ENTRY(vkCmdBeginRenderPass, beginPass); ENTRY(vkCmdEndRenderPass, endPass); ENTRY(vkCreateRenderPass, pass);
    ENTRY(vkDestroyRenderPass, destroyPass); ENTRY(vkCreateImageView, view); ENTRY(vkDestroyImageView, destroyView);
    ENTRY(vkCreateFramebuffer, framebuffer); ENTRY(vkDestroyFramebuffer, destroyFramebuffer);
    ENTRY(vkDestroySurfaceKHR, destroySurface); ENTRY(vkCreateDebugUtilsMessengerEXT, debug); ENTRY(vkDestroyDebugUtilsMessengerEXT, destroyDebug);
#undef ENTRY
    return nullptr;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceProc(VkDevice, const char* name) { return proc(VK_NULL_HANDLE, name); }
VkResult surface(VkInstance, VkSurfaceKHR* out) { *out = make<VkSurfaceKHR>("surface"); driver.surfaceCreates++; return VK_SUCCESS; }
void clean(VulkanClearRenderer& renderer) {
    require(renderer.shutdown().action == WsiAction::Presented, "shutdown failed");
    require(driver.alive.empty() && driver.acquired.empty(), "resource leak");
}
void resetDriver() { require(driver.alive.empty(), "previous case leaked"); driver = {}; volkInitializeCustom(proc); }
}

int main() {
    try {
        int cases = 0;
        // Purpose: enforce natural image axes for every explicit Android transform.
        // Contract: logical 640x480 stays the camera domain; quarter turns use480x640.
        // Verification: all original routing/lifecycle cases below remain unchanged.
        for (auto transform : {VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
                VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR,VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR,
                VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR,VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR,
                VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_180_BIT_KHR,VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR}) {
            resetDriver(); driver.transform = transform;
            VulkanClearRenderer renderer(surface,false);
            require(renderer.initialize(640,480).action == WsiAction::Presented,"surface transform initialization");
            bool swapped = transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR || transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR ||
                transform == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR || transform == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR;
            require(driver.createdExtent.width == (swapped ? 480u : 640u) && driver.createdExtent.height == (swapped ? 640u : 480u),"surface transform image axes");
            clean(renderer); cases++;
        }
        for (bool inherited : {false,true}) {
            resetDriver(); if (inherited) driver.transform = VK_SURFACE_TRANSFORM_INHERIT_BIT_KHR; else driver.transforms = 0;
            VulkanClearRenderer renderer(surface,false);
            require(renderer.initialize(640,480).action == WsiAction::Fatal,"unspecified/unsupported transform accepted");
            clean(renderer); cases++;
        }
        for (bool extension : {false, true}) {
            resetDriver(); driver.maintenance = extension;
            VulkanClearRenderer renderer(surface, true);
            require(renderer.initialize(640, 480).action == WsiAction::Presented, "initialize failed");
            for (int i = 0; i < 9; ++i) {
                driver.imageIndex = i % 3;
                require(renderer.draw(640, 480).action == WsiAction::Presented, "clear failed");
            }
            require(driver.creates == 1 && driver.submits == 9, "stationary rebuild");
            clean(renderer); require(extension ? driver.idle == 0 : driver.idle == 1, "teardown mechanism");
            // Purpose: assert Review7's complete wait -> swapchain -> surface sequence.
            // Invocation: healthy retirement with and without present fences. Contract:
            // the compatibility queue wait is explicit; device-wide idle is not substituted.
            // Verification: all original WSI cases remain, plus this ordering assertion.
            size_t waited = 0, destroyedSwapchain = 0, destroyedSurface = 0;
            for (size_t i = 0; i < driver.retirementEvents.size(); ++i) {
                const auto& event = driver.retirementEvents[i];
                if (event == (extension ? "present_complete" : "queue_idle")) waited = i + 1;
                if (event == "swapchain") destroyedSwapchain = i + 1;
                if (event == "surface") destroyedSurface = i + 1;
            }
            require(driver.deviceIdle == 0 && waited > 0 && waited < destroyedSwapchain && destroyedSwapchain < destroyedSurface,
                "retirement wait/swapchain/surface ordering"); cases++;
        }
        for (VkResult result : {VK_TIMEOUT, VK_NOT_READY, VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_SURFACE_LOST_KHR, VK_ERROR_DEVICE_LOST}) {
            resetDriver(); VulkanClearRenderer renderer(surface, false);
            require(renderer.initialize(640, 480).action == WsiAction::Presented, "initialize failed");
            driver.acquire = result;
            WsiAction expected = result == VK_TIMEOUT || result == VK_NOT_READY ? WsiAction::Deferred :
                result == VK_ERROR_OUT_OF_DATE_KHR ? WsiAction::Recreate : result == VK_ERROR_SURFACE_LOST_KHR ? WsiAction::SurfaceLost : WsiAction::Fatal;
            require(renderer.draw(640, 480).action == expected && driver.resets == 0 && driver.submits == 0, "acquire classification/fence reset");
            clean(renderer); cases++;
        }
        resetDriver(); {
            VulkanClearRenderer renderer(surface, false); renderer.initialize(640, 480);
            driver.acquire = VK_SUBOPTIMAL_KHR;
            require(renderer.draw(640, 480).action == WsiAction::Recreate && driver.submits == 1 && driver.presents == 1, "suboptimal not consumed");
            clean(renderer); cases++;
        }
        for (VkResult result : {VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_DEVICE_LOST}) {
            resetDriver(); VulkanClearRenderer renderer(surface, false); renderer.initialize(640, 480);
            driver.submit = result;
            require(renderer.draw(640, 480).action == WsiAction::Fatal, "submit not fatal");
            if (result == VK_ERROR_DEVICE_LOST) driver.acquired.clear(); // loss cancels external/queue operations
            clean(renderer); require(result == VK_ERROR_DEVICE_LOST ? driver.drains == 0 : driver.drains == 1, "failed-submit retirement"); cases++;
        }
        resetDriver(); {
            driver.maintenance = true; VulkanClearRenderer renderer(surface, false); renderer.initialize(640, 480);
            renderer.draw(640, 480); driver.timeoutWaits = 1;
            require(renderer.draw(640, 480).action == WsiAction::Deferred, "present-fence timeout fatal");
            int calls = driver.acquireCalls;
            require(renderer.draw(640, 480).action == WsiAction::Presented && driver.acquireCalls == calls, "pending acquisition not resumed");
            driver.timeoutWaits = 1; require(renderer.shutdown().action == WsiAction::Deferred && !driver.alive.empty(), "early destruction");
            clean(renderer); cases++;
        }
        for (int fault = 0; fault < 6; ++fault) {
            resetDriver(); driver.noPresent = fault == 0; driver.cpu = fault == 1; driver.missingLayer = fault == 2;
            driver.noFormat = fault == 3; driver.failFramebuffer = fault == 4;
            VulkanClearRenderer renderer(surface, true);
            require(renderer.initialize(640, 480, fault == 5).action == WsiAction::Fatal, "initialization fault ignored");
            clean(renderer); cases++;
        }
        resetDriver(); {
            VulkanClearRenderer renderer(surface, false); require(renderer.initialize(0, 0).action == WsiAction::Deferred, "zero extent failed");
            require(renderer.draw(0, 0).action == WsiAction::Deferred && driver.creates == 0, "zero extent submitted");
            require(renderer.draw(500, 300).action == WsiAction::Presented, "resize failed");
            require(renderer.draw(500, 300).action == WsiAction::Presented && driver.creates == 1, "queried extent recreation loop");
            clean(renderer); cases++;
        }
        resetDriver(); {
            driver.formatResult = VK_ERROR_SURFACE_LOST_KHR;
            VulkanClearRenderer renderer(surface, false);
            WsiResult result = renderer.initialize(640, 480);
            clean(renderer);
            require(result.action == WsiAction::SurfaceLost, "surface-format loss incorrectly classified as fatal");
            cases++;
        }
        // Purpose: cover every WSI query/create slot without relaxing the original regression.
        // Contract: test both enumeration calls, preserve exact operation/result and cleanup.
        // Verification: each injected surface loss stays recoverable; creation OUT_OF_DATE retries.
        for (int fault = 0; fault < 7; ++fault) {
            resetDriver();
            driver.supportResult = fault == 0 ? VK_ERROR_SURFACE_LOST_KHR : VK_SUCCESS;
            driver.capsResult = fault == 1 ? VK_ERROR_SURFACE_LOST_KHR : VK_SUCCESS;
            driver.formatResult = fault == 2 || fault == 3 ? VK_ERROR_SURFACE_LOST_KHR : VK_SUCCESS;
            driver.modesResult = fault == 4 || fault == 5 ? VK_ERROR_SURFACE_LOST_KHR : VK_SUCCESS;
            driver.queryDataOnly = fault == 3 || fault == 5;
            driver.createResult = fault == 6 ? VK_ERROR_SURFACE_LOST_KHR : VK_SUCCESS;
            VulkanClearRenderer renderer(surface, false);
            WsiResult result = renderer.initialize(640, 480);
            require(result.action == WsiAction::SurfaceLost && result.result == VK_ERROR_SURFACE_LOST_KHR, "WSI query/create surface loss");
            driver.supportResult = driver.capsResult = driver.formatResult = driver.modesResult = driver.createResult = VK_SUCCESS;
            require(renderer.draw(640, 480).action == WsiAction::Presented, "WSI loss recovery failed");
            require(driver.deviceCreates == 1 && driver.surfaceCreates == 2, "surface recovery discarded healthy device");
            clean(renderer); cases++;
        }
        for (VkResult value : {VK_ERROR_SURFACE_LOST_KHR, VK_ERROR_OUT_OF_DATE_KHR, VK_SUBOPTIMAL_KHR, VK_ERROR_DEVICE_LOST}) {
            resetDriver(); VulkanClearRenderer renderer(surface, false);
            require(renderer.initialize(640, 480).action == WsiAction::Presented, "initialize failed");
            driver.present = value;
            WsiAction expected = value == VK_ERROR_SURFACE_LOST_KHR ? WsiAction::SurfaceLost :
                value == VK_ERROR_DEVICE_LOST ? WsiAction::Fatal : WsiAction::Recreate;
            require(renderer.draw(640, 480).action == expected, "present classification");
            if (value == VK_ERROR_SURFACE_LOST_KHR) {
                driver.present = VK_SUCCESS;
                require(renderer.draw(640, 480).action == WsiAction::Presented && driver.deviceCreates == 1 &&
                    driver.surfaceCreates == 2, "present loss recovery discarded device");
            }
            clean(renderer); cases++;
        }
        resetDriver(); {
            driver.createResult = VK_ERROR_OUT_OF_DATE_KHR;
            VulkanClearRenderer renderer(surface, false);
            require(renderer.initialize(640, 480).action == WsiAction::Recreate, "create out of date fatal");
            driver.createResult = VK_SUCCESS;
            require(renderer.draw(640, 480).action == WsiAction::Presented, "create retry failed");
            clean(renderer); cases++;
        }
        // Purpose: prove a caller deadline does not cancel an already executing driver call.
        // Invocation: production draw/shutdown on separate host threads, for both teardown paths.
        // Contract: promises establish the exact order without sleeps. Always release the held
        // driver and join before asserting, so a failed assertion cannot strand a worker.
        // Verification: shutdown stays pending past the test deadline, then destroys all objects.
        for (bool extension : {false, true}) {
            resetDriver(); driver.maintenance = extension;
            VulkanClearRenderer renderer(surface, false);
            require(renderer.initialize(640, 480).action == WsiAction::Presented, "initialize failed");
            std::promise<void> entered, release, closing;
            auto enteredFuture = entered.get_future();
            auto releaseFuture = release.get_future();
            auto closingFuture = closing.get_future();
            presentBarrier = [&] { entered.set_value(); releaseFuture.wait(); };
            auto drawing = std::async(std::launch::async, [&] { return renderer.draw(640, 480); });
            enteredFuture.wait();
            auto stopping = std::async(std::launch::async, [&] {
                closing.set_value(); return renderer.shutdown();
            });
            closingFuture.wait();
            bool pending = stopping.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout;
            bool retained = !driver.alive.empty();
            bool presenting = renderer.presentInFlight();
            release.set_value();
            auto drawn = drawing.get();
            auto stopped = stopping.get();
            presentBarrier = {};
            require(pending && retained && presenting && !renderer.presentInFlight(), "teardown/observation bypassed active presentation");
            require(drawn.action == WsiAction::Presented && stopped.action == WsiAction::Presented,
                "serialized draw/retirement failed");
            require(driver.alive.empty() && driver.acquired.empty(), "concurrent retirement leaked");
            cases++;
        }
        std::cout << "VULKAN_CLEAR_PASS cases=" << cases << " objects=0 acquire_drain=PASS fence_reset=PASS image_semaphores=PASS wsi_routing=PASS active_present_retirement=PASS\n";
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
