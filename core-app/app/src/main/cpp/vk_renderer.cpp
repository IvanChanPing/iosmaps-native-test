// vk_renderer.cpp — see vk_renderer.hpp.
#include "vk_renderer.hpp"
#include "diag.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace iosmaps::core {
namespace {
const std::uint32_t kVertexShader[] =
#include "map.vert.inc"
;
const std::uint32_t kFragmentShader[] =
#include "map.frag.inc"
;
const std::uint32_t kSolidVertexShader[] =
#include "solid.vert.inc"
;
const std::uint32_t kSolidFragmentShader[] =
#include "solid.frag.inc"
;
// Purpose: share one96-byte orthographic view ABI across flat and solid pipelines, below Vulkan's128-byte floor.
// Invocation: demanded frame only. Contract: view={cosPitch,sinPitch,heightPixelScale,inverseDepthRange}.
// Verification: Actions shader compile, fixed vertex formats and actual 2D/3D capture phases.
struct Push { float transform[4], rotation[4], color[4], line[4], stripe[4],view[4]; };
static_assert(sizeof(Push) == 96, "push block layout within guaranteed 128 bytes");

std::string vkError(const char* what, VkResult r) { return std::string(what) + " failed (VkResult " + std::to_string(r) + ")"; }

template <class T, class F> VkResult list(std::vector<T>& out, F query) {
    std::uint32_t n = 0;
    VkResult r = query(&n, nullptr);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return r;
    out.resize(n);
    r = query(&n, out.data());
    out.resize(n);
    return r == VK_INCOMPLETE ? VK_SUCCESS : r;
}
bool swapsAxes(VkSurfaceTransformFlagBitsKHR t) {
    return t == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR || t == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR ||
           t == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR || t == VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR;
}
// Clip-space pre-rotation, same maths as the old app's orient_flat_push (mirror first, then 90 -> (y,-x), 180 -> (-x,-y),
// 270 -> (-y,x)). Returned as the 2x2 matrix (r0, r1, r2, r3): x' = r0 x + r1 y, y' = r2 x + r3 y.
bool rotationFor(VkSurfaceTransformFlagBitsKHR t, float r[4]) {
    float m = 1;
    switch (t) {
        case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR:
        case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_180_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR:
            m = -1; break;
        default: break;
    }
    switch (t) {
        case VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR:
            r[0] = m; r[1] = 0; r[2] = 0; r[3] = 1; return true;
        case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR:
            r[0] = 0; r[1] = 1; r[2] = -m; r[3] = 0; return true;
        case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_180_BIT_KHR:
            r[0] = -m; r[1] = 0; r[2] = 0; r[3] = -1; return true;
        case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR: case VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR:
            r[0] = 0; r[1] = -1; r[2] = m; r[3] = 0; return true;
        default: return false;
    }
}
void colorOf(std::uint32_t argb, float out[4]) {
    out[0] = ((argb >> 16) & 255) / 255.f; out[1] = ((argb >> 8) & 255) / 255.f;
    out[2] = (argb & 255) / 255.f; out[3] = ((argb >> 24) & 255) / 255.f;
}
// Purpose: the map render pass: swapchain colour (cleared once, presented) plus the shared depth/stencil.
// Invocation: createSwapchain. Contract: one subpass, dependencies on earlier frames' colour and depth/stencil.
// Verification: Actions build and tour (same pass as before, without the removed fade-copy attachment).
bool makeMapPass(VkDevice device,VkFormat color,VkFormat stencil,VkRenderPass& pass,std::string& error){
    VkAttachmentDescription a[2]{};
    a[0].format=color;a[0].samples=VK_SAMPLE_COUNT_1_BIT;a[0].loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;a[0].storeOp=VK_ATTACHMENT_STORE_OP_STORE;
    a[0].stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE;a[0].stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[0].initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;a[0].finalLayout=VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    a[1].format=stencil;a[1].samples=VK_SAMPLE_COUNT_1_BIT;
    a[1].loadOp=a[1].stencilLoadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;
    a[1].storeOp=a[1].stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a[1].initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;a[1].finalLayout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cr{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference sr{1,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};sub.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount=1;sub.pColorAttachments=&cr;sub.pDepthStencilAttachment=&sr;
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass=dep[1].srcSubpass=VK_SUBPASS_EXTERNAL;dep[0].dstSubpass=dep[1].dstSubpass=0;
    dep[0].srcStageMask=dep[0].dstStageMask=VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[0].dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcStageMask=dep[1].dstStageMask=VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep[1].srcAccessMask=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask=VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount=2;info.pAttachments=a;info.subpassCount=1;info.pSubpasses=&sub;info.dependencyCount=2;info.pDependencies=dep;
    const VkResult r=vkCreateRenderPass(device,&info,nullptr,&pass);
    if(r!=VK_SUCCESS){error=vkError("map render pass",r);return false;}
    return true;
}
}  // namespace

struct VkRenderer::Live { const GpuTile* tile;const DrawItem* item;VkRect2D scissor;const std::vector<DrawBatch>* batches;const DrawCullingGrid* visibility; };
VkRenderer::VkRenderer(ANativeWindow*window,FadeTotals& fades):window_(window),fades_(fades){}

// Purpose: retire the render session. Invocation: render-owner destruction.
// Contract: wait idle, then tiles, pipelines and passes before the device.
// Verification: host lifecycle review; Android recovery uses this owner.
VkRenderer::~VkRenderer() {
    if (device_) {
        vkDeviceWaitIdle(device_);
        labels_.reset(); // atlas/buffers die only after this renderer's submitted frames finish
        destroySwapchain();
        for (auto& [id, t] : tiles_) retire(t.buffer, t.memory, 0);
        tiles_.clear();
        destroyRetired(true);   // after vkDeviceWaitIdle: nothing is in flight
        for (VkPipeline p : {stencilPipe_, coverPipe_, linePipe_, lineMaskPipe_,solidPipe_}) if (p) vkDestroyPipeline(device_, p, nullptr);
        if (layout_) vkDestroyPipelineLayout(device_, layout_, nullptr);
        if (renderPass_) vkDestroyRenderPass(device_, renderPass_, nullptr);
        for (auto& f : frames_) {
            if (f.fence) vkDestroyFence(device_, f.fence, nullptr);
            if (f.acquired) vkDestroySemaphore(device_, f.acquired, nullptr);
            if (f.pool) vkDestroyCommandPool(device_, f.pool, nullptr);
        }
        vkDestroyDevice(device_, nullptr);
    }
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    if (instance_) vkDestroyInstance(instance_, nullptr);
}

std::uint32_t VkRenderer::memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physical_, &props);
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
}

