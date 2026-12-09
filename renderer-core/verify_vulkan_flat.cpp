#include "vulkan_flat.hpp"
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <map>

namespace {
using namespace iosmaps;
constexpr uint32_t size = 512;
void require(bool ok, const char* text) { if (!ok) throw std::runtime_error(text); }
void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(operation) + " result=" + std::to_string(result));
}
std::vector<uint8_t> read(const std::string& path) {
    std::ifstream input(path, std::ios::binary); require(bool(input), "real fixture missing");
    return {(std::istreambuf_iterator<char>(input)), {}};
}

// Purpose: prove partial coverage only at an original polygon's external boundary.
// Invocation: complete-image comparison, including deliberately damaged image controls.
// Contract: use the CTS coverage model's floor/ceil alternatives on the queried raster
// grid, without its additional three-subpixel margin. Internal diagonals, clip-border
// discrepancies, strokes and colour/alpha changes receive no exception. No pixel id or
// mismatch-count allowance is stored. Reference: Khronos VK-GL-CTS,
// framework/common/tcuRasterizationVerifier.cpp:calculateTriangleCoverage.
// Verification: every pixel remains checked; missing-interior controls and exact repeat
// frames must pass in addition to geometry bytes/guards and camera-only reuse.
bool boundaryEvidence(const VulkanFlatGeometry& geometry, const VulkanFlatPush& push,
        double x, double y, uint32_t vkBits, GLint glBits, bool log = true, double* externalDistance = nullptr) {
    if (geometry.stroke || !geometry.indices.empty()) return false;
    require(vkBits >= 4 && vkBits <= 16 && glBits >= 4 && glBits <= 16, "unsupported raster precision proof");
    const double grid = std::ldexp(1.0, -std::min(vkBits, static_cast<uint32_t>(glBits)));
    using Point = std::array<double, 2>;
    struct Edge { Point a, b; size_t count = 0; };
    std::map<std::array<uint32_t, 4>, Edge> edges;
    auto project = [&](double u, double v) {
        double input[] = {u * push.transform[0] + push.transform[2], v * push.transform[1] + push.transform[3], 0, 1};
        double clip[4]{};
        for (int row = 0; row < 4; ++row) for (int k = 0; k < 4; ++k) clip[row] += push.camera[k * 4 + row] * input[k];
        require(clip[3] > 0, "boundary probe behind camera");
        return Point{(clip[0] / clip[3] + 1) * size / 2, (1 - clip[1] / clip[3]) * size / 2};
    };
    auto distance = [&](Point a, Point b) {
        double dx = b[0] - a[0], dy = b[1] - a[1], length = dx * dx + dy * dy;
        double t = length == 0 ? 0 : std::clamp(((x-a[0])*dx + (y-a[1])*dy) / length, 0.0, 1.0);
        return std::hypot(x - a[0] - t * dx, y - a[1] - t * dy);
    };
    bool inside = false;
    for (size_t tri = 0; tri < geometry.vertices.size(); tri += 36) {
        Point points[3]; std::array<uint32_t, 2> keys[3];
        for (int i = 0; i < 3; ++i) {
            float xy[2]; std::memcpy(xy, geometry.vertices.data() + tri + i * 12, 8);
            std::memcpy(keys[i].data(), xy, 8); points[i] = project(xy[0], xy[1]);
        }
        double cross[3];
        for (int i = 0; i < 3; ++i) {
            int j = (i + 1) % 3;
            cross[i] = (points[j][0]-points[i][0])*(y-points[i][1]) - (points[j][1]-points[i][1])*(x-points[i][0]);
            int first = keys[i] < keys[j] ? i : j, second = first == i ? j : i;
            std::array<uint32_t, 4> key{keys[first][0], keys[first][1], keys[second][0], keys[second][1]};
            auto& edge = edges[key]; edge.a = points[first]; edge.b = points[second]; edge.count++;
        }
        double area = (points[1][0]-points[0][0])*(points[2][1]-points[0][1]) - (points[1][1]-points[0][1])*(points[2][0]-points[0][0]);
        if (area != 0 && ((cross[0]>=0 && cross[1]>=0 && cross[2]>=0) || (cross[0]<=0 && cross[1]<=0 && cross[2]<=0))) inside = true;
    }
    double external = std::numeric_limits<double>::infinity(), any = external, clip = external;
    bool ambiguous = false;
    for (const auto& pair : edges) {
        double d = distance(pair.second.a, pair.second.b); any = std::min(any, d);
        if (pair.second.count != 1) continue;
        external = std::min(external, d);
        auto alternatives = [&](Point p) {
            double loX = std::floor(p[0] / grid) * grid, hiX = std::ceil(p[0] / grid) * grid;
            double loY = std::floor(p[1] / grid) * grid, hiY = std::ceil(p[1] / grid) * grid;
            return std::array<Point, 4>{Point{loX,loY}, Point{hiX,loY}, Point{hiX,hiY}, Point{loX,hiY}};
        };
        auto a = alternatives(pair.second.a), b = alternatives(pair.second.b);
        double low = std::numeric_limits<double>::infinity(), high = -low;
        double minX = low, minY = low, maxX = high, maxY = high;
        for (Point pa : a) for (Point pb : b) {
            double cross = (pb[0]-pa[0])*(y-pa[1]) - (pb[1]-pa[1])*(x-pa[0]);
            low = std::min(low, cross); high = std::max(high, cross);
            minX = std::min({minX,pa[0],pb[0]}); minY = std::min({minY,pa[1],pb[1]});
            maxX = std::max({maxX,pa[0],pb[0]}); maxY = std::max({maxY,pa[1],pb[1]});
        }
        if (low <= 0 && high >= 0 && x >= minX && x <= maxX && y >= minY && y <= maxY) ambiguous = true;
    }
    Point corners[] = {project(push.clip[0],push.clip[1]), project(push.clip[2],push.clip[1]),
        project(push.clip[2],push.clip[3]), project(push.clip[0],push.clip[3])};
    bool clipPositive = true, clipNegative = true;
    for (int i = 0; i < 4; ++i) {
        Point a = corners[i], b = corners[(i+1)%4]; clip = std::min(clip, distance(a,b));
        double cross = (b[0]-a[0])*(y-a[1]) - (b[1]-a[1])*(x-a[0]);
        clipPositive = clipPositive && cross >= 0; clipNegative = clipNegative && cross <= 0;
    }
    ambiguous = ambiguous && (clipPositive || clipNegative) && clip > grid;
    if (externalDistance) *externalDistance = external;
    if (log) std::cout << "BOUNDARY_EVIDENCE external_px=" << external << " any_triangle_px=" << any << " clip_px=" << clip
        << " ideal_inside=" << inside << " vk_subpixel_bits=" << vkBits << " gl_subpixel_bits=" << glBits
        << " rounding_ambiguous=" << ambiguous << '\n';
    return ambiguous;
}

