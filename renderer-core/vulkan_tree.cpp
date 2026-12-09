#include "vulkan_tree.hpp"
#include <cmath>
#include <cstring>
#include <stdexcept>

// "Vulkan trees" (Build 2 Step 7d, Claude 2026-12-10): see vulkan_tree.hpp. GLES reference = TileGpuRenderer::addTreeMesh,
// addTreeInstances, drawTrees, treeTexture, ensureTreeProgram (tile_gpu_renderer.hpp). Status: host-checked by
// verify_vulkan_tree only; no phone/emulator run yet.
namespace iosmaps {
namespace {
const uint32_t vertexShader[] =
#include "tree.vert.inc"
;
const uint32_t fragmentShader[] =
#include "tree.frag.inc"
;
constexpr uint64_t kWhite = 1;   // handle of the 1x1 white stand-in bound by untextured draws
}

VulkanTreePush make_tree_push(int width, int height, float pitch, float bearing, float tx, float ty, float unit, float lift,
        int heightMode, float ambient, float sun, VkSurfaceTransformFlagBitsKHR transform) {
    if (!std::isfinite(lift) || lift < 0 || heightMode < 0 || heightMode > 2 || !std::isfinite(ambient) || !std::isfinite(sun))
        throw std::invalid_argument("tree_push");
    const float clip[]{0,0,1,1};
    // GLES drawTrees: uTransform = (2 unit/w, 2 unit/h, 2 tx/w - 1, 1 - 2 ty/h), uMVP = mvpNdc, uDist = camera distance.
    auto flat = orient_flat_push(make_flat_push(width,height,pitch,bearing,tx,ty,unit,clip,0,0xffffffff), transform);
    auto camera = build_map_camera(width,height,pitch,bearing);
    VulkanTreePush out{};
    std::memcpy(out.camera, flat.camera, sizeof(out.camera));
    std::memcpy(out.transform, flat.transform, sizeof(out.transform));
    out.draw[0] = lift; out.draw[1] = camera.distance; out.draw[3] = static_cast<float>(heightMode);
    out.light[0] = ambient; out.light[1] = sun;
    return out;
}

// Purpose: device-wide sampler, descriptor layout/pool, pipeline layout and the white stand-in texture.
// Invocation: once per logical device before target(). Contract: capability rejection precedes resources; ASTC is used only
// when the caller enabled textureCompressionASTC_LDR AND ASTC 8x8 UNORM is sampleable/linear/transfer-dst here (Vulkan
// features.adoc: the feature guarantees those optimal-tiling features). Partial failure destroys everything created.
VkResult VulkanTreePass::initialize(VkPhysicalDevice value, VkDevice logical, VulkanMemory& memory, bool astc, bool clipControl) {
    if (device || !value || !logical || !memory.handle()) return VK_ERROR_INITIALIZATION_FAILED;
    for (VkFormat format : {VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32_SFLOAT}) {
        VkFormatProperties properties{}; vkGetPhysicalDeviceFormatProperties(value, format, &properties);
        if (!(properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    const auto needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                        VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    VkFormatProperties rgba{}; vkGetPhysicalDeviceFormatProperties(value, VK_FORMAT_R8G8B8A8_UNORM, &rgba);
    if ((rgba.optimalTilingFeatures & needed) != needed) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkFormatProperties astcFormat{}; vkGetPhysicalDeviceFormatProperties(value, VK_FORMAT_ASTC_8x8_UNORM_BLOCK, &astcFormat);
    VkPhysicalDeviceProperties limits{}; vkGetPhysicalDeviceProperties(value, &limits);
    if (limits.limits.maxPushConstantsSize < sizeof(VulkanTreePush)) return VK_ERROR_FEATURE_NOT_PRESENT;
    physical = value; device = logical; storage = &memory; volkLoadDeviceTable(&api, device);
    astcEnabled = astc && (astcFormat.optimalTilingFeatures & needed) == needed;
    depthClipControlEnabled = clipControl;
    VkSamplerCreateInfo sample{}; sample.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sample.magFilter = sample.minFilter = VK_FILTER_LINEAR; sample.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;   // GLES: LINEAR, one level
    sample.addressModeU = sample.addressModeV = sample.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sample.maxAnisotropy = 1;
    VkResult result = api.vkCreateSampler(device, &sample, nullptr, &sampler);
    VkDescriptorSetLayoutBinding binding{0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr};
    VkDescriptorSetLayoutCreateInfo descriptor{}; descriptor.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    descriptor.bindingCount = 1; descriptor.pBindings = &binding;
    if (result == VK_SUCCESS) result = api.vkCreateDescriptorSetLayout(device, &descriptor, nullptr, &descriptors);
    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 512};
    VkDescriptorPoolCreateInfo poolInfo{}; poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT; poolInfo.maxSets = 512;
    poolInfo.poolSizeCount = 1; poolInfo.pPoolSizes = &size;
    if (result == VK_SUCCESS) result = api.vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool);
    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(VulkanTreePush)};
    VkPipelineLayoutCreateInfo pipelineLayout{}; pipelineLayout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayout.setLayoutCount = 1; pipelineLayout.pSetLayouts = &descriptors;
    pipelineLayout.pushConstantRangeCount = 1; pipelineLayout.pPushConstantRanges = &range;
    if (result == VK_SUCCESS) result = api.vkCreatePipelineLayout(device, &pipelineLayout, nullptr, &layout);
    if (result == VK_SUCCESS) {
        const uint8_t white[4]{255,255,255,255};
        Atlas stand{}; stand.width = stand.height = 1; stand.refs = 1;
        // Contract: registration is part of creation; until emplace succeeds the local owns every GPU handle.
        // Verification: allocation-failure sweep checks VMA allocation counts return to the pre-initialize value.
        try {
            result = createAtlas(stand, VK_FORMAT_R8G8B8A8_UNORM, white, sizeof(white));
            if (result == VK_SUCCESS) atlases.emplace(kWhite, stand);
        }
        catch (const std::bad_alloc&) { result = VK_ERROR_OUT_OF_HOST_MEMORY; }
        if (result != VK_SUCCESS) destroyAtlas(stand);
    }
    if (result != VK_SUCCESS) shutdown(UINT64_MAX, true);
    return result;
}

// Purpose: one sampled image + view + descriptor set + its staging bytes (uploaded by encodeUploads).
// Contract: everything created here is destroyed by destroyAtlas, also on partial failure.
// Verification: real RGBA allocation/teardown and over-limit extent rejection; ASTC rendering needs an ASTC-capable device.
VkResult VulkanTreePass::createAtlas(Atlas& atlas, VkFormat format, const uint8_t* bytes, size_t size) {
    // Contract: reject unsupported image extents before allocating staging or issuing vkCreateImage.
    // Invocation: white fallback and ASTC atlas creation; use the actual format/usage limits, not a guessed device ceiling.
    VkImageFormatProperties supported{};
    VkResult supportedResult = vkGetPhysicalDeviceImageFormatProperties(physical, format, VK_IMAGE_TYPE_2D,
        VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &supported);
    if (supportedResult != VK_SUCCESS) return supportedResult;
    if (!atlas.width || !atlas.height || atlas.width > supported.maxExtent.width || atlas.height > supported.maxExtent.height)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkResult result = storage->upload(std::vector<uint8_t>(bytes, bytes + size), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, atlas.staging);
    VkImageCreateInfo image{}; image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image.imageType = VK_IMAGE_TYPE_2D; image.format = format; image.extent = {atlas.width, atlas.height, 1};
    image.mipLevels = 1; image.arrayLayers = 1; image.samples = VK_SAMPLE_COUNT_1_BIT; image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT; image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo allocation{}; allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (result == VK_SUCCESS) result = vmaCreateImage(storage->handle(), &image, &allocation, &atlas.image, &atlas.allocation, nullptr);
    VkImageViewCreateInfo view{}; view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view.image = atlas.image; view.viewType = VK_IMAGE_VIEW_TYPE_2D; view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    if (result == VK_SUCCESS) result = api.vkCreateImageView(device, &view, nullptr, &atlas.view);
    VkDescriptorSetAllocateInfo alloc{}; alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    alloc.descriptorPool = pool; alloc.descriptorSetCount = 1; alloc.pSetLayouts = &descriptors;
    if (result == VK_SUCCESS) result = api.vkAllocateDescriptorSets(device, &alloc, &atlas.set);
    if (result == VK_SUCCESS) {
        VkDescriptorImageInfo sampled{sampler, atlas.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet write{}; write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; write.dstSet = atlas.set;
        write.descriptorCount = 1; write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; write.pImageInfo = &sampled;
        api.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }
    return result;
}
void VulkanTreePass::destroyAtlas(Atlas& atlas) {
    if (atlas.set) api.vkFreeDescriptorSets(device, pool, 1, &atlas.set);
    if (atlas.view) api.vkDestroyImageView(device, atlas.view, nullptr);
    if (atlas.image) vmaDestroyImage(storage->handle(), atlas.image, atlas.allocation);
    storage->destroy(atlas.staging);
    atlas = {};
}

// Purpose: GLES treeTexture — validate the TreeAssets .astc atlas (magic 13 AB A1 5C, 8x8x1 blocks, exact payload size) and
// share it by content (FNV-1a 64 over the whole file). 0 = draw untextured (no ASTC, invalid bytes, or a Vulkan failure).
uint64_t VulkanTreePass::texture(const std::vector<uint8_t>& astc) {
    if (!device || !astcEnabled || astc.size() < 16) return 0;
    uint64_t key = 1469598103934665603ull;
    for (auto b : astc) key = (key ^ b) * 1099511628211ull;
    if (auto found = byKey.find(key); found != byKey.end()) { ++atlases.at(found->second).refs; return found->second; }
    const auto* h = astc.data();
    const auto le24 = [h](int o) { return uint32_t(h[o]) | (uint32_t(h[o + 1]) << 8) | (uint32_t(h[o + 2]) << 16); };
    const uint32_t w = le24(7), ht = le24(10);
    const bool valid = h[0] == 0x13 && h[1] == 0xAB && h[2] == 0xA1 && h[3] == 0x5C && h[4] == 8 && h[5] == 8 && h[6] == 1
        && w > 0 && ht > 0 && astc.size() == 16 + size_t((w + 7) / 8) * size_t((ht + 7) / 8) * 16;
    if (!valid) return 0;
    Atlas atlas{}; atlas.width = w; atlas.height = ht; atlas.refs = 1; atlas.key = key;
    const uint64_t handle = nextHandle + 1;
    // Contract: both registry insertions commit together. Until then this local owns the image/staging;
    // a failed second insertion removes the first entry before destroying those handles exactly once.
    // Verification: injected failures at each registry allocation with a test-only RGBA image-format adapter (host lacks
    // ASTC); no image copy/sampling is submitted by that ownership test. The texture() bad_alloc contract is preserved.
    try {
        if (createAtlas(atlas, VK_FORMAT_ASTC_8x8_UNORM_BLOCK, astc.data() + 16, astc.size() - 16) != VK_SUCCESS) {
            destroyAtlas(atlas); return 0;   // GLES: glCompressedTexImage2D error -> untextured
        }
        atlases.emplace(handle, atlas);
        try { byKey.emplace(key, handle); }
        catch (...) { atlases.erase(handle); throw; }
    } catch (...) {
        destroyAtlas(atlas);
        throw;
    }
    nextHandle = handle;
    return handle;
}
void VulkanTreePass::releaseTexture(uint64_t handle) {
    if (handle == kWhite) return;
    auto found = atlases.find(handle);
    if (found != atlases.end() && found->second.refs) --found->second.refs;   // freed by collect after its last reader
}

// Purpose: record every new atlas copy (staging -> image) outside the render pass, transfer -> fragment-read dependency.
void VulkanTreePass::encodeUploads(VkCommandBuffer command) {
    if (!device || !command) throw std::logic_error("tree_upload_owner");
    for (auto& entry : atlases) {
        auto& atlas = entry.second;
        if (atlas.uploadSerial || atlas.recorded) continue;
        VkImageMemoryBarrier barrier{}; barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = atlas.image; barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        api.vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
        VkBufferImageCopy copy{}; copy.bufferOffset = atlas.staging.offset;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}; copy.imageExtent = {atlas.width, atlas.height, 1};
        api.vkCmdCopyBufferToImage(command, atlas.staging.buffer, atlas.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        api.vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
        atlas.recorded = true;
    }
}

// Purpose: the GLES tree program state: no cull, LESS depth test+write, stencil 0x80 replace (the building pass state the
// GLES trees share), opaque, per-vertex mesh binding 0 + per-instance binding 1 in the unchanged 28-byte layouts.
VkResult VulkanTreePass::target(uint32_t slot, VkRenderPass pass, VkSampleCountFlagBits samples, VkFormat depthStencil,
        uint64_t completed) {
    if (!device || !pass || slot >= slots) return VK_ERROR_INITIALIZATION_FAILED;
    if (depthStencil != VK_FORMAT_D24_UNORM_S8_UINT && depthStencil != VK_FORMAT_D32_SFLOAT_S8_UINT)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkImageFormatProperties supported{};
    VkResult result = vkGetPhysicalDeviceImageFormatProperties(physical, depthStencil, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 0, &supported);
    if (result != VK_SUCCESS) return result;
    if (!(supported.sampleCounts & samples)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (completed < lastUse) return VK_NOT_READY;   // this slot's old pipeline may still be read by an unobserved submit
    if (pipelines[slot]) { api.vkDestroyPipeline(device, pipelines[slot], nullptr); pipelines[slot] = VK_NULL_HANDLE; }
    VkShaderModule modules[2]{};
    VkShaderModuleCreateInfo module{}; module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    module.codeSize = sizeof(vertexShader); module.pCode = vertexShader;
    result = api.vkCreateShaderModule(device, &module, nullptr, &modules[0]);
    if (result == VK_SUCCESS) { module.codeSize = sizeof(fragmentShader); module.pCode = fragmentShader;
        result = api.vkCreateShaderModule(device, &module, nullptr, &modules[1]); }
    if (result == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stages[2]{};
        for (int i = 0; i < 2; ++i) {
            stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; stages[i].pName = "main";
            stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; stages[i].module = modules[i];
        }
        VkVertexInputBindingDescription bindings[]{{0, meshStride, VK_VERTEX_INPUT_RATE_VERTEX},
                                                   {1, instanceStride, VK_VERTEX_INPUT_RATE_INSTANCE}};
        VkVertexInputAttributeDescription attributes[]{
            {0,0,VK_FORMAT_R32G32B32_SFLOAT,0},{1,0,VK_FORMAT_R8G8B8A8_SNORM,12},{2,0,VK_FORMAT_R8G8B8A8_UNORM,16},
            {5,0,VK_FORMAT_R32G32_SFLOAT,20},{3,1,VK_FORMAT_R32G32_SFLOAT,0},{4,1,VK_FORMAT_R32G32B32A32_SFLOAT,8},
            {6,1,VK_FORMAT_R32_SFLOAT,24}};
        VkPipelineVertexInputStateCreateInfo input{}; input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        input.vertexBindingDescriptionCount = 2; input.pVertexBindingDescriptions = bindings;
        input.vertexAttributeDescriptionCount = 7; input.pVertexAttributeDescriptions = attributes;
        VkPipelineInputAssemblyStateCreateInfo assembly{}; assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport{}; viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewport.viewportCount = viewport.scissorCount = 1;
        VkPipelineViewportDepthClipControlCreateInfoEXT clipControl{};
        clipControl.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT;
        clipControl.negativeOneToOne = VK_TRUE;
        if (depthClipControlEnabled) viewport.pNext = &clipControl;
        VkPipelineRasterizationStateCreateInfo raster{}; raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.polygonMode = VK_POLYGON_MODE_FILL; raster.cullMode = VK_CULL_MODE_NONE;
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; raster.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo msaa{}; msaa.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        msaa.rasterizationSamples = samples;
        VkPipelineDepthStencilStateCreateInfo depth{}; depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        depth.depthTestEnable = depth.depthWriteEnable = depth.stencilTestEnable = VK_TRUE;
        depth.depthCompareOp = VK_COMPARE_OP_LESS;
        depth.front.failOp = depth.front.depthFailOp = VK_STENCIL_OP_KEEP; depth.front.passOp = VK_STENCIL_OP_REPLACE;
        depth.front.compareOp = VK_COMPARE_OP_ALWAYS; depth.front.compareMask = depth.front.writeMask = depth.front.reference = 0x80;
        depth.back = depth.front;
        VkPipelineColorBlendAttachmentState attachment{}; attachment.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo blend{}; blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        blend.attachmentCount = 1; blend.pAttachments = &attachment;
        VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dynamic{}; dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dynamic.dynamicStateCount = 2; dynamic.pDynamicStates = states;
        VkGraphicsPipelineCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        info.stageCount = 2; info.pStages = stages; info.pVertexInputState = &input; info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport; info.pRasterizationState = &raster; info.pMultisampleState = &msaa;
        info.pDepthStencilState = &depth; info.pColorBlendState = &blend; info.pDynamicState = &dynamic;
        info.layout = layout; info.renderPass = pass;
        result = api.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipelines[slot]);
    }
    for (auto shader : modules) if (shader) api.vkDestroyShaderModule(device, shader, nullptr);
    if (result != VK_SUCCESS) pipelines[slot] = VK_NULL_HANDLE;   // a failed create writes VK_NULL_HANDLE (pipelines.adoc)
    return result;
}

// Purpose: GLES drawTrees — one instanced draw of a published mesh over a published instance list.
// Contract: inside the compatible render pass after encodeUploads; textured only when the atlas exists and the mesh asked
// (push.draw[2] is set here); bytes must hold whole 28-byte records. No allocation.
void VulkanTreePass::draw(VkCommandBuffer command, uint32_t slot, uint32_t width, uint32_t height, const VulkanTreeBinding& mesh,
        const VulkanTreeBinding& instances, uint64_t textureHandle, VulkanTreePush push) {
    if (!device || !targeted(slot) || !width || !height || !mesh.buffer || !instances.buffer || mesh.offset % 4 || instances.offset % 4)
        throw std::logic_error("tree_draw_not_ready");
    if (!mesh.bytes || mesh.bytes % (meshStride * 3) || !instances.bytes || instances.bytes % instanceStride)
        throw std::invalid_argument("tree_draw_bytes");
    auto atlas = atlases.find(textureHandle ? textureHandle : kWhite);
    if (atlas == atlases.end()) atlas = atlases.find(kWhite);
    if (atlas == atlases.end() || (!atlas->second.uploadSerial && !atlas->second.recorded)) throw std::logic_error("tree_texture_not_uploaded");
    push.draw[2] = atlas->first != kWhite ? 1.f : 0.f;
    push.light[2] = depthClipControlEnabled ? 1.f : 0.f;
    VkViewport viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
    VkRect2D scissor{{0,0},{width,height}};
    api.vkCmdSetViewport(command, 0, 1, &viewport); api.vkCmdSetScissor(command, 0, 1, &scissor);
    api.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[slot]);
    api.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &atlas->second.set, 0, nullptr);
    VkBuffer buffers[]{mesh.buffer, instances.buffer};
    VkDeviceSize offsets[]{mesh.offset, instances.offset};
    api.vkCmdBindVertexBuffers(command, 0, 2, buffers, offsets);
    api.vkCmdPushConstants(command, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    api.vkCmdDraw(command, static_cast<uint32_t>(mesh.bytes / meshStride), static_cast<uint32_t>(instances.bytes / instanceStride), 0, 0);
    atlas->second.used = true;   // allocation-free; collect must retain this unsubmitted reader
}
// Purpose: bind atlas uploads/reads and the pipeline to an actual successful submission.
// Invocation: render owner after successful queue submission; discardRecording handles the abandoned alternative.
// Contract: per-atlas bits require no allocation while recording; serials replace pins only after actual submission.
// Verification: real draw with allocation failure armed after vkCmdDraw; pending-reader collection/discard regression.
void VulkanTreePass::submitted(uint64_t serial) {
    if (!serial || serial <= lastUse) throw std::logic_error("tree_submit_serial");
    for (auto& entry : atlases) {
        auto& atlas = entry.second;
        if (atlas.recorded) { atlas.uploadSerial = serial; atlas.recorded = false; }
        if (atlas.used) { atlas.lastUse = serial; atlas.used = false; }
    }
    lastUse = serial;
}
void VulkanTreePass::discardRecording() {
    for (auto& entry : atlases) {
        entry.second.recorded = false;   // re-record their copies in the next frame
        entry.second.used = false;       // abandoned reads no longer pin textures
    }
}
// Purpose: free upload staging after its consuming fence, and released atlases after their last reader's fence.
// Contract: both recorded uploads and unsubmitted reads pin the atlas even if the caller released its last reference.
void VulkanTreePass::collect(uint64_t completed) {
    for (auto it = atlases.begin(); it != atlases.end();) {
        auto& atlas = it->second;
        if (atlas.uploadSerial && atlas.uploadSerial <= completed && atlas.staging.buffer) storage->destroy(atlas.staging);
        if (it->first != kWhite && !atlas.refs && !atlas.recorded && !atlas.used && atlas.lastUse <= completed &&
                (!atlas.uploadSerial || atlas.uploadSerial <= completed)) {
            byKey.erase(atlas.key); destroyAtlas(atlas); it = atlases.erase(it);
        } else ++it;
    }
}
bool VulkanTreePass::releaseTarget(uint64_t completed, bool deviceLost) {
    if (!deviceLost && completed < lastUse) return false;
    for (auto& pipeline : pipelines) {
        if (pipeline) api.vkDestroyPipeline(device, pipeline, nullptr);
        pipeline = VK_NULL_HANDLE;
    }
    return true;
}
bool VulkanTreePass::shutdown(uint64_t completed, bool deviceLost) {
    if (!device) return true;
    if (!releaseTarget(completed, deviceLost)) return false;
    for (auto& entry : atlases) destroyAtlas(entry.second);
    atlases.clear(); byKey.clear();
    if (layout) api.vkDestroyPipelineLayout(device, layout, nullptr);
    if (pool) api.vkDestroyDescriptorPool(device, pool, nullptr);
    if (descriptors) api.vkDestroyDescriptorSetLayout(device, descriptors, nullptr);
    if (sampler) api.vkDestroySampler(device, sampler, nullptr);
    layout = VK_NULL_HANDLE; pool = VK_NULL_HANDLE; descriptors = VK_NULL_HANDLE; sampler = VK_NULL_HANDLE;
    device = VK_NULL_HANDLE; physical = VK_NULL_HANDLE; storage = nullptr;
    nextHandle = 1; lastUse = 0; astcEnabled = false;
    return true;
}
}