bool VkRenderer::init(std::string& error) {
    static bool loaded = false;
    if (!loaded) {
        const VkResult r = volkInitialize();
        if (r != VK_SUCCESS) { error = vkError("volkInitialize", r); return false; }
        loaded = true;
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "iOS Maps Core"; app.apiVersion = VK_API_VERSION_1_1;
    const char* instanceExtensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app; ii.enabledExtensionCount = 2; ii.ppEnabledExtensionNames = instanceExtensions;
    VkResult r = vkCreateInstance(&ii, nullptr, &instance_);
    if (r != VK_SUCCESS) { error = vkError("vkCreateInstance", r); return false; }
    volkLoadInstanceOnly(instance_);
    VkAndroidSurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    si.window = window_;
    r = vkCreateAndroidSurfaceKHR(instance_, &si, nullptr, &surface_);
    if (r != VK_SUCCESS) { error = vkError("vkCreateAndroidSurfaceKHR", r); return false; }

    // Device: graphics + present queue and the swapchain extension. Hardware GPUs first; a CPU device (the CI emulator's
    // software Vulkan) only when nothing else exists.
    std::vector<VkPhysicalDevice> devices;
    r = list(devices, [&](std::uint32_t* n, VkPhysicalDevice* p) { return vkEnumeratePhysicalDevices(instance_, n, p); });
    if (r != VK_SUCCESS) { error = vkError("vkEnumeratePhysicalDevices", r); return false; }
    VkPhysicalDeviceProperties chosen{};
    for (int pass = 0; pass < 2 && !physical_; ++pass) {
        for (VkPhysicalDevice d : devices) {
            VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(d, &p);
            if ((p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) != (pass == 1) || p.apiVersion < VK_API_VERSION_1_1) continue;
            std::vector<VkExtensionProperties> ext;
            if (list(ext, [&](std::uint32_t* n, VkExtensionProperties* e) { return vkEnumerateDeviceExtensionProperties(d, nullptr, n, e); }) != VK_SUCCESS) continue;
            if (std::none_of(ext.begin(), ext.end(), [](const auto& e) { return std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0; })) continue;
            std::uint32_t families = 0; vkGetPhysicalDeviceQueueFamilyProperties(d, &families, nullptr);
            std::vector<VkQueueFamilyProperties> props(families); vkGetPhysicalDeviceQueueFamilyProperties(d, &families, props.data());
            for (std::uint32_t i = 0; i < families; ++i) {
                VkBool32 present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(d, i, surface_, &present);
                if ((props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && props[i].queueCount && present) {
                    physical_ = d; queueFamily_ = i; chosen = p; break;
                }
            }
            if (physical_) break;
        }
    }
    if (!physical_) { error = "no Vulkan 1.1 device with graphics + present"; return false; }
    for (VkFormat f : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT}) {
        VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(physical_, f, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) { stencilFormat_ = f; break; }
    }
    if (stencilFormat_ == VK_FORMAT_UNDEFINED) { error = "no stencil attachment format"; return false; }
    const float priority = 1.f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = queueFamily_; qi.queueCount = 1; qi.pQueuePriorities = &priority;
    const char* deviceExtensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi; di.enabledExtensionCount = 1; di.ppEnabledExtensionNames = deviceExtensions;
    r = vkCreateDevice(physical_, &di, nullptr, &device_);
    if (r != VK_SUCCESS) { error = vkError("vkCreateDevice", r); return false; }
    volkLoadDevice(device_);
    vkGetDeviceQueue(device_, queueFamily_, 0, &queue_);
    for (auto& f : frames_) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pi.queueFamilyIndex = queueFamily_;
        if ((r = vkCreateCommandPool(device_, &pi, nullptr, &f.pool)) != VK_SUCCESS) { error = vkError("vkCreateCommandPool", r); return false; }
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = f.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
        if ((r = vkAllocateCommandBuffers(device_, &ai, &f.cmd)) != VK_SUCCESS) { error = vkError("vkAllocateCommandBuffers", r); return false; }
        VkSemaphoreCreateInfo s{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if ((r = vkCreateSemaphore(device_, &s, nullptr, &f.acquired)) != VK_SUCCESS) { error = vkError("vkCreateSemaphore", r); return false; }
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if ((r = vkCreateFence(device_, &fi, nullptr, &f.fence)) != VK_SUCCESS) { error = vkError("vkCreateFence", r); return false; }
    }
    if (!createSwapchain(error) || !createPipelines(error)) return false;
    labels_=std::make_unique<VkLabels>(physical_,device_,renderPass_);
    if(!labels_->init(error))return false;
    description_ = std::string(chosen.deviceName) + " type=" + std::to_string(chosen.deviceType) + " api=" +
        std::to_string(VK_API_VERSION_MAJOR(chosen.apiVersion)) + "." + std::to_string(VK_API_VERSION_MINOR(chosen.apiVersion)) +
        " stencil=" + std::to_string(stencilFormat_);
    diag::log("vk device %s", description_.c_str());
    return true;
}

bool VkRenderer::createSwapchain(std::string& error) {
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &caps);
    if (r != VK_SUCCESS) { error = vkError("surface capabilities", r); return false; }
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = std::clamp<std::uint32_t>(ANativeWindow_getWidth(window_), caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp<std::uint32_t>(ANativeWindow_getHeight(window_), caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (!extent.width || !extent.height) { error = "zero surface extent"; return false; }
    transform_ = caps.currentTransform;
    float rot[4];
    if (!rotationFor(transform_, rot) || !(caps.supportedTransforms & transform_)) { error = "unsupported surface transform " + std::to_string(transform_); return false; }
    logical_ = extent;   // capabilities report the window (logical) size; the images use natural orientation
    if (swapsAxes(transform_)) std::swap(extent.width, extent.height);
    extent_ = extent;
    if (colorFormat_ == VK_FORMAT_UNDEFINED) {
        std::vector<VkSurfaceFormatKHR> formats;
        r = list(formats, [&](std::uint32_t* n, VkSurfaceFormatKHR* f) { return vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, n, f); });
        if (r != VK_SUCCESS) { error = vkError("surface formats", r); return false; }
        for (const auto& f : formats) {
            if (f.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) continue;
            if (f.format == VK_FORMAT_R8G8B8A8_UNORM || f.format == VK_FORMAT_B8G8R8A8_UNORM) { colorFormat_ = f.format; colorSpace_ = f.colorSpace; break; }
        }
        if (colorFormat_ == VK_FORMAT_UNDEFINED) { error = "no UNORM surface format"; return false; }
    }
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (auto a : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                   VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
        if (caps.supportedCompositeAlpha & a) { alpha = a; break; }
    std::uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface_; ci.minImageCount = count; ci.imageFormat = colorFormat_; ci.imageColorSpace = colorSpace_;
    ci.imageExtent = extent_; ci.imageArrayLayers = 1; ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.preTransform = transform_; ci.compositeAlpha = alpha;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR; ci.clipped = VK_TRUE;
    if ((r = vkCreateSwapchainKHR(device_, &ci, nullptr, &swapchain_)) != VK_SUCCESS) { error = vkError("vkCreateSwapchainKHR", r); return false; }
    r = list(images_, [&](std::uint32_t* n, VkImage* i) { return vkGetSwapchainImagesKHR(device_, swapchain_, n, i); });
    if (r != VK_SUCCESS || images_.empty()) { error = vkError("swapchain images", r); return false; }

    // Stencil attachment (one per extent; frames are serialised by the render pass dependency below).
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = stencilFormat_; ii.extent = {extent_.width, extent_.height, 1};
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    // Memory list item 7 (2026-12-14): the stencil lives only inside the one map render pass (loadOp CLEAR, storeOp
    // DONT_CARE, the only vkCmdBeginRenderPass), so it is a TRANSIENT attachment and, where the GPU offers
    // LAZILY_ALLOCATED memory (tile-based GPUs), it needs no physical backing (Vulkan render_passes sample; Android
    // Vulkan design notes). Falls back to plain device-local memory. The choice is logged once per swapchain.
    ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if ((r = vkCreateImage(device_, &ii, nullptr, &stencilImage_)) != VK_SUCCESS) { error = vkError("stencil image", r); return false; }
    VkMemoryRequirements req; vkGetImageMemoryRequirements(device_, stencilImage_, &req);
    std::uint32_t type = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
    const bool lazy = type != UINT32_MAX;
    if (type == UINT32_MAX) type = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) type = memoryType(req.memoryTypeBits, 0);
    diag::log("stencil memory lazy=%d type=%u bytes=%llu extent=%ux%u", lazy ? 1 : 0, type,
              static_cast<unsigned long long>(req.size), extent_.width, extent_.height);
    VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; mi.allocationSize = req.size; mi.memoryTypeIndex = type;
    if (type == UINT32_MAX) { error = "no memory type for the stencil image"; return false; }
    if ((r = vkAllocateMemory(device_, &mi, nullptr, &stencilMemory_)) != VK_SUCCESS) { error = vkError("stencil memory", r); return false; }
    if ((r = vkBindImageMemory(device_, stencilImage_, stencilMemory_, 0)) != VK_SUCCESS) { error = vkError("bind stencil memory", r); return false; }
    VkImageViewCreateInfo sv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    sv.image = stencilImage_; sv.viewType = VK_IMAGE_VIEW_TYPE_2D; sv.format = stencilFormat_;
    sv.subresourceRange = {static_cast<VkImageAspectFlags>(stencilFormat_ == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT
                                                               : (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)), 0, 1, 0, 1};
    if ((r = vkCreateImageView(device_, &sv, nullptr, &stencilView_)) != VK_SUCCESS) { error = vkError("stencil view", r); return false; }

    if (!renderPass_) {
        // Purpose: one map pass: swapchain colour cleared once, shared depth/stencil. Invocation: initial surface.
        // Verification: existing surface-recovery tests and Actions tour.
        if(!makeMapPass(device_,colorFormat_,stencilFormat_,renderPass_,error))return false;
    }
    views_.resize(images_.size()); framebuffers_.resize(images_.size()); rendered_.resize(images_.size());
    for (std::size_t i = 0; i < images_.size(); ++i) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = images_[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = colorFormat_;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if ((r = vkCreateImageView(device_, &vi, nullptr, &views_[i])) != VK_SUCCESS) { error = vkError("image view", r); return false; }
        VkImageView attachments[2] = {views_[i], stencilView_};
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = renderPass_; fi.attachmentCount = 2; fi.pAttachments = attachments;
        fi.width = extent_.width; fi.height = extent_.height; fi.layers = 1;
        if ((r = vkCreateFramebuffer(device_, &fi, nullptr, &framebuffers_[i])) != VK_SUCCESS) { error = vkError("framebuffer", r); return false; }
        VkSemaphoreCreateInfo s{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if ((r = vkCreateSemaphore(device_, &s, nullptr, &rendered_[i])) != VK_SUCCESS) { error = vkError("present semaphore", r); return false; }
    }
    diag::log("vk swapchain %ux%u logical %ux%u transform=%d images=%zu format=%d", extent_.width, extent_.height,
              logical_.width, logical_.height, static_cast<int>(transform_), images_.size(), static_cast<int>(colorFormat_));
    return true;
}

// Purpose: release only surface-size resources while retaining source geometry. Invocation: idle detach/resize.
// Contract: framebuffers die before the stencil view they reference; pipelines survive a new extent.
// Verification: existing surface-recovery route.
void VkRenderer::destroySwapchain() {
    for (auto s : rendered_) if (s) vkDestroySemaphore(device_, s, nullptr);
    for (auto f : framebuffers_) if (f) vkDestroyFramebuffer(device_, f, nullptr);
    for (auto v : views_) if (v) vkDestroyImageView(device_, v, nullptr);
    rendered_.clear(); framebuffers_.clear(); views_.clear(); images_.clear();
    if (stencilView_) vkDestroyImageView(device_, stencilView_, nullptr);
    if (stencilImage_) vkDestroyImage(device_, stencilImage_, nullptr);
    if (stencilMemory_) vkFreeMemory(device_, stencilMemory_, nullptr);
    stencilView_ = VK_NULL_HANDLE; stencilImage_ = VK_NULL_HANDLE; stencilMemory_ = VK_NULL_HANDLE;
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
}

bool VkRenderer::recreateSwapchain(std::string& error) {
    if (const VkResult idle = vkDeviceWaitIdle(device_); idle != VK_SUCCESS) { error = vkError("vkDeviceWaitIdle", idle); return false; }
    destroySwapchain();
    return createSwapchain(error);
}

bool VkRenderer::detachSurface(std::string& error) {
    if (const auto idle=vkDeviceWaitIdle(device_);idle!=VK_SUCCESS){error=vkError("detach surface idle",idle);return false;}
    destroySwapchain();
    if(surface_)vkDestroySurfaceKHR(instance_,surface_,nullptr);
    surface_=VK_NULL_HANDLE;window_=nullptr;
    diag::log("vk surface detached retained tiles=%zu",tiles_.size());
    return true;
}
bool VkRenderer::attachSurface(ANativeWindow* window,std::string& error) {
    if(surface_&&!detachSurface(error))return false;
    window_=window;
    VkAndroidSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};info.window=window;
    auto result=vkCreateAndroidSurfaceKHR(instance_,&info,nullptr,&surface_);
    if(result!=VK_SUCCESS){error=vkError("attach surface",result);return false;}
    VkBool32 present=VK_FALSE;result=vkGetPhysicalDeviceSurfaceSupportKHR(physical_,queueFamily_,surface_,&present);
    if(result!=VK_SUCCESS||!present){error="retained queue cannot present to new surface";return false;}
    std::vector<VkSurfaceFormatKHR> formats;
    result=list(formats,[&](std::uint32_t* n,VkSurfaceFormatKHR* f){return vkGetPhysicalDeviceSurfaceFormatsKHR(physical_,surface_,n,f);});
    if(result!=VK_SUCCESS||std::none_of(formats.begin(),formats.end(),[&](const auto& f){return f.format==colorFormat_&&f.colorSpace==colorSpace_;})){
        error="retained format unavailable on new surface";return false;}
    if(!createSwapchain(error))return false;
    newTileSincePresent_=!tiles_.empty();retainedPresentation_=!tiles_.empty();lastPresentLog_={};
    diag::log("vk surface attached retained tiles=%zu",tiles_.size());return true;
}

// Purpose: create the map pipelines (stencil, cover, line, line mask, solid) from the shared shaders.
// Invocation: init. Contract: shared Push ABI, one colour attachment; failures stay render-owned.
// Verification: Actions shader compilation and tour.
bool VkRenderer::createPipelines(std::string& error) {
    // Shader modules are local: destroyed on every exit path (the destructor does not own them).
    struct Modules {
        VkDevice device; VkShaderModule m[4]{};
        ~Modules() { for (auto x : m) if (x) vkDestroyShaderModule(device, x, nullptr); }
    } modules{device_};
    const std::uint32_t* code[4] = {kVertexShader, kFragmentShader,kSolidVertexShader,kSolidFragmentShader};
    const std::size_t sizes[4] = {sizeof kVertexShader, sizeof kFragmentShader,sizeof kSolidVertexShader,sizeof kSolidFragmentShader};
    for (int i = 0; i < 4; ++i) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; mi.codeSize = sizes[i]; mi.pCode = code[i];
        const VkResult r = vkCreateShaderModule(device_, &mi, nullptr, &modules.m[i]);
        if (r != VK_SUCCESS) { error = vkError("vkCreateShaderModule", r); return false; }
    }
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; li.pushConstantRangeCount = 1; li.pPushConstantRanges = &range;
    VkResult r = layout_?VK_SUCCESS:vkCreatePipelineLayout(device_, &li, nullptr, &layout_);
    if (r != VK_SUCCESS) { error = vkError("vkCreatePipelineLayout", r); return false; }

    VkPipelineShaderStageCreateInfo stages[2]{};
    for (int i = 0; i < 2; ++i) {
        stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        stages[i].module = modules.m[i]; stages[i].pName = "main";
    }
    // MeshVertex (mesh.hpp): 8 bytes = position + direction, each two 16-bit signed normalized integers. R16G16_SNORM must
    // support VERTEX_BUFFER on every Vulkan device (spec "Mandatory Format Support: 16-bit Components").
    VkVertexInputBindingDescription binding{0, sizeof(MeshVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[2] = {{0, 0, VK_FORMAT_R16G16_SNORM, 0}, {1, 0, VK_FORMAT_R16G16_SNORM, 4}};
    VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vin.vertexBindingDescriptionCount = 1; vin.pVertexBindingDescriptions = &binding;
    vin.vertexAttributeDescriptionCount = 2; vin.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; rs.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO}; ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;

    // Purpose: winding areas, stencil cover, opaque lines, and translucent-line union masks.
    // Invocation: init -> createPipelines; draw selects the batch's pipeline. Contract: mask mode 3 replaces with 1 on
    // both faces (no colour); mode 1 consumes coverage once and resets it. LineCover reuses mode 1 with line extrusion.
    // Visual: translucent stroke bends no longer darken from segment overlap. Verification: Vulkan execution in CI.
    auto make = [&](int mode, VkPipeline* out) {
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        if(mode==4){dss.depthTestEnable=VK_TRUE;dss.depthWriteEnable=VK_TRUE;dss.depthCompareOp=VK_COMPARE_OP_LESS_OR_EQUAL;}
        VkStencilOpState s{}; s.compareMask = 0xff; s.writeMask = 0xff; s.reference = 0;
        s.failOp = VK_STENCIL_OP_KEEP; s.depthFailOp = VK_STENCIL_OP_KEEP;
        if (mode == 0) {
            dss.stencilTestEnable = VK_TRUE;
            s.compareOp = VK_COMPARE_OP_ALWAYS;
            dss.front = s; dss.front.passOp = VK_STENCIL_OP_INCREMENT_AND_WRAP;
            dss.back = s; dss.back.passOp = VK_STENCIL_OP_DECREMENT_AND_WRAP;
        } else if (mode == 1) {
            dss.stencilTestEnable = VK_TRUE;
            s.compareOp = VK_COMPARE_OP_NOT_EQUAL; s.passOp = VK_STENCIL_OP_ZERO;
            dss.front = dss.back = s;
        } else if (mode == 3) {
            dss.stencilTestEnable = VK_TRUE;
            s.compareOp = VK_COMPARE_OP_ALWAYS; s.passOp = VK_STENCIL_OP_REPLACE; s.reference = 1;
            dss.front = dss.back = s;
        }
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = mode == 0 || mode == 3 ? 0 : (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT);
        // Apple's style colours carry alpha (state borders #b3009e at 70 %, casing 35 %): standard "over" blending.
        // Without it Vulkan writes the colour unmodified (run 48599350941: opaque magenta border). UNORM swapchain = blend in
        // encoded sRGB values. Shader output is straight RGBA; alpha itself uses ONE, preserving opaque destination alpha.
        if (mode == 1 || mode == 2 || mode == 4) {
            blend.blendEnable = VK_TRUE;
            blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.colorBlendOp = VK_BLEND_OP_ADD;
            blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.alphaBlendOp = VK_BLEND_OP_ADD;
        }
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = 1; cb.pAttachments = &blend;
        VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pi.stageCount = 2; pi.pStages = stages; pi.pVertexInputState = &vin; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp;
        pi.pRasterizationState = &rs; pi.pMultisampleState = &ms; pi.pDepthStencilState = &dss; pi.pColorBlendState = &cb;
        pi.pDynamicState = &ds; pi.layout = layout_; pi.renderPass = renderPass_; pi.subpass = 0;
        return vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &pi, nullptr, out);
    };
    r = make(0, &stencilPipe_);
    if (r == VK_SUCCESS) r = make(1, &coverPipe_);
    if (r == VK_SUCCESS) r = make(2, &linePipe_);
    if (r == VK_SUCCESS) r = make(3, &lineMaskPipe_);
    // Same attachment/layout ownership; only the immutable solid vertex domain and depth policy differ.
    binding.stride=sizeof(SolidVertex);
    VkVertexInputAttributeDescription solidAttrs[]={{0,0,VK_FORMAT_R16G16_SNORM,0},{1,0,VK_FORMAT_R16_SNORM,4},
        {2,0,VK_FORMAT_R8G8_SNORM,6},{3,0,VK_FORMAT_R8G8B8A8_UNORM,8}};
    vin.vertexAttributeDescriptionCount=4;vin.pVertexAttributeDescriptions=solidAttrs;
    stages[0].module=modules.m[2];stages[1].module=modules.m[3];
    if(r==VK_SUCCESS)r=make(4,&solidPipe_);
    if (r != VK_SUCCESS) { error = vkError("vkCreateGraphicsPipelines", r); return false; }
    return true;
}

