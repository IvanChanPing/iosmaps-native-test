#include "vulkan_ground.hpp"
#include <limits>
#include <stdexcept>

namespace iosmaps {
// Purpose: reserve image/view and guarded staging before the queue admits a fill job.
// Contract: capability/extent checks precede allocations; every failure returns its exact VkResult
// and destroys partial resources. No decoded pixels are copied here. Verification: invalid extents,
// actual R8 image creation and VMA allocation-count teardown in the ground resource host check.
VkResult VulkanGroundRaster::reserve(VkPhysicalDevice physical, VkDevice logical, VulkanMemory& memory,
        uint32_t width, uint32_t height) {
    if (device || !physical || !logical || !memory.handle() || !width || !height ||
            size_t(width) > (std::numeric_limits<size_t>::max() - 32) / height)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkFormatProperties format{}; vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8_UNORM, &format);
    const auto needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((format.optimalTilingFeatures & needed) != needed) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkImageFormatProperties supported{};
    VkResult result = vkGetPhysicalDeviceImageFormatProperties(physical,VK_FORMAT_R8_UNORM,VK_IMAGE_TYPE_2D,
        VK_IMAGE_TILING_OPTIMAL,VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,0,&supported);
    if (result != VK_SUCCESS) return result;
    if (width > supported.maxExtent.width || height > supported.maxExtent.height) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    device = logical; storage = &memory; imageWidth = width; imageHeight = height; volkLoadDeviceTable(&api,device);
    result = storage->reserveUpload(size_t(width)*height,VK_BUFFER_USAGE_TRANSFER_SRC_BIT,staging);
    VkImageCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D; info.format = VK_FORMAT_R8_UNORM; info.extent = {width,height,1};
    info.mipLevels = info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT; info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT; info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo alloc{}; alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (result == VK_SUCCESS) result = vmaCreateImage(storage->handle(),&info,&alloc,&image,&allocation,nullptr);
    VkImageViewCreateInfo view{}; view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view.image = image; view.viewType = VK_IMAGE_VIEW_TYPE_2D; view.format = VK_FORMAT_R8_UNORM;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    if (result == VK_SUCCESS) result = api.vkCreateImageView(device,&view,nullptr,&imageView);
    if (result != VK_SUCCESS) shutdown(UINT64_MAX,true);
    return result;
}
// Purpose: the existing queue worker fills this resource's reserved staging and publishes only after flush.
// Contract: exactly one exclusive worker; no concurrent teardown, pin, or second fill. Failure publishes nothing.
// Verification: wrong-size/repeated fill rejection and actual decoded raster staging-byte comparison.
VkResult VulkanGroundRaster::fill(const std::vector<uint8_t>& pixels) {
    if (!device || published() || pixels.size() != size_t(imageWidth)*imageHeight) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult result = storage->fillUpload(pixels,staging);
    if (result == VK_SUCCESS) filled.store(true,std::memory_order_release);
    return result;
}
// Purpose: protect prepared descriptors before any command or submission exists.
// Invocation: detailed frame preparation/release on the render owner. Contract: one pin per retained reference;
// allocation-free and checked. Verification: shutdown refuses pinned resources, then accepts balanced release.
void VulkanGroundRaster::pin() {
    if (!published() || pins == UINT32_MAX) throw std::logic_error("ground_pin");
    ++pins;
}
void VulkanGroundRaster::unpin() {
    if (!pins) throw std::logic_error("ground_unpin");
    --pins;
}
// Purpose: upload source R8 texels once before the consuming render pass.
// Contract: caller observed worker completion; buffer offset comes from the guarded allocator. Transfer writes
// become fragment reads. An abandoned command must be discarded before discardRecording resets the upload flag.
// Verification: actual queue upload, deliberate discard/re-record and submitted staging lifetime.
void VulkanGroundRaster::encodeUploads(VkCommandBuffer command) {
    if (!device || !command || !published()) throw std::logic_error("ground_upload_owner");
    if (uploadSerial || uploadRecorded) return;
    VkImageMemoryBarrier barrier{}; barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image; barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    api.vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    VkBufferImageCopy copy{}; copy.bufferOffset = staging.offset;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}; copy.imageExtent = {imageWidth,imageHeight,1};
    api.vkCmdCopyBufferToImage(command,staging.buffer,image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    api.vkCmdPipelineBarrier(command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    uploadRecorded = true;
}
// Purpose: retain a sampled image between recording and actual successful submission.
// Invocation: detailed draw, after all fallible validation and before recording its draw command.
// Contract: no allocation; prepared pin plus recorded flag prevent early eviction. Verification: retirement guards.
void VulkanGroundRaster::markRead() {
    if (!ready() || !pins) throw std::logic_error("ground_read_not_ready");
    readRecorded = true;
}
// Purpose: stamp upload/read lifetimes from a successful queue submission, never an attempted submit.
// Contract: same serial is idempotent for shared main/layer use; older serials reject. Pins are separately balanced
// by the prepared-frame owner. Verification: early shutdown/staging collection guards in the host lifecycle check.
void VulkanGroundRaster::submitted(uint64_t serial) {
    if (!serial || serial < lastUse || serial < uploadSerial) throw std::logic_error("ground_submit_serial");
    if (uploadRecorded) { uploadSerial = serial; uploadRecorded = false; }
    if (readRecorded) { lastUse = serial; readRecorded = false; }
}
void VulkanGroundRaster::discardRecording() { uploadRecorded = readRecorded = false; }
// Purpose: free only staging after the actual upload fence. Invocation: queue completion/retirement sweep.
// Contract: image/view remain usable. Verification: allocation count decreases only after the upload serial completes.
void VulkanGroundRaster::collect(uint64_t completed) {
    if (storage && uploadSerial && uploadSerial <= completed) storage->destroy(staging);
}
// Purpose: retire the whole image after writers, prepared references, recorded commands and submitted readers.
// Invocation: existing queue eviction/cancellation after its worker has finished. Contract: no waits; false changes
// nothing. Device loss bypasses GPU gates but never authorizes concurrent worker teardown. Verification: all guard paths.
bool VulkanGroundRaster::shutdown(uint64_t completed, bool deviceLost) {
    if (!device) return true;
    if (!deviceLost && (pins || uploadRecorded || readRecorded || lastUse > completed || uploadSerial > completed)) return false;
    if (imageView) api.vkDestroyImageView(device,imageView,nullptr);
    if (image) vmaDestroyImage(storage->handle(),image,allocation);
    storage->destroy(staging);
    image = VK_NULL_HANDLE; allocation = VK_NULL_HANDLE; imageView = VK_NULL_HANDLE;
    device = VK_NULL_HANDLE; storage = nullptr; imageWidth = imageHeight = pins = 0;
    uploadSerial = lastUse = 0; uploadRecorded = readRecorded = false; filled.store(false,std::memory_order_release);
    return true;
}
}
