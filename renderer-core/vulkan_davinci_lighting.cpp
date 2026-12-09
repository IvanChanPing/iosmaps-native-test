#include "vulkan_davinci_lighting.hpp"
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace iosmaps {
namespace {
struct alignas(16) LightingData {
    float directionEnabled[4], direct[4], ambient[4], sunAO[4], flatLook[4];
};
static_assert(sizeof(LightingData) == 80 && offsetof(LightingData, sunAO) == 48 &&
    offsetof(LightingData, flatLook) == 64, "building lighting ABI");
}
// Purpose: own the unchanged sky20Grey cube and two persistently mapped 80-byte lighting slots.
// Invocation: building/detailed pass device initialization. Contract: shared VMA, exact VkResults,
// partial cleanup, no queue submission or waits. Descriptor set0 matches davinci_lighting.glsl.
// Verification: existing building 168-case and map-building/tree regression matrices after extraction.
VkResult VulkanDaVinciLighting::initialize(VkPhysicalDevice value, VkDevice logical, VulkanMemory& memory) {
    if (device || !value || !logical || !memory.handle()) return VK_ERROR_INITIALIZATION_FAILED;
    VkFormatProperties format{}; vkGetPhysicalDeviceFormatProperties(value, VK_FORMAT_R8G8B8A8_UNORM, &format);
    const auto needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                        VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((format.optimalTilingFeatures & needed) != needed) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkPhysicalDeviceProperties limits{}; vkGetPhysicalDeviceProperties(value, &limits);
    if (limits.limits.maxUniformBufferRange < sizeof(LightingData))
        return VK_ERROR_FEATURE_NOT_PRESENT;
    physical = value; device = logical; storage = &memory; volkLoadDeviceTable(&api, device);
    VkResult result = VK_SUCCESS;
    try {
        std::vector<uint8_t> pixels(std::begin(sky20Grey), std::end(sky20Grey));
        result = storage->upload(pixels, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, staging);
    } catch (const std::bad_alloc&) { result = VK_ERROR_OUT_OF_HOST_MEMORY; }
    VkImageCreateInfo image{}; image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT; image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM; image.extent = {8,8,1}; image.mipLevels = 1; image.arrayLayers = 6;
    image.samples = VK_SAMPLE_COUNT_1_BIT; image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo allocation{}; allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (result == VK_SUCCESS) result = vmaCreateImage(storage->handle(), &image, &allocation, &cube, &cubeAllocation, nullptr);
    VkImageViewCreateInfo view{}; view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view.image = cube; view.viewType = VK_IMAGE_VIEW_TYPE_CUBE; view.format = image.format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,6};
    if (result == VK_SUCCESS) result = api.vkCreateImageView(device, &view, nullptr, &cubeView);
    VkSamplerCreateInfo sample{}; sample.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sample.magFilter = sample.minFilter = VK_FILTER_LINEAR; sample.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sample.addressModeU = sample.addressModeV = sample.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sample.maxAnisotropy = 1;
    if (result == VK_SUCCESS) result = api.vkCreateSampler(device, &sample, nullptr, &sampler);
    VkDescriptorSetLayoutBinding bindings[]{{0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr},
                                          {1,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr}};
    VkDescriptorSetLayoutCreateInfo descriptor{}; descriptor.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    descriptor.bindingCount = 2; descriptor.pBindings = bindings;
    if (result == VK_SUCCESS) result = api.vkCreateDescriptorSetLayout(device,&descriptor,nullptr,&descriptors);
    VkDescriptorPoolSize sizes[]{{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,2},{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,2}};
    VkDescriptorPoolCreateInfo poolInfo{}; poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 2; poolInfo.poolSizeCount = 2; poolInfo.pPoolSizes = sizes;
    if (result == VK_SUCCESS) result = api.vkCreateDescriptorPool(device,&poolInfo,nullptr,&pool);
    for (auto& frame : frames) {
        if (result != VK_SUCCESS) break;
        VkBufferCreateInfo buffer{}; buffer.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buffer.size = sizeof(LightingData); buffer.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        buffer.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VmaAllocationCreateInfo host{}; host.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        host.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        host.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        VmaAllocationInfo mapped{};
        result = vmaCreateBuffer(storage->handle(), &buffer, &host, &frame.buffer, &frame.allocation, &mapped);
        if (result != VK_SUCCESS) break;
        frame.mapped = mapped.pMappedData;
        if (!frame.mapped) { result = VK_ERROR_MEMORY_MAP_FAILED; break; }
        VkDescriptorSetAllocateInfo alloc{}; alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        alloc.descriptorPool = pool; alloc.descriptorSetCount = 1; alloc.pSetLayouts = &descriptors;
        result = api.vkAllocateDescriptorSets(device, &alloc, &frame.set);
        if (result != VK_SUCCESS) break;
        VkDescriptorImageInfo sampled{sampler,cubeView,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo uniform{frame.buffer,0,sizeof(LightingData)}; // offset0 satisfies every UBO alignment
        VkWriteDescriptorSet writes[2]{};
        for (auto& write : writes) { write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; write.dstSet = frame.set; write.descriptorCount = 1; }
        writes[0].dstBinding = 0; writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; writes[0].pImageInfo = &sampled;
        writes[1].dstBinding = 1; writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; writes[1].pBufferInfo = &uniform;
        api.vkUpdateDescriptorSets(device,2,writes,0,nullptr);
    }
    if (result != VK_SUCCESS) shutdown(UINT64_MAX);
    return result;
}

// Purpose: prepare a fence-retired frame slot with the canonical lighting equations.
// Invocation: before recording any draws. Contract: unobserved slots return NOT_READY unchanged;
// finite input validation and flush errors match the former building owner. Verification: slot reuse/error guards.
VkResult VulkanDaVinciLighting::prepareFrame(uint32_t slot, uint64_t completed, const DaVinciLighting& light) {
    if (!device || slot >= frames.size()) return VK_ERROR_INITIALIZATION_FAILED;
    auto& frame = frames[slot];
    if (frame.lastUse > completed) return VK_NOT_READY;
    frame.prepared = false;
    for (float value : {light.azimuth,light.altitude,light.aoRadius,light.aoIntensity,light.flatAmbient,light.flatSun})
        if (!std::isfinite(value)) return VK_ERROR_INITIALIZATION_FAILED;
    for (float value : light.direct) if (!std::isfinite(value)) return VK_ERROR_INITIALIZATION_FAILED;
    for (float value : light.ambient) if (!std::isfinite(value)) return VK_ERROR_INITIALIZATION_FAILED;
    const float az = light.azimuth * 0.017453292519943295f, alt = light.altitude * 0.017453292519943295f;
    LightingData data{};
    data.directionEnabled[0] = std::sin(az)*std::cos(alt); data.directionEnabled[1] = std::cos(az)*std::cos(alt);
    data.directionEnabled[2] = std::sin(alt); data.directionEnabled[3] = light.enabled ? 1.f : 0.f;
    std::copy(light.direct.begin(),light.direct.end(),data.direct); std::copy(light.ambient.begin(),light.ambient.end(),data.ambient);
    data.sunAO[0] = std::cos(az); data.sunAO[1] = std::sin(az); data.sunAO[2] = light.aoRadius;
    data.sunAO[3] = light.aoEnabled ? light.aoIntensity : 0.f;
    data.flatLook[0] = light.flatLook ? 1.f : 0.f; data.flatLook[1] = light.flatAmbient; data.flatLook[2] = light.flatSun;
    std::memcpy(frame.mapped,&data,sizeof(data));
    VkResult result = vmaFlushAllocation(storage->handle(),frame.allocation,0,sizeof(data));
    frame.prepared = result == VK_SUCCESS; frame.groundRelative = light.groundRelative; frame.aoRadius = light.aoRadius;
    return result;
}

// Purpose: record the immutable cube upload before the consuming render pass.
// Contract: transfer-write to fragment-read barrier; explicit discard/re-record before retry.
// Verification: building AO, cube-lighting, abandoned-recording and staging fence tests.
void VulkanDaVinciLighting::encodeUploads(VkCommandBuffer command) {
    if (!device || !command) throw std::logic_error("building_upload_owner");
    if (uploadSerial || uploadRecorded) return;
    VkImageMemoryBarrier barrier{}; barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = cube; barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,6};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    api.vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    VkBufferImageCopy copy{}; copy.bufferOffset = staging.offset; copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,6};
    copy.imageExtent = {8,8,1};
    api.vkCmdCopyBufferToImage(command,staging.buffer,cube,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    api.vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    uploadRecorded = true;
}