struct ImageComparison { size_t raw = 0, partial = 0, hard = 0; };
// Purpose: model presentation's inverse image addressing independently of the camera.
// Invocation: every real GPU orientation case before comparison with the GLES image.
// Contract: Vulkan's horizontal mirror precedes its clockwise quarter turns. Read exact
// integer pixel centres, without resampling; all eight decoded images face the user alike.
// Verification: independent rectangular projection table plus all 432 image cases.
std::vector<uint8_t> presentedImage(const std::vector<uint8_t>& raw, unsigned orientation) {
    std::vector<uint8_t> result(raw.size());
    for (uint32_t y = 0; y < size; ++y) for (uint32_t x = 0; x < size; ++x) {
        uint32_t mx = orientation >= 4 ? size-1-x : x, sx = mx, sy = y;
        switch (orientation % 4) {
            case 1: sx = size-1-y; sy = mx; break;
            case 2: sx = size-1-mx; sy = size-1-y; break;
            case 3: sx = y; sy = size-1-mx; break;
        }
        std::memcpy(result.data()+(y*size+x)*4,raw.data()+(sy*size+sx)*4,4);
    }
    return result;
}
ImageComparison compareImages(const std::vector<uint8_t>& actual, const std::vector<uint8_t>& expected,
        const VulkanFlatGeometry& geometry, const VulkanFlatPush& push, uint32_t vkBits, GLint glBits) {
    require(actual.size() == size*size*4 && expected.size() == actual.size(), "image byte count");
    const uint8_t background[] = {249,245,237,255}, foreground[] = {39,111,192,255};
    ImageComparison out;
    for (size_t i = 0; i < actual.size(); i += 4) {
        bool aBack = !std::memcmp(actual.data()+i,background,4), aFore = !std::memcmp(actual.data()+i,foreground,4);
        bool bBack = !std::memcmp(expected.data()+i,background,4), bFore = !std::memcmp(expected.data()+i,foreground,4);
        if ((!aBack && !aFore) || (!bBack && !bFore)) { out.hard++; continue; }
        if (!std::memcmp(actual.data()+i,expected.data()+i,4)) continue;
        out.raw++;
        if (out.hard == 0 && !geometry.stroke && boundaryEvidence(geometry,push,(i/4)%size+0.5,(i/4)/size+0.5,vkBits,glBits,false)) out.partial++;
        else out.hard++;
    }
    return out;
}

