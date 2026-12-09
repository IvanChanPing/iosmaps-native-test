#include "vulkan_satellite.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace iosmaps {
namespace {
const uint32_t satVertex[] =
#include "sat.vert.inc"
;
const uint32_t satFragment[] =
#include "sat.frag.inc"
;
// Push block of sat_push.glsl: camera mat4, tile vec4, uv vec4 (96 bytes, vertex stage).
struct SatPush { float camera[16], tile[4], uv[4]; };
static_assert(sizeof(SatPush) == 96, "sat push ABI");
constexpr uint32_t kMaxTextures = 1024;   // descriptor sets; the Java GPU budget (TESTAPP_SAT_GPU_MB) evicts long before
uint32_t levels_for(uint32_t w, uint32_t h) {
    uint32_t n = 1;
    for (uint32_t s = std::max(w, h); s > 1; s >>= 1) ++n;
    return n;
}
void barrier(const VolkDeviceTable& api, VkCommandBuffer command, VkImage image, uint32_t level, uint32_t count,
        VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags srcStage,
        VkPipelineStageFlags dstStage) {
    VkImageMemoryBarrier b{}; b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = from; b.newLayout = to; b.srcAccessMask = src; b.dstAccessMask = dst;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, count, 0, 1};
    api.vkCmdPipelineBarrier(command, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}
}

// Format features the GLES path relies on: sampling with linear filtering, blit source/destination for the mip chain,
// and transfer destination for the level-0 copy (Vulkan 1.1 reports TRANSFER_* bits; core 1.0 implied them).
bool VulkanSatellitePass::supports(VkPhysicalDevice physical, VkFormat format) {
    VkFormatProperties properties{}; vkGetPhysicalDeviceFormatProperties(physical, format, &properties);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    return (properties.optimalTilingFeatures & need) == need;
}

VkResult VulkanSatellitePass::initialize(VkPhysicalDevice value, VkDevice logical, VulkanMemory& memory, bool allowPacked) {
    if (device || !value || !logical) return VK_ERROR_INITIALIZATION_FAILED;
    if (!supports(value, VK_FORMAT_R8G8B8A8_UNORM)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    packed = allowPacked && supports(value, VK_FORMAT_R5G5B5A1_UNORM_PACK16) ? VK_FORMAT_R5G5B5A1_UNORM_PACK16 : VK_FORMAT_UNDEFINED;
    physical = value; device = logical; storage = &memory; volkLoadDeviceTable(&api, device);
    VkSamplerCreateInfo sampling{}; sampling.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampling.magFilter = sampling.minFilter = VK_FILTER_LINEAR; sampling.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampling.addressModeU = sampling.addressModeV = sampling.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampling.minLod = 0; sampling.maxLod = VK_LOD_CLAMP_NONE;
    VkResult result = api.vkCreateSampler(device, &sampling, nullptr, &sampler);
    VkDescriptorSetLayoutBinding binding{}; binding.binding = 0; binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1; binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo set{}; set.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    set.bindingCount = 1; set.pBindings = &binding;
    if (result == VK_SUCCESS) result = api.vkCreateDescriptorSetLayout(device, &set, nullptr, &descriptors);
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxTextures};
    VkDescriptorPoolCreateInfo poolInfo{}; poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT; poolInfo.maxSets = kMaxTextures;
    poolInfo.poolSizeCount = 1; poolInfo.pPoolSizes = &size;
    if (result == VK_SUCCESS) result = api.vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool);
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(SatPush)};
    VkPipelineLayoutCreateInfo layoutInfo{}; layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1; layoutInfo.pSetLayouts = &descriptors;
    layoutInfo.pushConstantRangeCount = 1; layoutInfo.pPushConstantRanges = &range;
    if (result == VK_SUCCESS) result = api.vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout);
    if (result != VK_SUCCESS) shutdown();
    return result;
}

