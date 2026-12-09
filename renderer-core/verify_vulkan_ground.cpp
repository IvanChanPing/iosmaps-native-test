// Purpose: actual captured chapter155 through canonical decoder, queue-worker fill, real Vulkan copy and lifetime gates.
// This validates staging bytes, image upload submission and retirement; texture sampling is a separate detailed-pass test.
#define main reused_flat_main
#include "verify_vulkan_flat.cpp"
#undef main
#include <atomic>
#define private public
#include "vulkan_ground.hpp"
#undef private
#include "tmesh.hpp"
#include <thread>
static uint32_t allocations(VulkanMemory& memory) {
    VmaTotalStatistics stats{}; vmaCalculateStatistics(memory.handle(),&stats);
    return stats.total.statistics.allocationCount;
}
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    auto chapter=read(argv[1]); auto raster=iosmaps::decode_material_raster(chapter.data(),chapter.size());
    require(raster.width>0 && raster.height>0 && raster.pixels.size()==size_t(raster.width)*raster.height,"raster_dimensions");
    VulkanFlatGeometry geometry{read(std::string(argv[2])+"/fill.vertices"),{},false,false};
    Target target; target.initialize(geometry,true); auto& memory=target.pass->memory();
    const auto baseline=allocations(memory);
    VulkanGroundRaster ground;
    require(ground.fill(raster.pixels)==VK_ERROR_INITIALIZATION_FAILED,"fill_before_reserve");
    require(ground.reserve(target.physical,target.device,memory,0,1)==VK_ERROR_INITIALIZATION_FAILED,"zero_extent");
    VkImageFormatProperties limits{};
    check(vkGetPhysicalDeviceImageFormatProperties(target.physical,VK_FORMAT_R8_UNORM,VK_IMAGE_TYPE_2D,
        VK_IMAGE_TILING_OPTIMAL,VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT,0,&limits),"format_limits");
    require(ground.reserve(target.physical,target.device,memory,limits.maxExtent.width+1,1)==VK_ERROR_FORMAT_NOT_SUPPORTED,"extent_limit");
    require(allocations(memory)==baseline,"invalid_extent_allocated");
    check(ground.reserve(target.physical,target.device,memory,raster.width,raster.height),"reserve");
    require(!ground.published(),"reserved_published");
    require(ground.fill({})==VK_ERROR_INITIALIZATION_FAILED && !ground.published(),"wrong_fill_published");
    VkResult worker=VK_ERROR_UNKNOWN;
    std::thread fill([&] {worker=ground.fill(raster.pixels);}); fill.join(); check(worker,"worker_fill");
    require(ground.published() && ground.fill(raster.pixels)==VK_ERROR_INITIALIZATION_FAILED,"immutable_fill");
    ground.pin(); require(!ground.shutdown(UINT64_MAX),"prepared_pin_freed");
    bool earlyRead=false; try {ground.markRead();} catch(const std::logic_error&) {earlyRead=true;}
    require(earlyRead,"read_before_upload");
    const float clip[]{0,0,1,1}; auto flat=make_flat_push(size,size,0,0,0,size,size,clip,0,0xff276fc0);
    struct Abandoned {};
    try {target.draw(flat,{},[&](VkCommandBuffer c) {ground.encodeUploads(c);throw Abandoned{};});}
    catch(const Abandoned&) {check(target.api.vkEndCommandBuffer(target.command),"end_abandoned");}
    ground.unpin(); require(!ground.shutdown(UINT64_MAX),"recorded_upload_freed");
    ground.discardRecording(); require(!ground.ready(),"discard_did_not_reset_upload"); ground.pin();
    VulkanMemory::Buffer copied; check(memory.readback(ground.staging.size,copied),"readback");
    target.draw(flat,[&](VkCommandBuffer) {ground.markRead();},[&](VkCommandBuffer c) {
        ground.encodeUploads(c);
        VkBufferCopy copy{ground.staging.rangeOffset,0,ground.staging.size};
        target.api.vkCmdCopyBuffer(c,ground.staging.buffer,copied.buffer,1,&copy);
    },[&](uint64_t serial) {
        ground.submitted(serial);ground.unpin();
        require(!ground.shutdown(serial-1),"unobserved_reader_freed");
        ground.collect(serial-1); require(ground.staging.buffer!=VK_NULL_HANDLE,"early_staging_free");
    });
    check(memory.invalidate(copied),"invalidate"); target.bytes(raster.pixels,copied);
    auto allocated=allocations(memory);ground.collect(target.completedSerial);
    require(!ground.staging.buffer && allocations(memory)+1==allocated,"completed_staging_not_freed");
    require(ground.ready() && ground.view()!=VK_NULL_HANDLE,"image_lost_after_upload");
    ground.pin();ground.markRead();ground.unpin();
    require(!ground.shutdown(UINT64_MAX),"unsubmitted_read_freed");
    ground.discardRecording(); require(ground.shutdown(target.completedSerial),"completed_retirement");
    memory.destroy(copied);require(allocations(memory)==baseline,"ground_allocation_leak");
    check(ground.reserve(target.physical,target.device,memory,raster.width,raster.height),"second_reserve");
    check(ground.fill(raster.pixels),"second_fill");
    target.draw(flat,{},[&](VkCommandBuffer c) {ground.encodeUploads(c);},
                [&](uint64_t serial) {ground.submitted(serial);});
    bool stale=false;
    try {ground.submitted(target.completedSerial-1);} catch(const std::logic_error&) {stale=true;}
    require(stale,"older_upload_only_serial_accepted");
    require(ground.shutdown(target.completedSerial),"upload_only_teardown");
    require(allocations(memory)==baseline,"second_ground_allocation_leak");
    std::cout<<"GROUND_RESOURCE_PASS width="<<raster.width<<" height="<<raster.height<<" indices="<<raster.pixels.size()
             <<" stacks="<<raster.stacks.size()<<" worker publication bytes extent pins upload discard fences teardown\n";
}