// Purpose: real windowless Vulkan test target, allowing a CPU ICD only in this verifier.
// Invocation: verify_vulkan_flat fixture-directory. Contract: production pass/VMA/shaders,
// positive-size RGBA8 single-sample target, optionally with queried D24S8 for path-family
// checks. Optional recording callback reuses this target/readback, never a second test driver.
// One queue/command/fence, finite fence waits;
// all readbacks invalidate cache after a transfer-to-host dependency. Cleanup waits only
// in this isolated test process, then releases every child before its device/instance.
// Verification: complete colour image comparison with matching GLES, plus byte/guard copies.
struct Target {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    uint32_t subpixelBits = 0;
    uint64_t submittedSerial = 0, completedSerial = 0;
    std::unique_ptr<VulkanFlatPass> pass;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation imageAllocation = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImage stencil = VK_NULL_HANDLE;
    VmaAllocation stencilAllocation = VK_NULL_HANDLE;
    VkImageView stencilView = VK_NULL_HANDLE;
    bool withStencil = false;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VulkanMemory::Buffer pixels, vertexCopy, indexCopy;

    // Optional host-test capability setup; existing callers retain the original device contract.
    // The callback appends queried features/extensions and keeps their storage alive through creation.
    void initialize(const VulkanFlatGeometry& geometry, bool stencilTarget = false,
            const std::function<void(VkPhysicalDevice, VkDeviceCreateInfo&)>& configureDevice = {}) {
        withStencil = stencilTarget;
        check(volkInitialize(), "loader");
        VkApplicationInfo application{}; application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        application.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO; info.pApplicationInfo = &application;
        check(vkCreateInstance(&info, nullptr, &instance), "instance"); volkLoadInstanceOnly(instance);
        uint32_t count = 0; check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "device_count");
        std::vector<VkPhysicalDevice> devices(count);
        check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "devices");
        for (auto candidate : devices) {
            VkPhysicalDeviceProperties properties{}; vkGetPhysicalDeviceProperties(candidate, &properties);
            if (properties.apiVersion < VK_API_VERSION_1_1) continue;
            uint32_t n = 0; vkGetPhysicalDeviceQueueFamilyProperties(candidate, &n, nullptr);
            std::vector<VkQueueFamilyProperties> families(n); vkGetPhysicalDeviceQueueFamilyProperties(candidate, &n, families.data());
            for (uint32_t i = 0; i < n; ++i) if (families[i].queueCount && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                physical = candidate; family = i; subpixelBits = properties.limits.subPixelPrecisionBits;
                std::cout << "HOST_VULKAN device=" << properties.deviceName << " type=" << properties.deviceType << '\n'; break;
            }
            if (physical) break;
        }
        require(physical != VK_NULL_HANDLE, "no host Vulkan1.1 graphics device");
        float priority = 1;
        VkDeviceQueueCreateInfo queues{}; queues.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queues.queueFamilyIndex = family; queues.queueCount = 1; queues.pQueuePriorities = &priority;
        VkDeviceCreateInfo deviceInfo{}; deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        deviceInfo.queueCreateInfoCount = 1; deviceInfo.pQueueCreateInfos = &queues;
        if (configureDevice) configureDevice(physical, deviceInfo);
        check(vkCreateDevice(physical, &deviceInfo, nullptr, &device), "device");
        volkLoadDeviceTable(&api, device); api.vkGetDeviceQueue(device, family, 0, &queue);
        pass = std::make_unique<VulkanFlatPass>(geometry);
        check(pass->initialize(instance, physical, device), "flat_initialize");
        check(pass->ready(5'000'000'000), "flat_host_publication");
        VkImageCreateInfo imageInfo{}; imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D; imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imageInfo.extent = {size, size, 1}; imageInfo.mipLevels = imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT; imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VmaAllocationCreateInfo allocation{}; allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        check(vmaCreateImage(pass->memory().handle(), &imageInfo, &allocation, &image, &imageAllocation, nullptr), "target_image");
        VkImageViewCreateInfo viewInfo{}; viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = image; viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D; viewInfo.format = imageInfo.format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(api.vkCreateImageView(device, &viewInfo, nullptr, &view), "view");
        if (withStencil) {
            VkFormatProperties supported{}; vkGetPhysicalDeviceFormatProperties(physical,VK_FORMAT_D24_UNORM_S8_UINT,&supported);
            require(supported.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT,"host stencil format unavailable");
            auto depthInfo = imageInfo; depthInfo.format = VK_FORMAT_D24_UNORM_S8_UINT;
            depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            check(vmaCreateImage(pass->memory().handle(),&depthInfo,&allocation,&stencil,&stencilAllocation,nullptr),"stencil_image");
            auto depthView = viewInfo; depthView.image = stencil; depthView.format = depthInfo.format;
            depthView.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
            check(api.vkCreateImageView(device,&depthView,nullptr,&stencilView),"stencil_view");
        }
        VkAttachmentDescription attachment{}; attachment.format = imageInfo.format; attachment.samples = VK_SAMPLE_COUNT_1_BIT;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; attachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkAttachmentDescription attachments[2]{attachment,{}};
        attachments[1].format = VK_FORMAT_D24_UNORM_S8_UINT; attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[1].loadOp = attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachments[1].storeOp = attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachments[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        VkAttachmentReference colour{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkAttachmentReference depthStencil{1,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass{}; subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1; subpass.pColorAttachments = &colour;
        if (withStencil) subpass.pDepthStencilAttachment = &depthStencil;
        VkSubpassDependency dependencies[2]{};
        dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL; dependencies[0].dstSubpass = 0;
        dependencies[0].srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dependencies[1].srcSubpass = 0; dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependencies[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dependencies[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        if (withStencil) {
            dependencies[0].dstStageMask |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            dependencies[0].dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            dependencies[1].srcStageMask |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            dependencies[1].srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        }
        VkRenderPassCreateInfo renderInfo{}; renderInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        renderInfo.attachmentCount = withStencil ? 2 : 1; renderInfo.pAttachments = attachments;
        renderInfo.subpassCount = 1; renderInfo.pSubpasses = &subpass;
        renderInfo.dependencyCount = 2; renderInfo.pDependencies = dependencies;
        check(api.vkCreateRenderPass(device, &renderInfo, nullptr, &renderPass), "render_pass");
        check(pass->target(renderPass, VK_SAMPLE_COUNT_1_BIT), "pipeline");
        VkFramebufferCreateInfo frameInfo{}; frameInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        VkImageView views[]{view,stencilView};
        frameInfo.renderPass = renderPass; frameInfo.attachmentCount = withStencil ? 2 : 1; frameInfo.pAttachments = views;
        frameInfo.width = frameInfo.height = size; frameInfo.layers = 1;
        check(api.vkCreateFramebuffer(device, &frameInfo, nullptr, &framebuffer), "framebuffer");
        VkCommandPoolCreateInfo poolInfo{}; poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO; poolInfo.queueFamilyIndex = family;
        check(api.vkCreateCommandPool(device, &poolInfo, nullptr, &pool), "command_pool");
        VkCommandBufferAllocateInfo commands{}; commands.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        commands.commandPool = pool; commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; commands.commandBufferCount = 1;
        check(api.vkAllocateCommandBuffers(device, &commands, &command), "command_buffer");
        VkFenceCreateInfo fenceInfo{}; fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        check(api.vkCreateFence(device, &fenceInfo, nullptr, &fence), "fence");
        check(pass->memory().readback(size * size * 4, pixels), "pixel_readback");
        check(pass->memory().readback(pass->vertexBuffer().size, vertexCopy), "vertex_readback");
        if (pass->indexBuffer().buffer) check(pass->memory().readback(pass->indexBuffer().size, indexCopy), "index_readback");
    }
    std::vector<uint8_t> draw(const VulkanFlatPush& push, const std::function<void(VkCommandBuffer)>& record = {},
            const std::function<void(VkCommandBuffer)>& before = {}, const std::function<void(uint64_t)>& submitted = {}) {
        check(api.vkResetCommandPool(device, pool, 0), "reset_pool");
        check(api.vkResetFences(device, 1, &fence), "reset_fence");
        VkCommandBufferBeginInfo begin{}; begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(api.vkBeginCommandBuffer(command, &begin), "begin");
        if (before) before(command);
        VkClearValue clear{}; clear.color = {{249.f/255, 245.f/255, 237.f/255, 1}};
        VkClearValue clears[2]{clear,{}}; clears[1].depthStencil = {1,0};
        VkRenderPassBeginInfo render{}; render.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        render.renderPass = renderPass; render.framebuffer = framebuffer; render.renderArea.extent = {size, size};
        render.clearValueCount = withStencil ? 2 : 1; render.pClearValues = clears;
        api.vkCmdBeginRenderPass(command, &render, VK_SUBPASS_CONTENTS_INLINE);
        if (record) record(command); else pass->draw(command, size, size, push);
        api.vkCmdEndRenderPass(command);
        VkBufferImageCopy copy{}; copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; copy.imageExtent = {size, size, 1};
        api.vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pixels.buffer, 1, &copy);
        auto copyBuffer = [&](const VulkanMemory::Buffer& source, const VulkanMemory::Buffer& destination) {
            if (!source.buffer) return;
            VkBufferCopy range{0, 0, source.size}; api.vkCmdCopyBuffer(command, source.buffer, destination.buffer, 1, &range);
        };
        copyBuffer(pass->vertexBuffer(), vertexCopy); copyBuffer(pass->indexBuffer(), indexCopy);
        VkMemoryBarrier host{}; host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        api.vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
        check(api.vkEndCommandBuffer(command), "end");
        VkSubmitInfo submit{}; submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO; submit.commandBufferCount = 1; submit.pCommandBuffers = &command;
        check(api.vkQueueSubmit(queue, 1, &submit, fence), "submit");
        ++submittedSerial; if (submitted) submitted(submittedSerial);
        check(api.vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000), "completion");
        completedSerial = submittedSerial;
        check(pass->memory().invalidate(pixels), "invalidate_pixels");
        check(pass->memory().invalidate(vertexCopy), "invalidate_vertices");
        if (indexCopy.buffer) check(pass->memory().invalidate(indexCopy), "invalidate_indices");
        const auto* data = static_cast<const uint8_t*>(pixels.mapped);
        return {data, data + pixels.size};
    }
    void bytes(const std::vector<uint8_t>& expected, const VulkanMemory::Buffer& copy) {
        const auto* data = static_cast<const uint8_t*>(copy.mapped);
        require(copy.size == expected.size() + 32, "guarded range size");
        require(std::memcmp(data + 16, expected.data(), expected.size()) == 0, "GPU buffer bytes changed");
        for (size_t i = 0; i < 16; ++i) require(data[i] == 0xa5 && data[16 + expected.size() + i] == 0xa5, "GPU boundary guard changed");
    }
    ~Target() {
        if (device) {
            api.vkDeviceWaitIdle(device);
            if (fence) api.vkDestroyFence(device, fence, nullptr);
            if (pool) api.vkDestroyCommandPool(device, pool, nullptr);
            if (framebuffer) api.vkDestroyFramebuffer(device, framebuffer, nullptr);
            if (view) api.vkDestroyImageView(device, view, nullptr);
            if (stencilView) api.vkDestroyImageView(device,stencilView,nullptr);
            if (pass) {
                if (stencil) vmaDestroyImage(pass->memory().handle(),stencil,stencilAllocation);
                if (image) vmaDestroyImage(pass->memory().handle(), image, imageAllocation);
                pass->memory().destroy(indexCopy); pass->memory().destroy(vertexCopy); pass->memory().destroy(pixels);
                pass->releaseTarget();
            }
            if (renderPass) api.vkDestroyRenderPass(device, renderPass, nullptr);
            if (pass) pass->shutdown();
            api.vkDestroyDevice(device, nullptr);
        }
        if (instance) vkDestroyInstance(instance, nullptr);
    }
};

// Purpose: compare the production GLES path at the same sample count and framebuffer
// colour format. Invocation: host verifier only. Contract: retains the existing host EGL
// chooser unchanged; explicit RGBA8/depth24-stencil8 single-sample FBO is the draw/readback
// target. This does not reinterpret the known default-MSAA readback baseline failure.
struct GlesTarget {
    iosmaps::test::Context context{size, size};
    GLuint framebuffer = 0, colour = 0, depth = 0;
    std::unique_ptr<TileGpuRenderer> renderer;
    uint64_t id = 0;
    GLint subpixelBits = 0;
    explicit GlesTarget(const VulkanFlatGeometry& geometry) {
        glGetIntegerv(GL_SUBPIXEL_BITS, &subpixelBits);
        glGenFramebuffers(1, &framebuffer); glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glGenRenderbuffers(1, &colour); glBindRenderbuffer(GL_RENDERBUFFER, colour);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, size, size);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, colour);
        glGenRenderbuffers(1, &depth); glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, size, size);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
        require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "GLES comparison framebuffer incomplete");
        renderer = std::make_unique<TileGpuRenderer>();
        id = renderer->add(geometry.vertices, geometry.indices, geometry.wide, geometry.stroke);
    }
    std::vector<uint8_t> draw(float pitch, float bearing, float tx, const float* clip, float radius,
            const std::function<void(TileGpuRenderer&,uint64_t)>& record = {}) {
        renderer->setPitch(pitch); renderer->setBearing(bearing); renderer->begin(size, size);
        auto camera = build_map_camera(size, size, pitch, bearing);
        require(std::memcmp(renderer->cameraPx(), camera.pixels.data(), 64) == 0, "shared camera differs from unchanged GLES");
        const float stripe[4]{};
        if (record) record(*renderer,id); else renderer->draw(id, tx, size, size, clip, radius, 0xff276fc0, stripe, true);
        std::vector<uint8_t> raw(size * size * 4), flipped(raw.size());
        glReadPixels(0, 0, size, size, GL_RGBA, GL_UNSIGNED_BYTE, raw.data());
        require(glGetError() == GL_NO_ERROR, "GLES explicit-FBO readback failed");
        for (uint32_t y = 0; y < size; ++y) std::memcpy(flipped.data() + y * size * 4, raw.data() + (size - y - 1) * size * 4, size * 4);
        return flipped;
    }
    ~GlesTarget() {
        if (renderer) renderer->release(true);
        renderer.reset(); glDeleteRenderbuffers(1, &depth); glDeleteRenderbuffers(1, &colour); glDeleteFramebuffers(1, &framebuffer);
    }
};
}