// Purpose: bind prepared uniform and cube use to a real successful submission.
// Contract: monotonic serials; no destruction or frame-slot reuse until completion is observed.
// Verification: existing building submission and premature-reuse guards.
void VulkanDaVinciLighting::submitted(uint32_t slot, uint64_t serial) {
    if (slot >= frames.size() || !frames[slot].prepared || !serial || serial <= lastUse)
        throw std::logic_error("building_submit_serial");
    frames[slot].lastUse = serial; frames[slot].prepared = false; lastUse = serial;
    if (uploadRecorded) { uploadSerial = serial; uploadRecorded = false; }
}

// Purpose: retire staging alone after its actual upload fence. Invocation: observed completion.
// Contract: cube and descriptor sets remain valid; no waits. Verification: repeated-frame tests.
void VulkanDaVinciLighting::collect(uint64_t completed) {
    if (uploadSerial && uploadSerial <= completed && storage) storage->destroy(staging);
}

// Purpose: retire lighting resources after readers, leaving shared VMA/device alive.
// Invocation: owning pass shutdown after recorded commands are discarded. Contract: failed gate
// changes nothing; only actual device loss bypasses it. Verification: early/normal teardown guards.
bool VulkanDaVinciLighting::shutdown(uint64_t completed, bool deviceLost) {
    if (!deviceLost && completed < lastUse) return false;
    if (pool) api.vkDestroyDescriptorPool(device,pool,nullptr);
    if (descriptors) api.vkDestroyDescriptorSetLayout(device,descriptors,nullptr);
    for (auto& f : frames) { if (f.buffer) vmaDestroyBuffer(storage->handle(),f.buffer,f.allocation); f = {}; }
    if (sampler) api.vkDestroySampler(device,sampler,nullptr);
    if (cubeView) api.vkDestroyImageView(device,cubeView,nullptr);
    if (cube) vmaDestroyImage(storage->handle(),cube,cubeAllocation);
    if (storage) storage->destroy(staging);
    cube = VK_NULL_HANDLE; cubeAllocation = VK_NULL_HANDLE; cubeView = VK_NULL_HANDLE; sampler = VK_NULL_HANDLE;
    pool = VK_NULL_HANDLE; descriptors = VK_NULL_HANDLE;
    device = VK_NULL_HANDLE; physical = VK_NULL_HANDLE; storage = nullptr;
    uploadSerial = lastUse = 0; uploadRecorded = false;
    return true;
}
}