// Purpose: the opaque raster pipeline for the swapchain pass (GLES: blend/depth/stencil/scissor off, 4-vertex strip).
// Invocation: VulkanMapPass::target per swapchain render pass; replaces the previous target's pipeline.
VkResult VulkanSatellitePass::target(VkRenderPass renderPass) {
    if (!device || !renderPass) return VK_ERROR_INITIALIZATION_FAILED;
    releaseTarget();
    VkShaderModule modules[2]{};
    VkShaderModuleCreateInfo module{}; module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    module.codeSize = sizeof(satVertex); module.pCode = satVertex;
    VkResult result = api.vkCreateShaderModule(device, &module, nullptr, &modules[0]);
    module.codeSize = sizeof(satFragment); module.pCode = satFragment;
    if (result == VK_SUCCESS) result = api.vkCreateShaderModule(device, &module, nullptr, &modules[1]);
    VkPipelineShaderStageCreateInfo stages[2]{};
    for (int i = 0; i < 2; ++i) {
        stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[i].stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[i].module = modules[i]; stages[i].pName = "main";
    }
    VkPipelineVertexInputStateCreateInfo input{}; input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo assembly{}; assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo viewport{}; viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport.viewportCount = 1; viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{}; raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL; raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; raster.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo multisample{}; multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{}; depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    VkPipelineColorBlendAttachmentState attachment{}; attachment.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo blend{}; blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1; blend.pAttachments = &attachment;
    VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{}; dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = 2; dynamic.pDynamicStates = states;
    VkGraphicsPipelineCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.stageCount = 2; info.pStages = stages; info.pVertexInputState = &input; info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport; info.pRasterizationState = &raster; info.pMultisampleState = &multisample;
    info.pDepthStencilState = &depth; info.pColorBlendState = &blend; info.pDynamicState = &dynamic;
    info.layout = layout; info.renderPass = renderPass;
    if (result == VK_SUCCESS) result = api.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    for (auto shader : modules) if (shader) api.vkDestroyShaderModule(device, shader, nullptr);
    return result;
}
void VulkanSatellitePass::releaseTarget() {
    if (pipeline) api.vkDestroyPipeline(device, pipeline, nullptr);
    pipeline = VK_NULL_HANDLE;
}

uint64_t VulkanSatellitePass::upload(uint64_t id, uint32_t width, uint32_t height, const uint8_t* rgb5551, size_t rgbBytes,
        const uint8_t* rgba8, size_t rgbaBytes) {
    if (!device) throw std::runtime_error("sat_unavailable");
    if (!id || !width || !height || static_cast<uint64_t>(width) * height > 4ull * 1024 * 1024)
        throw std::invalid_argument("sat_upload_size");
    if (textures.count(id)) throw std::invalid_argument("sat_upload_duplicate_id");
    const bool usePacked = packed != VK_FORMAT_UNDEFINED && rgb5551 && rgbBytes == static_cast<size_t>(width) * height * 2;
    if (!usePacked && (!rgba8 || rgbaBytes != static_cast<size_t>(width) * height * 4)) throw std::invalid_argument("sat_upload_bytes");
    const uint8_t* pixels = usePacked ? rgb5551 : rgba8;
    const size_t bytes = usePacked ? rgbBytes : rgbaBytes;
    const uint32_t bpp = usePacked ? 2 : 4;
    Texture t; t.width = width; t.height = height; t.levels = levels_for(width, height);
    // Staging: one host-visible range of the shared allocator (same recipe as path geometry), read by the level-0 copy.
    std::vector<uint8_t> copy(pixels, pixels + bytes);
    VkResult result = storage->upload(copy, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, t.staging);
    if (result != VK_SUCCESS) { ++failedUploads; throw std::runtime_error("sat_staging result=" + std::to_string(result)); }
    VkImageCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D; info.format = usePacked ? packed : VK_FORMAT_R8G8B8A8_UNORM;
    info.extent = {width, height, 1}; info.mipLevels = t.levels; info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL; info.sharingMode = VK_SHARING_MODE_EXCLUSIVE; info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VmaAllocationCreateInfo allocation{}; allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    result = vmaCreateImage(storage->handle(), &info, &allocation, &t.image, &t.allocation, nullptr);
    const char* stage = "sat_image";
    if (result == VK_SUCCESS) {
        VkImageViewCreateInfo view{}; view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image = t.image; view.viewType = VK_IMAGE_VIEW_TYPE_2D; view.format = info.format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, t.levels, 0, 1};
        stage = "sat_view"; result = api.vkCreateImageView(device, &view, nullptr, &t.view);
    }
    if (result == VK_SUCCESS) {
        VkDescriptorSetAllocateInfo sets{}; sets.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        sets.descriptorPool = pool; sets.descriptorSetCount = 1; sets.pSetLayouts = &descriptors;
        stage = "sat_descriptor"; result = api.vkAllocateDescriptorSets(device, &sets, &t.set);
    }
    if (result != VK_SUCCESS) {
        ++failedUploads; destroy(t);   // nothing was recorded or submitted: free at once
        throw std::runtime_error(std::string(stage) + " result=" + std::to_string(result));
    }
    VkDescriptorImageInfo sampled{sampler, t.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{}; write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = t.set; write.dstBinding = 0; write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; write.pImageInfo = &sampled;
    api.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    for (uint32_t w = width, h = height, l = 0; l < t.levels; ++l, w = std::max(1u, w / 2), h = std::max(1u, h / 2))
        t.bytes += static_cast<uint64_t>(w) * h * bpp;   // SatelliteTiles.mipBytes accounting
    pending.reserve(pending.size() + 1);
    uint64_t out = t.bytes;
    textures.emplace(id, std::move(t)); pending.push_back(id);
    liveBytes += out; ++uploads;
    return out;
}