// Buffers of replaced / evicted tiles wait here until the frame that last drew them has finished: frame N's fence is
// waited before frame N+2 is recorded (two frames in flight), so a buffer last drawn in frame N is free once
// frameNumber_ >= N + 2. No vkDeviceWaitIdle per tile (the old app's per-upload stall).
void VkRenderer::retire(VkBuffer buffer, VkDeviceMemory memory, std::uint64_t lastFrame) {
    if (buffer || memory) retired_.push_back({buffer, memory, lastFrame});
}

void VkRenderer::destroyRetired(bool all) {
    std::size_t kept = 0;
    for (auto& r : retired_) {
        if (all || r.lastFrame + 2 <= frameNumber_) {
            if (r.buffer) vkDestroyBuffer(device_, r.buffer, nullptr);
            if (r.memory) vkFreeMemory(device_, r.memory, nullptr);
        } else {
            retired_[kept++] = r;
        }
    }
    retired_.resize(kept);
}

bool VkRenderer::hasStyle(const TileId& id, int styleZoom) const {
    const auto it = tiles_.find(id);
    return it != tiles_.end() && it->second.styled.count(styleZoom) != 0;
}

std::shared_ptr<const MeshStyle> VkRenderer::styleOf(const TileId& id) const {
    const auto it = tiles_.find(id);
    return it == tiles_.end() ? nullptr : it->second.style;
}

