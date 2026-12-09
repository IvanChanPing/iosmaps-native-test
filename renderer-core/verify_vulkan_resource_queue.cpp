#include "verify_vulkan_path_common.hpp"
#include "vulkan_resource_queue.hpp"
#include <cstdlib>

// Purpose: exercise real standard-container allocation failures without a production fault API.
// Invocation: only the host verifier's main-thread offer() scope. Contract: other threads and
// driver/VMA malloc calls are unaffected; reset before recovery/assertions. Matching standard
// allocation/deallocation signatures were read from the installed <new> contract.
// Verification: every thrown offer leaves zero charged/orphaned metadata and can shut down.
thread_local long metadataFailAfter = -1;
void* operator new(std::size_t bytes) {
    if(metadataFailAfter>=0) { if(metadataFailAfter--==0)throw std::bad_alloc(); }
    if(void* result=std::malloc(bytes ? bytes : 1))return result;
    throw std::bad_alloc();
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer,std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer,std::size_t) noexcept { std::free(pointer); }

namespace {
// Purpose: keep the actual host device/allocator alive until queue writers/readers retire.
// Invocation: each queue-test scope exit. Contract: finite worker observation, actual device
// idle and discarded command recordings precede cleanup; app still uses nonblocking shutdown.
// Verification: real command submission/fence guards below, not an emulated GPU completion.
struct QueueTarget {
    Target& target;
    VulkanResourceQueue queue;
    VulkanMemory::Buffer vertexCopy,indexCopy;
    QueueTarget(Target& value,VulkanQueueLimits limits):target(value),queue(value.pass->memory(),19,limits){}
    ~QueueTarget() {
        metadataFailAfter=-1;
        queue.awaitPreparation(5'000'000'000);
        target.api.vkDeviceWaitIdle(target.device);
        if(target.pool)target.api.vkResetCommandPool(target.device,target.pool,0);
        queue.shutdown(UINT64_MAX);
        target.pass->memory().destroy(vertexCopy);target.pass->memory().destroy(indexCopy);
    }
};
}
// Purpose: prove bounded multi-resource admission/publication and fence-safe retirement.
// Invocation: verify_vulkan_resource_queue fixture-directory. Contract: actual captured stroke,
// real VMA allocations and real GPU copies/draws; no synthetic geometry or enqueue-as-ready.
// Verification: both index widths, metadata exceptions, back-pressure, stale epoch suppression,
// retained published coverage, every GPU byte/guard, exact GLES pixels and pre-fence retention.
int main(int argc,char** argv) {
    if(argc!=2)return 2;
    try {
        int faults=0,fenceGuards=0,invalidLimits=0;
        for(int mode=0;mode<4;++mode) {
            bool wide=mode&1,paged=mode&2;   // paged: map mode's shared-page ranges (VulkanMemory::usePages)
            std::string prefix=std::string(argv[1])+"/stroke";
            VulkanFlatGeometry geometry{read(prefix+".vertices"),read(prefix+(wide ? ".indices32" : ".indices16")),wide,true};
            size_t bytes=geometry.vertices.size()+geometry.indices.size();
            Target target;target.initialize(geometry,true);GlesTarget gles(geometry);
            if(paged)check(target.pass->memory().usePages(256*1024),"queue_pages");
            PathTarget pathTarget{target,{}};auto& paths=pathTarget.pass;
            check(paths.initialize(target.physical,target.device,target.renderPass,VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_D24_UNORM_S8_UINT,target.pass->memory()),"queue_path_pipelines");
            VulkanQueueLimits limits;limits.pendingBytes=bytes*2;limits.logicalBytes=bytes*3;limits.jobs=2;limits.entries=3;limits.fillBytes=bytes*2;
            for(int invalid=0;invalid<11;++invalid) {
                auto bad=limits;
                switch(invalid) {
                    case 0:bad.pendingBytes=0;break;case 1:bad.pendingBytes=256*1024*1024+1;break;
                    case 2:bad.logicalBytes=bad.pendingBytes-1;break;case 3:bad.jobs=0;break;
                    case 4:bad.jobs=65537;break;case 5:bad.entries=bad.jobs-1;break;
                    case 6:bad.entries=65537;break;case 7:bad.retirePerPump=0;break;case 8:bad.retirePerPump=1025;break;
                    case 9:bad.fillBytes=0;break;case 10:bad.fillBytes=bad.pendingBytes+1;break;
                }
                bool rejected=false;try{VulkanResourceQueue unused(target.pass->memory(),19,bad);}catch(const std::invalid_argument&){rejected=true;}
                require(rejected,"invalid queue limit accepted");++invalidLimits;
            }
            for(long point=0;point<9;++point) {
                QueueTarget probe(target,limits);bool threw=false;
                metadataFailAfter=point;
                try { probe.queue.offer(1,geometry,false); }
                catch(const std::bad_alloc&) { threw=true; }
                metadataFailAfter=-1;
                if(threw) {
                    ++faults;require(probe.queue.logicalBytes()==0 && probe.queue.pendingBytes()==0,"metadata failure corrupted admission");
                    require(probe.queue.state(1)==VulkanResourceQueue::State::Missing,"metadata failure stranded entry");
                }
                require(probe.queue.shutdown(0),"metadata offer cannot shut down");
            }
            // Purpose: reach the actual deque-block growth allocation as well as map nodes.
            // Invocation: host metadata fault sweep. Contract: installed libstdc++ uses
            // 512-byte deque blocks (32 shared pointers); preserve all31 prior admissions
            // when the next offer throws at any of its real allocations. No GPU data mocked.
            // Verification: logical/pending ledgers and ID membership match the pre-offer state.
            VulkanQueueLimits growth=limits;growth.jobs=growth.entries=64;
            growth.pendingBytes=growth.logicalBytes=bytes*64;
            for(long point=0;point<9;++point) {
                QueueTarget probe(target,growth);
                for(uint64_t id=1;id<=31;++id)require(probe.queue.offer(id,geometry,false),"growth setup rejected");
                bool threw=false;metadataFailAfter=point;
                try { probe.queue.offer(99,geometry,false); }catch(const std::bad_alloc&){threw=true;}
                metadataFailAfter=-1;
                if(threw) {
                    ++faults;
                    require(probe.queue.logicalBytes()==31*bytes && probe.queue.pendingBytes()==31*bytes,"deque growth failure corrupted ledger");
                    require(probe.queue.state(99)==VulkanResourceQueue::State::Missing,"deque growth stranded entry");
                }
                require(probe.queue.shutdown(0),"growth metadata cannot shut down");
            }
            // Purpose: a fill batch stops at fillBytes (always >=1 path) and the next pump starts the rest.
            {
                auto single=limits;single.fillBytes=bytes;QueueTarget split(target,single);
                require(split.queue.offer(1,geometry,false) && split.queue.offer(2,geometry,false),"split offers rejected");
                split.queue.pump(0);
                require(split.queue.state(1)==VulkanResourceQueue::State::Filling && split.queue.state(2)==VulkanResourceQueue::State::Queued,"fill budget did not split the batch");
                split.queue.awaitPreparation(5'000'000'000);split.queue.pump(0);
                require(split.queue.binding(1) && split.queue.state(2)==VulkanResourceQueue::State::Filling,"second batch did not start");
                split.queue.awaitPreparation(5'000'000'000);split.queue.pump(0);
                require(split.queue.binding(2).has_value() && split.queue.failure()==VK_SUCCESS,"second batch not published");
            }
            // Purpose: retiring one member of a running batch drops only that path; its batch-mate publishes.
            {
                QueueTarget mates(target,limits);
                require(mates.queue.offer(1,geometry,false) && mates.queue.offer(2,geometry,false),"batch offers rejected");
                mates.queue.pump(0);mates.queue.retire(1);
                mates.queue.awaitPreparation(5'000'000'000);mates.queue.pump(0);
                require(mates.queue.state(1)==VulkanResourceQueue::State::Missing && mates.queue.binding(2) &&
                        mates.queue.failure()==VK_SUCCESS,"retiring one batch member changed its mate");
            }
            // Purpose: a spent time slice still takes one path (progress) but no more.
            {
                QueueTarget slice(target,limits);
                require(slice.queue.offer(1,geometry,false) && slice.queue.offer(2,geometry,false),"slice offers rejected");
                slice.queue.pump(0,0);
                require(slice.queue.state(1)==VulkanResourceQueue::State::Filling && slice.queue.state(2)==VulkanResourceQueue::State::Queued,"a spent time slice still took more than one path");
            }
            QueueTarget scope(target,limits);auto& queue=scope.queue;
            require(queue.offer(1,geometry,false) && queue.offer(2,geometry,false),"bounded offers rejected");
            require(!queue.offer(3,geometry,false),"pending job/byte cap exceeded");
            require(!queue.binding(1) && queue.pendingBytes()==2*bytes && queue.logicalBytes()==2*bytes,"queued ticket promoted");
            queue.pump(0);require(!queue.binding(1),"filling ticket promoted");
            require(queue.state(1)==VulkanResourceQueue::State::Filling && queue.state(2)==VulkanResourceQueue::State::Filling,"one fill batch did not take both paths");
            for(int job=0;job<2;++job) { queue.awaitPreparation(5'000'000'000);queue.pump(0); }
            require(queue.failure()==VK_SUCCESS && queue.binding(1) && queue.binding(2) && queue.pendingBytes()==0,"host publication missing");
            if(paged) {
                auto first=*queue.binding(1),second=*queue.binding(2);
                require(first.vertices==second.vertices && first.vertexOffset!=second.vertexOffset && target.pass->memory().pageCount()==1 &&
                        target.pass->memory().rangeCount()==5,"paged paths are not ranges of one shared page");
            }
            require(queue.offer(3,geometry,false) && !queue.offer(4,geometry,false),"total logical/entry cap exceeded");
            queue.retire(3);require(queue.logicalBytes()==2*bytes,"queued cancellation not released");
            require(queue.offer(3,geometry,false),"cancelled admission not reusable");queue.pump(0);queue.advanceEpoch(2);
            queue.awaitPreparation(5'000'000'000);queue.pump(0);
            require(queue.state(3)==VulkanResourceQueue::State::Missing && !queue.binding(3),"old-epoch completion adopted");
            require(queue.binding(2) && queue.logicalBytes()==2*bytes,"epoch erased published coverage");
            auto binding=*queue.binding(1);
            check(target.pass->memory().readback(geometry.vertices.size()+32,scope.vertexCopy),"queue_vertex_copy");
            check(target.pass->memory().readback(geometry.indices.size()+32,scope.indexCopy),"queue_index_copy");
            const float clip[]{0,0,1,1},stripe[4]{};float radius=1.5f/size;
            auto push=make_path_push(size,size,0,0,0,size,size,clip,radius,0xff276fc0,stripe);
            auto flat=make_flat_push(size,size,0,0,0,size,size,clip,radius,0xff276fc0);
            auto before=[&](VkCommandBuffer command) {
                VkBufferCopy vertex{binding.vertexOffset-16,0,scope.vertexCopy.size};
                VkBufferCopy index{binding.indexOffset-16,0,scope.indexCopy.size};
                target.api.vkCmdCopyBuffer(command,binding.vertices,scope.vertexCopy.buffer,1,&vertex);
                target.api.vkCmdCopyBuffer(command,binding.indices,scope.indexCopy.buffer,1,&index);
            };
            auto record=[&](VkCommandBuffer command){paths.draw(command,size,size,binding,push);};
            auto submitted=[&](uint64_t serial) {
                queue.submitted(1,serial);queue.retire(1);queue.collect(target.completedSerial);
                require(queue.retiredBytes()==bytes && queue.logicalBytes()==2*bytes,"pending GPU reader freed or uncharged");++fenceGuards;
            };
            auto actual=target.draw(flat,record,before,submitted);
            require(actual==gles.draw(0,0,0,clip,radius),"queued resource GLES pixels differ");
            check(target.pass->memory().invalidate(scope.vertexCopy),"queue_vertex_invalidate");
            check(target.pass->memory().invalidate(scope.indexCopy),"queue_index_invalidate");
            target.bytes(geometry.vertices,scope.vertexCopy);target.bytes(geometry.indices,scope.indexCopy);
            queue.collect(target.completedSerial);
            require(queue.state(1)==VulkanResourceQueue::State::Missing && queue.retiredBytes()==0 && queue.logicalBytes()==bytes,"completed reader not collected");
            require(queue.binding(2).has_value(),"retirement removed another published path");
            std::cout << queue.record() << '\n';require(queue.record().size()<480,"queue record too long");
            require(queue.shutdown(target.completedSerial) && queue.logicalBytes()==0 && queue.pendingBytes()==0,"queue shutdown retained completed resources");
            require(target.pass->memory().committed()<=VulkanMemory::ceiling,"queue physical ceiling");
        }
        require(faults>=6,"metadata fault controls did not reach actual allocations");
        std::cout << "VULKAN_RESOURCE_QUEUE_PASS index16_32 metadata_faults=" << faults << " fence_guards=" << fenceGuards
            << " invalid_limits=" << invalidLimits << " bounds batches split_budget time_slice batch_retire paged publication epoch retained_coverage pixels bytes guards shutdown\n";
        return 0;
    }catch(const std::exception& error){metadataFailAfter=-1;std::cerr << "FAIL " << error.what() << '\n';return 1;}
}