// Purpose: record every not-yet-recorded upload: UNDEFINED -> TRANSFER_DST (all levels), copy level 0, then per level
// i: level i-1 TRANSFER_DST -> TRANSFER_SRC and a linear blit (max(1, size/2)), finally every level -> SHADER_READ_ONLY
// (Vulkan-Tutorial generateMipmaps barrier sequence; the last level is still TRANSFER_DST there).
// Invocation: render owner, before the swapchain render pass of the submission that first draws them.
void VulkanSatellitePass::encodeUploads(VkCommandBuffer command) {
    // A recording never followed by submitted() belonged to an abandoned command buffer: its commands never ran, the image is
    // still undefined and its staging range still holds the pixels, so record it again.
    for (uint64_t id : recordedNow) {
        auto found = textures.find(id);
        if (found != textures.end()) { found->second.recorded = false; pending.push_back(id); }
    }
    recordedNow.clear();
    for (uint64_t id : pending) {
        auto found = textures.find(id);
        if (found == textures.end()) continue;
        Texture& t = found->second;
        barrier(api, command, t.image, 0, t.levels, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy region{}; region.bufferOffset = t.staging.offset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; region.imageExtent = {t.width, t.height, 1};
        api.vkCmdCopyBufferToImage(command, t.staging.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        int32_t w = static_cast<int32_t>(t.width), h = static_cast<int32_t>(t.height);
        for (uint32_t level = 1; level < t.levels; ++level) {
            barrier(api, command, t.image, level - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            int32_t nw = std::max(1, w / 2), nh = std::max(1, h / 2);
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1}; blit.srcOffsets[1] = {w, h, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1}; blit.dstOffsets[1] = {nw, nh, 1};
            api.vkCmdBlitImage(command, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               1, &blit, VK_FILTER_LINEAR);
            w = nw; h = nh;
        }
        if (t.levels > 1)
            barrier(api, command, t.image, 0, t.levels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        barrier(api, command, t.image, t.levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        t.recorded = true;
        recordedNow.push_back(id);
    }
    pending.clear();
}

// Purpose: GLES SatelliteTiles.draw's quads (the Java list is already stand-ins first, exact detail second).
// Contract: camera = build_map_camera(logical).pixels (TileGpuRenderer::cameraPx) with the surface pre-rotation applied
// through orient_flat_push; a texture not uploaded/recorded is skipped and counted (never sampled undefined).
void VulkanSatellitePass::draw(VkCommandBuffer command, uint32_t width, uint32_t height, uint32_t logicalWidth,
        uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform, float pitch, float bearing) {
    usedNow.clear();
    if (draws.empty() || !pipeline || !width || !height || !logicalWidth || !logicalHeight) return;
    VulkanFlatPush oriented{};
    auto camera = build_map_camera(static_cast<int>(logicalWidth), static_cast<int>(logicalHeight), pitch, bearing);
    std::memcpy(oriented.camera, camera.pixels.data(), sizeof(oriented.camera));
    oriented = orient_flat_push(oriented, transform);
    VkViewport viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    VkRect2D rect{{0, 0}, {width, height}};
    api.vkCmdSetViewport(command, 0, 1, &viewport); api.vkCmdSetScissor(command, 0, 1, &rect);
    api.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    SatPush push{};
    std::memcpy(push.camera, oriented.camera, sizeof(push.camera));
    for (const auto& d : draws) {
        auto found = textures.find(d.texture);
        if (found == textures.end() || !found->second.recorded) { ++missing; continue; }
        push.tile[0] = d.x; push.tile[1] = d.y; push.tile[2] = d.span; push.tile[3] = 0;
        push.uv[0] = d.u; push.uv[1] = d.v; push.uv[2] = d.du; push.uv[3] = d.dv;
        api.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &found->second.set, 0, nullptr);
        api.vkCmdPushConstants(command, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(push), &push);
        api.vkCmdDraw(command, 4, 1, 0, 0);
        usedNow.push_back(d.texture); ++drawn;
    }
}
void VulkanSatellitePass::submitted(uint64_t serial) {
    for (uint64_t id : recordedNow) { auto f = textures.find(id); if (f != textures.end()) f->second.stagingUse = serial; }
    for (uint64_t id : usedNow) { auto f = textures.find(id); if (f != textures.end()) f->second.lastUse = serial; }
    recordedNow.clear(); usedNow.clear();
}
// Purpose: GLES glDeleteTextures, fence-safe: a removed texture leaves the draw set now, its image/staging go after the
// last submission that read them completes (collect). A texture never recorded is freed at once.
void VulkanSatellitePass::remove(uint64_t id) {
    auto found = textures.find(id);
    if (found == textures.end()) return;
    Texture t = std::move(found->second);
    textures.erase(found);
    pending.erase(std::remove(pending.begin(), pending.end(), id), pending.end());
    recordedNow.erase(std::remove(recordedNow.begin(), recordedNow.end(), id), recordedNow.end());
    liveBytes -= std::min(liveBytes, t.bytes);
    if (!t.recorded) { destroy(t); return; }
    retired.push_back(std::move(t));
}
void VulkanSatellitePass::collect(uint64_t completedSerial) {
    for (auto& [id, t] : textures)
        if (t.staging.buffer && t.recorded && t.stagingUse && t.stagingUse <= completedSerial) storage->destroy(t.staging);
    for (size_t i = 0; i < retired.size();) {
        Texture& t = retired[i];
        if (std::max(t.lastUse, t.stagingUse) <= completedSerial) { destroy(t); retired[i] = std::move(retired.back()); retired.pop_back(); }
        else ++i;
    }
}
void VulkanSatellitePass::destroy(Texture& t) {
    if (t.set) api.vkFreeDescriptorSets(device, pool, 1, &t.set);
    if (t.view) api.vkDestroyImageView(device, t.view, nullptr);
    if (t.image) vmaDestroyImage(storage->handle(), t.image, t.allocation);
    if (t.staging.buffer) storage->destroy(t.staging);
    t = {};
}
void VulkanSatellitePass::shutdown() {
    if (!device) return;
    for (auto& [id, t] : textures) destroy(t);
    for (auto& t : retired) destroy(t);
    textures.clear(); retired.clear(); pending.clear(); recordedNow.clear(); usedNow.clear(); draws.clear();
    releaseTarget();
    if (layout) api.vkDestroyPipelineLayout(device, layout, nullptr);
    if (pool) api.vkDestroyDescriptorPool(device, pool, nullptr);
    if (descriptors) api.vkDestroyDescriptorSetLayout(device, descriptors, nullptr);
    if (sampler) api.vkDestroySampler(device, sampler, nullptr);
    layout = VK_NULL_HANDLE; pool = VK_NULL_HANDLE; descriptors = VK_NULL_HANDLE; sampler = VK_NULL_HANDLE;
    device = VK_NULL_HANDLE; storage = nullptr; liveBytes = 0;
}
std::string VulkanSatellitePass::stats() const {
    return "vk.sat textures=" + std::to_string(textures.size()) + " retired=" + std::to_string(retired.size()) +
        " uploads=" + std::to_string(uploads) + " failed=" + std::to_string(failedUploads) + " drawn=" + std::to_string(drawn) +
        " missing=" + std::to_string(missing) + " live_kb=" + std::to_string(liveBytes >> 10) +
        " format=" + std::string(packed != VK_FORMAT_UNDEFINED ? "rgb5551" : "rgba8");
}
}