bool VkRenderer::setStyle(const TileId& id, const MeshStyle* owner, int styleZoom, std::vector<DrawBatch> batches) {
    const auto it = tiles_.find(id);
    if (it == tiles_.end() || it->second.style.get() != owner) return false;
    auto& styled = it->second.styled;
    // Purpose: replace style and its4x4 building index as one generation, also on worker restyles.
    // Invocation: render-thread upload completion; contract: nearest-zoom fallback and pruning keep them paired.
    // Verification: content_check production selector/replacement parity and both upload entry points.
    styled[styleZoom] = sharePreparedBatches(std::move(batches), id.layer == 3, styled);
    while (styled.size() > 4) {   // keep the 4 style zooms nearest this one
        auto far = styled.begin();
        for (auto s = styled.begin(); s != styled.end(); ++s)
            if (std::abs(s->first - styleZoom) > std::abs(far->first - styleZoom)) far = s;
        styled.erase(far);
    }
    return true;
}

bool VkRenderer::uploadTile(const TileId& id, std::shared_ptr<TileMesh> mesh, int styleZoom, std::vector<DrawBatch> batches,
                            const char* source, std::string& error) {
    const auto uploadStart = std::chrono::steady_clock::now();
    if (id.layer >= kMeshLayers) { error = "invalid tile layer"; return false; }
    GpuTile t;
    t.vertexCount = mesh->vertices.size();
    t.indexCount = mesh->indices.size();
    t.style = mesh->style;
    t.chunks = mesh->chunks;
    t.solidChunks=mesh->solid.chunks;t.solidIndexCount=mesh->solid.indices.size();t.heightScale=mesh->solid.heightScale;
    std::memcpy(t.quant, mesh->quant, sizeof t.quant);
    // The same prepared owner is used after a disk reload; visibility never changes stored geometry.
    t.styled[styleZoom] = sharePreparedBatches(std::move(batches), id.layer == 3, t.styled);
    t.indexType = mesh->smallIndices() ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    const VkDeviceSize vertexBytes = mesh->vertices.size() * sizeof(MeshVertex);   // multiple of 8: indices stay aligned
    t.indexOffset = vertexBytes;
    t.solidVertexOffset=mesh->solidOffset();t.solidIndexOffset=t.solidVertexOffset+mesh->solid.vertices.size()*sizeof(SolidVertex);
    const VkDeviceSize bytes = mesh->gpuBytes();
    std::size_t batchCount = 0;
    for (const auto& [z, b] : t.styled) batchCount += b->batches.size();
    if (bytes > 0) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = bytes; bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkResult r = vkCreateBuffer(device_, &bi, nullptr, &t.buffer);
        if (r != VK_SUCCESS) { error = vkError("vertex buffer", r); return false; }
        VkMemoryRequirements req; vkGetBufferMemoryRequirements(device_, t.buffer, &req);
        const auto type = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type == UINT32_MAX) { vkDestroyBuffer(device_, t.buffer, nullptr); error = "no host-visible coherent memory"; return false; }
        VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; mi.allocationSize = req.size; mi.memoryTypeIndex = type;
        if ((r = vkAllocateMemory(device_, &mi, nullptr, &t.memory)) != VK_SUCCESS) {
            vkDestroyBuffer(device_, t.buffer, nullptr); error = vkError("vertex memory", r); return false;
        }
        void* mapped = nullptr;
        if ((r = vkBindBufferMemory(device_, t.buffer, t.memory, 0)) != VK_SUCCESS ||
            (r = vkMapMemory(device_, t.memory, 0, bytes, 0, &mapped)) != VK_SUCCESS) {
            vkDestroyBuffer(device_, t.buffer, nullptr); vkFreeMemory(device_, t.memory, nullptr);
            error = vkError("bind/map vertex memory", r); return false;
        }
        auto* out = static_cast<std::uint8_t*>(mapped);
        std::memcpy(out, mesh->vertices.data(), vertexBytes);
        if (t.indexType == VK_INDEX_TYPE_UINT16) {
            auto* idx = reinterpret_cast<std::uint16_t*>(out + vertexBytes);
            for (std::size_t i = 0; i < mesh->indices.size(); ++i) idx[i] = static_cast<std::uint16_t>(mesh->indices[i]);
        } else {
            std::memcpy(out + vertexBytes, mesh->indices.data(), mesh->indices.size() * 4);
        }
        if(!mesh->solid.vertices.empty()) {
            std::memcpy(out+t.solidVertexOffset,mesh->solid.vertices.data(),mesh->solid.vertices.size()*sizeof(SolidVertex));
            auto* idx=reinterpret_cast<std::uint16_t*>(out+t.solidIndexOffset);
            for(std::size_t i=0;i<mesh->solid.indices.size();++i)idx[i]=static_cast<std::uint16_t>(mesh->solid.indices[i]);
        }
        vkUnmapMemory(device_, t.memory);
        t.allocBytes = req.size;
    }
    // Charter rule 1: CPU vertices are freed once on the GPU. 0 = this was the last reference (nothing else holds them).
    const std::size_t heldAfter = mesh.use_count() == 1 ? 0 : static_cast<std::size_t>(bytes);
    mesh.reset();
    const auto old = tiles_.find(id);
    const bool replacing = old != tiles_.end();
    if (old != tiles_.end()) {
        layerBytes_[id.layer] -= std::min<std::size_t>(layerBytes_[id.layer], old->second.allocBytes);
        retire(old->second.buffer, old->second.memory, old->second.lastFrame);
        tiles_.erase(old);
    }
    diag::log("vk upload tile %d/%u/%u %s style zoom=%d vertices=%zu indices=%zu bytes=%llu batches=%zu buffers=%d ms=%.2f "
              "cpu vertex bytes held after upload=%zu source=%s replaced=%d index bits=16 revision=%llu", id.key.z, id.key.x, id.key.y, kMeshLayerNames[id.layer],
              styleZoom, t.vertexCount, t.indexCount, static_cast<unsigned long long>(bytes), batchCount, bytes > 0 ? 1 : 0,
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - uploadStart).count(), heldAfter, source,
              replacing ? 1 : 0, static_cast<unsigned long long>(id.revision));
    t.lastFrame = frameNumber_;   // a new upload is not evictable for 2 frames (Sol review: lastFrame 0 made it first in line)
    layerBytes_[id.layer] += t.allocBytes;
    tiles_.emplace(id, std::move(t));
    newTileSincePresent_ = true;
    return true;
}