// Purpose: cover the entire real-data camera/index matrix before reporting failure.
// Invocation: host verifier with captured fixture directory. Contract: every nonblank and
// definite-pixel assertion remains required; partial coverage needs a source/grid proof.
// Mismatch coordinates/colours and raw images stay beside fixtures, directly box-readable.
// Verification: any failing case still returns nonzero after all byte/guard/reuse checks.
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        int cases = 0, failedCases = 0, negativeControls = 0; size_t partialSamples = 0;
        for (const std::string& name : {"fill", "stroke"}) for (bool wide : {false, true}) {
            if (name == "fill" && wide) continue;
            std::string prefix = std::string(argv[1]) + "/" + name;
            VulkanFlatGeometry geometry{read(prefix + ".vertices"), read(prefix + (wide ? ".indices32" : ".indices16")), wide, name == "stroke"};
            geometry.validate(); Target target; target.initialize(geometry); GlesTarget gles(geometry);
            std::string resident = target.pass->record();
            std::cout << resident << '\n';
            for (const auto& angle : {std::array<float, 2>{0, 0}, std::array<float, 2>{0.6f, 0.45f}, std::array<float, 2>{0.9f, -1.2f}}) {
                for (const auto& clipping : {std::array<float,4>{0,0,1,1},std::array<float,4>{0.25f,0.25f,0.75f,0.75f},std::array<float,4>{0.8f,0,0.95f,1}}) for (unsigned orientation = 0; orientation < 8; ++orientation) for (float tx : {0.f, 16.f}) {
                    const float* clip = clipping.data(); float radius = geometry.stroke ? 1.5f / size : 0;
                    auto push = make_flat_push(size, size, angle[0], angle[1], tx, size, size, clip, radius, 0xff276fc0);
                    auto oriented = orient_flat_push(push,static_cast<VkSurfaceTransformFlagBitsKHR>(1u << orientation));
                    auto raw = target.draw(oriented); auto actual = presentedImage(raw,orientation);
                    auto expected = gles.draw(angle[0], angle[1], tx, clip, radius);
                    auto comparison = compareImages(actual,expected,geometry,push,target.subpixelBits,gles.subpixelBits);
                    partialSamples += comparison.partial;
                    size_t visible = 0;
                    for (size_t i = 0; i < actual.size(); i += 4) {
                        if (actual[i] != 249 || actual[i+1] != 245 || actual[i+2] != 237) visible++;
                    }
                    std::cout << "FLAT_PIXELS kind=" << name << " index=" << (wide ? 32 : 16) << " pitch=" << angle[0]
                        << " bearing=" << angle[1] << " tx=" << tx << " orientation=" << orientation << " clip=" << clipping[0] << " visible=" << visible
                        << " raw_differences=" << comparison.raw << " partial=" << comparison.partial << " hard=" << comparison.hard << '\n';
                    if ((clipping[0] == 0 && visible == 0) || comparison.hard != 0) failedCases++;
                    if (comparison.raw != 0 || comparison.hard != 0) {
                        for (size_t i = 0, shown = 0; i < actual.size() && shown < 8; i += 4) {
                            if (!std::memcmp(actual.data() + i, expected.data() + i, 4)) continue;
                            std::cout << "PIXEL_DIFFERENCE x=" << ((i / 4) % size) << " y=" << ((i / 4) / size);
                            for (int c = 0; c < 4; ++c) std::cout << " vk" << c << '=' << unsigned(actual[i+c]) << " gl" << c << '=' << unsigned(expected[i+c]);
                            std::cout << '\n'; shown++;
                            boundaryEvidence(geometry, push, (i / 4) % size + 0.5, (i / 4) / size + 0.5, target.subpixelBits, gles.subpixelBits);
                        }
                        std::string caseName = prefix + "-" + (wide ? "32" : "16") + "-" + std::to_string(cases);
                        for (const auto& artifact : {std::make_pair("-vk.rgba", &actual), std::make_pair("-gles.rgba", &expected)}) {
                            std::ofstream output(caseName + artifact.first, std::ios::binary);
                            output.write(reinterpret_cast<const char*>(artifact.second->data()), artifact.second->size());
                            require(bool(output), "comparison evidence write failed");
                        }
                    }
                    target.bytes(geometry.vertices, target.vertexCopy);
                    if (!geometry.indices.empty()) target.bytes(geometry.indices, target.indexCopy);
                    require(resident == target.pass->record(), "camera-only draw changed allocations/uploads");
                    require(target.pass->memory().committed() <= VulkanMemory::ceiling, "physical memory ceiling exceeded");
                    require(target.draw(oriented) == raw, "Vulkan repeated frame changed pixels");
                    require(gles.draw(angle[0],angle[1],tx,clip,radius) == expected, "GLES repeated frame changed pixels");
                    require(gles.renderer->uploadedBytes == 0, "resident GLES frame reuploaded geometry");
                    if (!geometry.stroke && clipping[0] == 0) {
                        bool controlled = false;
                        for (uint32_t y = 16; y < size && !controlled; y += 16) for (uint32_t x = 16; x < size && !controlled; x += 16) {
                            size_t at = (y*size+x)*4;
                            if (expected[at] != 39 || actual[at] != 39) continue;
                            double external = 0;
                            boundaryEvidence(geometry,push,x+0.5,y+0.5,target.subpixelBits,gles.subpixelBits,false,&external);
                            if (external <= 1) continue;
                            auto damaged = actual;
                            const uint8_t background[] = {249,245,237,255}; std::memcpy(damaged.data()+at,background,4);
                            require(compareImages(damaged,expected,geometry,push,target.subpixelBits,gles.subpixelBits).hard > 0,
                                "missing-interior negative control accepted");
                            controlled = true; negativeControls++;
                        }
                        require(controlled, "no real interior for negative control");
                    }
                    cases++;
                }
            }
        }
        require(failedCases == 0, "Vulkan/GLES definite pixel differs; complete matrix evidence retained");
        std::cout << "VULKAN_FLAT_PASS cases=" << cases << " camera=exact interior=exact partial_samples=" << partialSamples
            << " negative_controls=" << negativeControls << " repeat=exact guards=PASS index16_32=PASS resident_uploads=0\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