std::vector<VkRenderer::Evicted> VkRenderer::evict(std::size_t keep, const std::size_t budget[kMeshLayers]) {
    std::vector<Evicted> out;
    // Purpose: drop tiles far from the screen and keep each layer near what the view actually draws (owner memory list
    // item 1, 2026-12-14; OUR policy). Before this the count (715 tile-layers) and the 208 MB budgets never triggered on
    // the phone (0 evictions, GPU only grew). Invocation: post-present trim. Contract: pinned coverage, fading tiles and
    // tiles drawn/uploaded in the last 2 frames are never candidates; a dropped tile frees its GPU buffer and its MeshStyle
    // (labels/text/styled batches); it reloads from the built-tile disk cache. Verification: "memory evict" receipts.
    constexpr double kFarHalfScreens = 3.0;              // centre > 1 screen beyond the view edge
    constexpr std::size_t kLayerFloorBytes = 4u << 20;   // never squeeze a layer below 4 MB
    const double ppw = camera_.pixelsPerWorld();
    const double halfW = ppw > 0 ? camera_.widthPx / ppw / 2 : 0, halfH = ppw > 0 ? camera_.groundHeight() / ppw / 2 : 0;
    // Zoom staleness is judged against the levels this layer currently needs (its pinned tiles), not the camera's data
    // level: sparse tilesets (e.g. roads stop at their manifest's top level) keep resident levels below the camera's.
    std::set<int> pinnedLevels[kMeshLayers];
    for (const auto& id : pinned_) pinnedLevels[id.layer].insert(id.key.z);
    const auto levelFar = [&](const TileId& id) {
        const auto& levels = pinnedLevels[id.layer];
        if (levels.empty()) return false;
        int nearest = 99;
        for (int z : levels) nearest = std::min(nearest, std::abs(z - id.key.z));
        return nearest > 2;
    };
    const auto distance = [&](const TileId& id) {
        const double n = std::ldexp(1.0, id.key.z);
        const double dx = std::abs((id.key.x + .5) / n - camera_.cx), dy = std::abs((id.key.y + .5) / n - camera_.cy);
        return std::max(halfW > 0 ? dx / halfW : 0., halfH > 0 ? dy / halfH : 0.);
    };
    std::size_t drawn[kMeshLayers] = {}, limit[kMeshLayers] = {};
    for (const auto& [id, t] : tiles_) if (t.lastFrame + 2 > frameNumber_) drawn[id.layer] += t.allocBytes;
    for (std::uint8_t layer = 0; layer < kMeshLayers; ++layer)
        limit[layer] = std::min(budget[layer], std::max(kLayerFloorBytes, 3 * drawn[layer]));
    const auto over = [&](std::uint8_t layer) { return tiles_.size() > keep || layerBytes_[layer] > limit[layer]; };
    struct Candidate { bool far; double distance; TileId id; };
    std::vector<Candidate> order;
    for (const auto& [id, t] : tiles_)
        if (!pinned_.count(id) && !tileFades_.retains(id) && t.lastFrame + 2 <= frameNumber_) {
            const double d = distance(id);
            order.push_back({d > kFarHalfScreens || levelFar(id), d, id});
        }
    if (order.empty()) return out;
    std::sort(order.begin(), order.end(), [](const Candidate& a, const Candidate& b) {
        return a.far != b.far ? a.far : a.distance > b.distance;   // far tiles first, then farthest first
    });
    for (const auto& c : order) {
        if (!c.far && !over(c.id.layer)) continue;   // near tile in a layer within count and bytes: keep it
        auto it = tiles_.find(c.id);
        layerBytes_[c.id.layer] -= std::min<std::size_t>(layerBytes_[c.id.layer], it->second.allocBytes);
        out.push_back({c.id, static_cast<std::size_t>(it->second.allocBytes), c.far});
        // One line per dropped tile so a trace can replay residency (coverage_check reconciles these in log order).
        diag::log("vk evict tile %d/%u/%u %s revision=%llu bytes=%llu reason=%s", c.id.key.z, c.id.key.x, c.id.key.y,
                  kMeshLayerNames[c.id.layer], static_cast<unsigned long long>(c.id.revision),
                  static_cast<unsigned long long>(it->second.allocBytes), c.far ? "far" : "budget");
        retire(it->second.buffer, it->second.memory, it->second.lastFrame);
        tiles_.erase(it);
    }
    return out;
}

VkRenderer::Trimmed VkRenderer::trimMemory(bool all) {
    Trimmed out;
    if (!device_) return out;
    vkDeviceWaitIdle(device_);   // nothing recorded may still use a buffer, atlas page or descriptor
    for (auto it = tiles_.begin(); it != tiles_.end();) {
        if (!all && pinned_.count(it->first)) { ++it; continue; }
        layerBytes_[it->first.layer] -= std::min<std::size_t>(layerBytes_[it->first.layer], it->second.allocBytes);
        out.tileBytes += it->second.allocBytes; ++out.tiles;
        diag::log("vk evict tile %d/%u/%u %s revision=%llu bytes=%llu reason=trim", it->first.key.z, it->first.key.x,
                  it->first.key.y, kMeshLayerNames[it->first.layer], static_cast<unsigned long long>(it->first.revision),
                  static_cast<unsigned long long>(it->second.allocBytes));
        retire(it->second.buffer, it->second.memory, it->second.lastFrame);
        it = tiles_.erase(it);
    }
    if (all) pinned_.clear();
    for (auto& kept : layerRetained_) kept.clear();   // fade-out copies must not name dropped tiles
    destroyRetired(true);
    if (labels_) { const auto l = labels_->trim(); out.atlasPages = l.pages; out.atlasBytes = l.bytes; out.glyphs = l.glyphs; }
    labelRetry_ = true;   // the next frame lays labels out again from scratch
    return out;
}

// Logical-pixel rectangle -> framebuffer scissor, through the same pre-rotation the vertex shader applies.
bool VkRenderer::physicalScissor(const float rect[4], VkRect2D& out) const {
    float rot[4];
    if (!rotationFor(transform_, rot) || logical_.width == 0 || logical_.height == 0) return false;
    float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
    for (int i = 0; i < 4; ++i) {
        const float lx = 2.f * rect[i & 1 ? 2 : 0] / logical_.width - 1.f, ly = (2.f * rect[i & 2 ? 3 : 1] / logical_.height - 1.f)*camera_.groundCos();
        const float px = (rot[0] * lx + rot[1] * ly + 1.f) * 0.5f * extent_.width;
        const float py = (rot[2] * lx + rot[3] * ly + 1.f) * 0.5f * extent_.height;
        minX = std::min(minX, px); maxX = std::max(maxX, px); minY = std::min(minY, py); maxY = std::max(maxY, py);
    }
    const float x0 = std::clamp(std::floor(minX), 0.f, static_cast<float>(extent_.width));
    const float y0 = std::clamp(std::floor(minY), 0.f, static_cast<float>(extent_.height));
    const float x1 = std::clamp(std::ceil(maxX), 0.f, static_cast<float>(extent_.width));
    const float y1 = std::clamp(std::ceil(maxY), 0.f, static_cast<float>(extent_.height));
    out.offset = {static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0)};
    out.extent = {static_cast<std::uint32_t>(x1 - x0), static_cast<std::uint32_t>(y1 - y0)};
    return out.extent.width > 0 && out.extent.height > 0;
}

VkRenderer::Result VkRenderer::drawTiles(const std::vector<DrawItem>& items, int styleZoom, std::uint32_t background,
                                         std::string& error, double& cpuMs, FrameStats& stats,bool sceneChanged) {
    const auto start = std::chrono::steady_clock::now();
    stats = {};
    auto stageAt = start;
    const auto finishStage = [&](std::size_t index) {
        const auto now = std::chrono::steady_clock::now();
        stats.wallStages[index] = std::chrono::duration<double, std::milli>(now - stageAt).count();
        stageAt = now;
    };
    Frame& f = frames_[frame_];
    // Every call whose failure invalidates the next step is checked; a failure ends the renderer (the core recreates it on
    // the next surface event) instead of submitting a half-recorded or invalid command buffer.
    VkResult r = vkWaitForFences(device_, 1, &f.fence, VK_TRUE, UINT64_MAX);
    if (r != VK_SUCCESS) { error = vkError("vkWaitForFences", r); return Result::Failed; }
    finishStage(0);
    destroyRetired(false);   // this slot's previous frame (frameNumber_ - 2) is done: its retired buffers can go
    std::uint32_t index = 0;
    r = vkAcquireNextImageKHR(device_, swapchain_, 1000000000ull, f.acquired, VK_NULL_HANDLE, &index);   // 1 s, never forever
    if (r == VK_TIMEOUT || r == VK_NOT_READY) return Result::Retry;
    if (r == VK_ERROR_OUT_OF_DATE_KHR) return Result::Recreate;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { error = vkError("vkAcquireNextImageKHR", r); return Result::Failed; }
    const bool suboptimal = r == VK_SUBOPTIMAL_KHR;
    finishStage(1);
    // Purpose: split the existing record wall interval without changing its public five-stage contract.
    // Invocation: both ordinary and fade-only drawTiles callers, on the render thread.
    // Contract: four steady-clock boundaries, no GPU wait/allocation/logging per frame; elapsed time
    // includes scheduling and driver waits, so it is not CPU sample attribution or GPU execution time.
    // Verification: interval-order/source parse checks; actual timings require the next phone build.
    std::array<double, 4> recordParts{};
    auto recordPartAt = stageAt;
    const auto finishRecordPart = [&](std::size_t part) {
        const auto now = std::chrono::steady_clock::now();
        recordParts[part] = std::chrono::duration<double, std::milli>(now - recordPartAt).count();
        recordPartAt = now;
    };
    if ((r = vkResetFences(device_, 1, &f.fence)) != VK_SUCCESS) { error = vkError("vkResetFences", r); return Result::Failed; }
    if ((r = vkResetCommandBuffer(f.cmd, 0)) != VK_SUCCESS) { error = vkError("vkResetCommandBuffer", r); return Result::Failed; }
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if ((r = vkBeginCommandBuffer(f.cmd, &begin)) != VK_SUCCESS) { error = vkError("vkBeginCommandBuffer", r); return Result::Failed; }
    // Purpose: prepare event-driven display layout/first-use glyph and artwork transfers before map drawing.
    // Invocation: demanded frame after its fence. Contract: source packed paths stay immutable;
    // platform shaping is worker-owned; raster callbacks demand another frame, no UI work/full-screen bitmap.
    // Verification: Actions label draw counters, atlas budget and actual pan/zoom screenshots.
    clock_.tick();
    const bool selectionChanged=sceneChanged&&tileFades_.changed(items);
    if(sceneChanged)tileFades_.select(items,camera_,clock_.now,fades_);
    const auto completedTiles=tileFades_.advance(camera_,clock_.now);
    paintItems_.clear();paintItems_.reserve(tileFades_.size());
    tileFades_.each([&](const DrawItem& item){paintItems_.push_back(item);});
    // Purpose: OWNER DESIGN 2026-12-14 (not iOS): detail streets (layer 2) and buildings (layer 3) fade in when they start
    // drawing and out when they stop, linear 0.5 s (fade_state.hpp LayerFade). Invocation: every acquired frame.
    // Contract: present = an item of the layer whose GPU tile can draw. While present, its items are kept (capacity reused);
    // while fading out they are drawn again at the current camera (same tileTransform/tileScreenRect as TileFades) in the
    // last paint stage. Their tiles stay resident: drawing updates lastFrame, which evict() protects for 2 frames.
    // Verification: "layer fade" start/done receipts in the auto-uploaded log; Actions tour zooms across both limits.
    for(std::size_t k=0;k<2;++k){
        const std::uint8_t layer=k?3:2;auto& fade=layerFades_[k];auto& kept=layerRetained_[k];
        const auto drawable=[&](const DrawItem& item){if(item.id.layer!=layer||item.opacity<=0)return false;
            const auto t=tiles_.find(item.id);return t!=tiles_.end()&&t->second.buffer&&!t->second.styled.empty();};
        const bool present=std::any_of(paintItems_.begin(),paintItems_.end(),drawable);
        if(const int begun=fade.step(present,clock_.dt,clock_.now))
            diag::log("layer fade start layer=%s direction=%s alpha=%.3f configuredMs=500",kMeshLayerNames[layer],begun>0?"in":"out",fade.alpha);
        if(present){kept.clear();
            for(auto& item:paintItems_)if(item.id.layer==layer){kept.push_back(item);item.opacity*=fade.alpha;}}
        else if(fade.alpha>0){const auto stage=paintItems_.empty()?std::uint64_t(0):paintItems_.back().paintStage;
            for(auto item:kept){tileTransform(camera_,item.id.key,item.transform);tileScreenRect(camera_,item.region,item.rect);
                item.clip=true;item.paintStage=stage;item.opacity*=fade.alpha;paintItems_.push_back(item);}}
        if(layerFadeWasActive_[k]&&!fade.active())
            diag::log("layer fade done layer=%s direction=%s elapsedMs=%.1f configuredMs=500",kMeshLayerNames[layer],fade.present?"in":"out",(clock_.now-fade.started)*1000);
        layerFadeWasActive_[k]=fade.active();
    }
    const bool cameraChanged=layoutCamera_.cx!=camera_.cx||layoutCamera_.cy!=camera_.cy||layoutCamera_.zoom!=camera_.zoom||
        layoutCamera_.widthPx!=camera_.widthPx||layoutCamera_.heightPx!=camera_.heightPx||layoutCamera_.oblique!=camera_.oblique;
    const bool layoutChanged=sceneChanged||selectionChanged||cameraChanged||labelRetry_;
    if(layoutChanged){textTiles_.clear();textTiles_.reserve(items.size());
        for(const auto& item:items){auto it=tiles_.find(item.id);if(it==tiles_.end()||!it->second.style->text)continue;
            const auto& t=it->second;VkLabels::Tile text{t.style.get(),{t.quant[0],t.quant[1],t.quant[2],t.quant[3]},
                {item.transform[0],item.transform[1],item.transform[2],item.transform[3]},
                {0,0,static_cast<float>(logical_.width),static_cast<float>(logical_.height)}};
            text.transform[1]*=camera_.groundCos();text.transform[3]*=camera_.groundCos();
            if(item.clip){std::copy(item.rect,item.rect+4,text.clip.begin());text.clip[1]=(text.clip[1]-logical_.height/2.f)*camera_.groundCos()+logical_.height/2.f;
                text.clip[3]=(text.clip[3]-logical_.height/2.f)*camera_.groundCos()+logical_.height/2.f;}text.family=item.family;text.source=item.id.key;text.revision=item.id.revision;textTiles_.push_back(text);}}
    for(auto& text:textTiles_)text.opacity=tileFades_.opacity(text.family,text.revision);
    finishRecordPart(0);
    if(!labels_->prepare(f.cmd,frame_,frameNumber_,textTiles_,camera_,clock_,fades_,layoutChanged,stats.labels,error))return Result::Failed;
    finishRecordPart(1);
    labelRetry_=stats.labels.retry;layoutCamera_=camera_;
    std::array<std::size_t, 2> buildingWork{};
    VkClearValue clears[2]{};
    float bg[4]; colorOf(background, bg);
    std::memcpy(clears[0].color.float32, bg, sizeof bg);
    clears[1].depthStencil = {1.f, 0};
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = renderPass_; rb.framebuffer = framebuffers_[index]; rb.renderArea = {{0, 0}, extent_};
    rb.clearValueCount = 2; rb.pClearValues = clears;
    vkCmdBeginRenderPass(f.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    {
        VkViewport viewport{0, 0, static_cast<float>(extent_.width), static_cast<float>(extent_.height), 0, 1};
        const VkRect2D full{{0, 0}, extent_};
        vkCmdSetViewport(f.cmd, 0, 1, &viewport);
        Push push{};
        const float w = static_cast<float>(logical_.width), h = static_cast<float>(logical_.height);
        rotationFor(transform_, push.rotation);
        push.line[0] = 2.f / w; push.line[1] = 2.f / h;
        push.view[0]=camera_.groundCos();push.view[1]=camera_.oblique?0.7071067811865475f:0.f;
        VkPipeline bound = VK_NULL_HANDLE;
        // Owner request 2026-12-14: fewer per-frame commands (the emulator's gfxstream driver mallocs per vkCmd*;
        // heapprofd r49181857836: pushes 364 MB, scissors 128 MB of tour churn). An identical repeat is skipped: dynamic
        // scissor and push values stay set across binds of these pipelines (all from make(): scissor dynamic, layout_;
        // Vulkan Guide dynamic-state and push-constant lifetime). Tracking is per command buffer, reset every frame.
        VkRect2D scissorSet{};bool haveScissor=false;Push pushed{};bool havePush=false;
        const auto setScissor=[&](const VkRect2D& s){
            if(haveScissor&&s.offset.x==scissorSet.offset.x&&s.offset.y==scissorSet.offset.y&&
               s.extent.width==scissorSet.extent.width&&s.extent.height==scissorSet.extent.height){++stats.commandsSkipped;return;}
            vkCmdSetScissor(f.cmd,0,1,&s);scissorSet=s;haveScissor=true;++stats.scissors;};
        // Resolve each item to its GPU tile once; items whose tile is not on the GPU (or whose clip is empty) are skipped.
        // Each item uses its tile's batches for this style zoom, or the nearest style zoom it has (restyle still on its way):
        // a tile never disappears because its colours for the new zoom are not computed yet.
        auto& live=live_;live.clear();live.reserve(paintItems_.size());
        for (const auto& item : paintItems_) {
            auto it = tiles_.find(item.id);
            if (it == tiles_.end() || !it->second.buffer || it->second.styled.empty()) continue;
            VkRect2D sc = full;
            if (item.clip && !physicalScissor(item.rect, sc)) continue;
            const auto& styled = it->second.styled;
            auto pick = styled.find(styleZoom);
            if (pick == styled.end()) {
                pick = styled.begin();
                for (auto s = styled.begin(); s != styled.end(); ++s)
                    if (std::abs(s->first - styleZoom) < std::abs(pick->first - styleZoom)) pick = s;
            }
            it->second.lastFrame = frameNumber_;
            live.push_back({&it->second, &item, sc, &pick->second->batches, &pick->second->visibility});
            ++stats.tiles;
        }
        const Live* current = nullptr;
        const auto use = [&](const Live& l) {
            if (current == &l) return;
            current = &l;
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(f.cmd, 0, 1, &l.tile->buffer, &offset);
            vkCmdBindIndexBuffer(f.cmd, l.tile->buffer, l.tile->indexOffset, l.tile->indexType);
            setScissor(l.scissor);
            // Mesh positions are q in [-1, 1] per axis: tile = q * quant.xy + quant.zw, clip = tile * t.xy + t.zw.
            const float* t = l.item->transform;
            const float* q = l.tile->quant;
            push.transform[0] = t[0] * q[0]; push.transform[1] = t[1] * q[1];
            push.transform[2] = t[0] * q[2] + t[2]; push.transform[3] = t[1] * q[3] + t[3];
        };
        const auto drawBatch = [&](const DrawBatch& b) {
            if(b.bounded){
                // Reuse stencil-then-bounded-cover: avoid thousands of full-tile cover rasters and offscreen draws.
                // Bounds include one packed-position quantum plus stroke/miter and pixel rounding, in logical pixels.
                const auto* t=current->item->transform;
                const float x0=(b.bounds[0]*t[0]+t[2]+1)*w/2,x1=(b.bounds[2]*t[0]+t[2]+1)*w/2;
                const float y0=(b.bounds[1]*t[1]+t[3]+1)*h/2,y1=(b.bounds[3]*t[1]+t[3]+1)*h/2;
                const float pad=2*b.halfWidthPt*density_+1+std::max(std::abs(push.transform[0])*w,std::abs(push.transform[1])*h)/65534.f;
                float rect[]={std::min(x0,x1)-pad,std::min(y0,y1)-pad,std::max(x0,x1)+pad,std::max(y0,y1)+pad};
                if(current->item->clip){rect[0]=std::max(rect[0],current->item->rect[0]);rect[1]=std::max(rect[1],current->item->rect[1]);
                    rect[2]=std::min(rect[2],current->item->rect[2]);rect[3]=std::min(rect[3],current->item->rect[3]);}
                VkRect2D scissor;if(rect[0]>=rect[2]||rect[1]>=rect[3]||!physicalScissor(rect,scissor))return false;
                setScissor(scissor);
            }
            const auto mode=b.kind==DrawBatch::Kind::Stencil?0:
                b.kind==DrawBatch::Kind::Cover||b.kind==DrawBatch::Kind::LineCover?1:b.kind==DrawBatch::Kind::LineMask?3:2;
            const VkPipeline direct[]={stencilPipe_,coverPipe_,linePipe_,lineMaskPipe_};
            const VkPipeline pipe=direct[mode];
            if (pipe != bound) { vkCmdBindPipeline(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); bound = pipe; }
            colorOf(b.argb, push.color);push.color[3]*=current->item->opacity;
            const bool line = b.kind == DrawBatch::Kind::Line || b.kind == DrawBatch::Kind::LineMask || b.kind == DrawBatch::Kind::LineCover;
            // Purpose: reuse the flat shader for metre-width lane paint and source-mapped crosswalk stripes.
            // Invocation: each retained batch. Contract: tile-local width scales with its original tile, including
            // fallback; ordinary road widths stay in points. Affine mapping is converted to the packed position domain.
            // Visual: white/coloured lane markings and 1:1 crosswalk bars. Verification: detail fixture and CI screenshots.
            const float units = b.widthInTileUnits ? std::abs(current->item->transform[0]) * w / 2 : density_;
            push.line[2] = line ? b.halfWidthPt * units : 0.f;
            const float* q = current->tile->quant;
            push.stripe[0] = b.stripe[0] * q[0]; push.stripe[1] = b.stripe[1] * q[1];
            push.stripe[2] = b.stripe[0] * q[2] + b.stripe[1] * q[3] + b.stripe[2];
            push.stripe[3] = b.kind == DrawBatch::Kind::LineMask || b.kind == DrawBatch::Kind::Stencil ? 0 : b.stripe[3];
            if (havePush && std::memcmp(&push, &pushed, sizeof push) == 0) ++stats.commandsSkipped;
            else { vkCmdPushConstants(f.cmd, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
                   pushed = push; havePush = true; ++stats.pushes; }
            // Purpose: split a material range across immutable UInt16 domains without changing stencil/pass order.
            // Invocation: every indexed batch; contract: all chunks share one buffer and a per-draw vertex base.
            // Verification: CI reconstructs oversized mesh triangles and exercises this path in the emulator.
            const auto& chunks = current->tile->chunks;
            auto c = std::lower_bound(chunks.begin(), chunks.end(), b.first,
                [](const MeshChunk& chunk, std::uint32_t first) { return chunk.first + chunk.count <= first; });
            for (; c != chunks.end() && c->first < b.first + b.count; ++c) {
                const auto first = std::max(b.first, c->first);
                const auto end = std::min(b.first + b.count, c->first + c->count);
                vkCmdDrawIndexed(f.cmd, end - first, 1, first, static_cast<std::int32_t>(c->vertexOffset), 0);
            }
            ++stats.batches; stats.vertices += b.count;
            // Purpose: distinguish prepared content from submitted visible colour draws for parity acceptance.
            // Invocation: this frame's clipped detail batches; contract: exclude stencil-only masks, no per-draw logging.
            // Verification: Actions requires surfaces, lanes and crosswalk submissions during the real-touch tour.
            if (current->item->id.layer == 2 && b.kind != DrawBatch::Kind::LineMask && b.count) {
                if (b.pass == 4) ++stats.detailLanes;
                else if (b.pass == 5) ++stats.detailCrosswalks;
                else ++stats.detailSurfaces;
            }
            return true;
        };
        // Purpose: source terrain sits below base land-use fills, exactly as MapFlatLayers orders the flat reference.
        // Contract: independent resource clips; all geometry stays retained. Verification: Actions park/street captures.
        // Purpose: paint retained earlier pieces, then newly admitted sources, each stage in its own pass order.
        // Invocation: acquired frames. Contract: admitted sources appear at full opacity at once, as in iOS
        // VectorKit 24B156 (no time-based 2D tile fade; its map fades are per-draw shader constants). Earlier
        // pieces stay only where no admitted source covers them yet. No offscreen copy or extra pass.
        // Verification: fade_check instant-arrival cases and Actions tour receipts.
        for(std::size_t stageBegin=0;stageBegin<live.size();){
            const auto paintStage=live[stageBegin].item->paintStage;
            std::size_t stageEnd=stageBegin;while(stageEnd<live.size()&&live[stageEnd].item->paintStage==paintStage)++stageEnd;
            const auto first=live.begin()+stageBegin,last=live.begin()+stageEnd;
            if(std::none_of(first,last,[](const auto& l){return l.item->opacity>0;})){stageBegin=stageEnd;continue;}
            if(stageBegin){VkClearAttachment depth{};depth.aspectMask=VK_IMAGE_ASPECT_DEPTH_BIT;depth.clearValue.depthStencil={1,0};
                VkClearRect rectangle{full,0,1};vkCmdClearAttachments(f.cmd,1,&depth,1,&rectangle);}
            current=nullptr;bound=VK_NULL_HANDLE;
        for (const auto& l : live) {
            if(l.item->paintStage!=paintStage)continue;
            if (l.item->id.layer != 2) continue;
            for (const auto& b : *l.batches) if (b.pass == 0) { use(l); drawBatch(b); }
        }
        // Pass 0: areas, tile by tile in item order (tiles do not overlap; a fallback ancestor comes first so the tiles it
        // stands in for are not hidden - core puts ancestors before real tiles).
        for (const auto& l : live) {
            if(l.item->paintStage!=paintStage)continue;
            if (l.item->id.layer != 0) continue;
            for (const auto& b : *l.batches) if (b.pass == 0) { use(l); drawBatch(b); }
        }
        // Purpose: detailed land cover replaces coarse land colours without covering streets at high zoom.
        // Invocation: every fade cohort, after base fills and before footprints/casing/road surfaces.
        // Contract: pass6 is a semantic layer, not a numerically later street pass; existing clips and
        // tile alpha remain shared with the source family. No new geometry, upload or frame scheduling.
        // Verification: real-tile --road-cover host gate plus source pass-order check; phone render follows build.
        for (const auto& l : live) {
            if (l.item->paintStage != paintStage || l.item->id.layer != 2) continue;
            for (const auto& b : *l.batches) if (b.pass == 6) { use(l); drawBatch(b); }
        }
        // Purpose: include style-1 lines as well as style-20 roads in the existing casing/fill passes.
        // Footprint stencil fills/outlines sit above land-use and below streets/text; all resources keep their own clips.
        // Invocation: retained style73 layer; in oblique mode keep its2D footprint when solid geometry is absent.
        // Contract: use existing batches until roofs/walls exist, no rebuild/download or global layer barrier.
        // Verification: Actions content counts and immediate2D/3D toggle screenshots.
        // Purpose: query VectorKit's4x4 cell layout before per-building stencil/cover/stroke preparation.
        // Invocation: each flat-building tile in each fade cohort, including3D's flat-content fallback.
        // Contract: retain packed buffers and exact final scissors; ordered selection preserves courtyards,
        // source clips, alpha and every draw sibling. Index lifetime matches the selected style generation.
        // Verification: content_check compares final visible batch identities with the old linear pass;
        // existing auto-uploaded record breakdown reports visited/total work from its correlated frame.
        for(const auto& l:live)if(l.item->paintStage==paintStage&&l.item->id.layer==3&&(!camera_.oblique||l.tile->solidChunks.empty())) {
            const auto view=buildingView(l.item->transform,l.tile->quant,l.item->clip?l.item->rect:nullptr,
                                         w,h,density_,camera_.groundCos(),l.visibility->halfWidth());
            buildingWork[1]+=l.batches->size();
            l.visibility->each(view,buildingSelection_,[&](std::size_t index) {
                const auto& b=(*l.batches)[index];
                if(!buildingIntersects(b,view))return;
                ++buildingWork[0];
                if(b.pass==0){use(l);if(drawBatch(b)&&b.kind==DrawBatch::Kind::Cover)++stats.footprints;}
            });
        }
        // Invocation: every frame's retained batch list. Contract: native PID104 sort spans BOTH sources; each keeps
        // its own resource clip and packed buffer, no extra upload or geometry build. Verification: mixed base CI/tour.
        for (std::uint8_t pass = 1; pass <= 5; ++pass) {
            auto& run=run_;run.clear();
            for (const auto& l : live) {
            if(l.item->paintStage!=paintStage)continue;
                if(l.item->id.layer==3)continue; // footprint batches belong solely to pass0;3D has its own indexed pass
                // Display-only switch: retain source beds/kerbs, skip lane/crosswalk masks AND colour submissions.
                if (!markingsVisible_ && l.item->id.layer == 2 && (pass == 4 || pass == 5)) continue;
                for (const auto& b : *l.batches) if (b.pass == pass) run.push_back({&l, &b});
            }
            std::sort(run.begin(),run.end(),[](const auto& a,const auto& b){
                if(a.second->order!=b.second->order)return a.second->order<b.second->order;
                return a.first!=b.first?a.first<b.first:a.second<b.second;});
            for (const auto& [l, b] : run) { use(*l); drawBatch(*b); }
        }
        // Purpose: draw whole border buildings once per retained source, after streets and before billboard names.
        // Invocation:3D frame. Contract: one existing tile buffer, depth-tested roofs/walls, no upload/style/tessellation;
        // source physical heights use this latitude's ground metre scale. Verification: actual presented triangle log/tour.
        if(camera_.oblique) {
            auto& drawn=solidDrawn_;drawn.clear();double depthRange=std::max(w,h)*8.0;
            const auto pixelsPerMetre=[&](const TileId& id){const double n=std::exp2(id.key.z);
                const double metres=40075016.686/n/std::cosh(3.141592653589793*(1-2*(id.key.y+0.5)/n));
                return camera_.pixelsPerWorld()/n/metres;};
            for(const auto& l:live)if(l.item->paintStage==paintStage&&l.item->id.layer==3)depthRange=std::max(depthRange,l.tile->heightScale*pixelsPerMetre(l.item->id)*4);
            vkCmdBindPipeline(f.cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,solidPipe_);setScissor(full);
            for(const auto& l:live)if(l.item->paintStage==paintStage&&l.item->id.layer==3&&l.tile->solidIndexCount&&std::find(drawn.begin(),drawn.end(),l.item->id)==drawn.end()){
                drawn.push_back(l.item->id);use(l);setScissor(full);
                vkCmdBindVertexBuffers(f.cmd,0,1,&l.tile->buffer,&l.tile->solidVertexOffset);
                vkCmdBindIndexBuffer(f.cmd,l.tile->buffer,l.tile->solidIndexOffset,VK_INDEX_TYPE_UINT16);
                push.view[2]=static_cast<float>(l.tile->heightScale*pixelsPerMetre(l.item->id));push.view[3]=static_cast<float>(1/depthRange);
                std::uint32_t color=0xffd8d5cfu;
                for(const auto& b:*l.batches)if(b.kind==DrawBatch::Kind::Cover){color=b.argb;break;}
                colorOf(color,push.color);push.color[3]=l.item->opacity;
                if(havePush&&std::memcmp(&push,&pushed,sizeof push)==0)++stats.commandsSkipped;
                else{vkCmdPushConstants(f.cmd,layout_,VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof push,&push);pushed=push;havePush=true;++stats.pushes;}
                for(const auto& c:l.tile->solidChunks){vkCmdDrawIndexed(f.cmd,c.count,1,c.first,static_cast<std::int32_t>(c.vertexOffset),0);++stats.batches;stats.vertices+=c.count;stats.solidTriangles+=c.count/3;}
            }
        }
            stageBegin=stageEnd;
        }
    }
    finishRecordPart(2);
    const VkRect2D textScissor{{0,0},extent_};vkCmdSetScissor(f.cmd,0,1,&textScissor);
    float textRotation[4];rotationFor(transform_,textRotation);labels_->draw(f.cmd,frame_,textRotation,stats.labels);
    vkCmdEndRenderPass(f.cmd);
    if ((r = vkEndCommandBuffer(f.cmd)) != VK_SUCCESS) { error = vkError("vkEndCommandBuffer", r); return Result::Failed; }
    finishRecordPart(3);
    finishStage(2);
    const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1; si.pWaitSemaphores = &f.acquired; si.pWaitDstStageMask = &wait;
    si.commandBufferCount = 1; si.pCommandBuffers = &f.cmd; si.signalSemaphoreCount = 1; si.pSignalSemaphores = &rendered_[index];
    if ((r = vkQueueSubmit(queue_, 1, &si, f.fence)) != VK_SUCCESS) { error = vkError("vkQueueSubmit", r); return Result::Failed; }
    finishStage(3);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &rendered_[index]; pi.swapchainCount = 1; pi.pSwapchains = &swapchain_; pi.pImageIndices = &index;
    r = vkQueuePresentKHR(queue_, &pi);
    finishStage(4);
    frame_ = (frame_ + 1) % 2;
    ++frameNumber_;
    cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR || suboptimal) return Result::Recreate;
    if (r != VK_SUCCESS) { error = vkError("vkQueuePresentKHR", r); return Result::Failed; }
    // Purpose: automatically deliver a correlated slow-frame breakdown through the existing bounded uploader.
    // Invocation: successful presentation only, including the caller's fade-only early-continue path.
    // Contract: numeric timing data only; no new thread, timer, permission, endpoint or per-frame log.
    // Verification: review both callers and report reset; delivery uses the already observed diag sink.
    ++recordSamples_;
    commandCounts_[0] += stats.pushes; commandCounts_[1] += stats.scissors; commandCounts_[2] += stats.commandsSkipped;
    commandCounts_[3] += stats.labels.descriptorBinds; commandCounts_[4] += stats.labels.pushes; commandCounts_[5] += stats.labels.commandsSkipped;
    if (stats.wallStages[2] >= worstRecordMs_) {
        worstRecordMs_ = stats.wallStages[2];
        worstRecordParts_ = recordParts;
        worstBuildingWork_ = buildingWork;
        worstRecordLayout_ = layoutChanged;
    }
    const auto reportAt = std::chrono::steady_clock::now();
    if (reportAt - lastRecordReport_ >= std::chrono::seconds(1)) {
        diag::log("vk record breakdown samples=%zu worstMs=%.2f setupMs=%.2f labelPrepareMs=%.2f mapMs=%.2f labelDrawEndMs=%.2f layout=%d buildingVisited=%zu buildingTotal=%zu",
                  recordSamples_, worstRecordMs_, worstRecordParts_[0], worstRecordParts_[1],
                  worstRecordParts_[2], worstRecordParts_[3], worstRecordLayout_ ? 1 : 0,
                  worstBuildingWork_[0], worstBuildingWork_[1]);
        // Command totals for this second (issued vs identical repeats skipped), map pass then label pass.
        diag::log("vk commands per second map pushes=%zu scissors=%zu skipped=%zu labels binds=%zu pushes=%zu skipped=%zu",
                  commandCounts_[0], commandCounts_[1], commandCounts_[2], commandCounts_[3], commandCounts_[4], commandCounts_[5]);
        commandCounts_.fill(0);
        recordSamples_ = 0;
        worstRecordMs_ = 0;
        worstRecordParts_.fill(0);
        lastRecordReport_ = reportAt;
    }
    // First-visible label cost receipts are emitted only after the actual successful presentation.
    labels_->presented();tileFades_.presented();
    const auto activeFades=tileFades_.active()+labels_->activeCount();fades_.peak=std::max(fades_.peak,std::uint64_t(activeFades));
    if(completedTiles)diag::log("tile shown count=%zu fadeMs=0",completedTiles); // iOS: admitted sources appear at once
    const bool countersChanged=fades_.shows!=loggedFades_.shows||fades_.hides!=loggedFades_.hides||fades_.tiles!=loggedFades_.tiles||
        fades_.zoomCuts!=loggedFades_.zoomCuts||fades_.peak!=loggedFades_.peak;
    if(countersChanged||selectionChanged||(!fading()&&fadeWasActive_))
        diag::log("fade session shows=%llu hides=%llu tiles=%llu zoomCuts=%llu peak=%llu midLabels=%llu midTiles=%llu active=%zu showMs=400 hideMs=400 tileMs=0",
            (unsigned long long)fades_.shows,(unsigned long long)fades_.hides,(unsigned long long)fades_.tiles,
            (unsigned long long)fades_.zoomCuts,(unsigned long long)fades_.peak,(unsigned long long)fades_.midLabels,(unsigned long long)fades_.midTiles,activeFades);
    loggedFades_=fades_;fadeWasActive_=fading();
    // Purpose: prove same-generation HOME/resume reused the actual presented GPU resources, without an upload.
    // Invocation: once per attached Surface after a successful frame. Contract: deduplicated IDs, existing auto-upload,
    // no per-frame/per-tile logging. Verification: startup cache checks require both exact start-source identities.
    if(retainedPresentation_&&stats.vertices>0){
        std::set<TileId> reported;
        for(const auto& item:items)if(hasTile(item.id)&&reported.insert(item.id).second)
            diag::log("vk retained tile %d/%u/%u %s source=gpu revision=%llu",item.id.key.z,item.id.key.x,item.id.key.y,
                kMeshLayerNames[item.id.layer],static_cast<unsigned long long>(item.id.revision));
        retainedPresentation_=false;
    }
    // CI checks for this line (core-app.yml): newly uploaded tiles reached the screen. At most once per second.
    const auto now = std::chrono::steady_clock::now();
    if (newTileSincePresent_ && stats.vertices > 0 && now - lastPresentLog_ >= std::chrono::seconds(1)) {
        newTileSincePresent_ = false;
        lastPresentLog_ = now;
        justPresentedScene_ = true;
        diag::log("frame presented with scene vertices=%zu batches=%zu tiles=%zu extent=%ux%u", stats.vertices, stats.batches,
                  stats.tiles, extent_.width, extent_.height);
    }
    return Result::Presented;
}
}  // namespace iosmaps::core
