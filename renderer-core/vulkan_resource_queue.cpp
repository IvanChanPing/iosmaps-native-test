#include "vulkan_resource_queue.hpp"

namespace iosmaps {
VulkanResourceQueue::VulkanResourceQueue(VulkanMemory& memory,uint64_t value,VulkanQueueLimits caps)
    : storage(memory),generation(value),limits(caps) {
    limits.validate();
    if (!generation || !storage.handle()) throw std::invalid_argument("queue_allocator_or_generation");
    // Purpose: retirement must not need a new metadata allocation under memory pressure.
    // Invocation: construction before admitting resources. Contract: one slot per bounded
    // entry; ready-slot removal swaps from the back and never reallocates. Verification:
    // queue/fence tests plus exact entries<=capacity invariant.
    garbage.reserve(limits.entries);
}
// Purpose: admit immutable source bytes with back-pressure before creating GPU resources.
// Invocation: render-owner requests for missing paths. Contract: stable IDs, validated ABI,
// transactional metadata insertion and all live/pending/retired logical bytes charged together.
// Verification: real payload bounds and20 injected standard-container allocation failures.
bool VulkanResourceQueue::offer(uint64_t id,VulkanFlatGeometry geometry,bool triangles) {
    if (closing || failed!=VK_SUCCESS || !id) return false;
    if (entries.count(id)) return entries.at(id)->state!=State::Retired && !entries.at(id)->obsolete;
    geometry.validate();size_t bytes=geometry.vertices.size()+geometry.indices.size();
    if (pendingJobs>=limits.jobs || entries.size()>=limits.entries || bytes>limits.pendingBytes-pending ||
            bytes>limits.logicalBytes-logical) return false;
    auto entry=std::make_shared<Entry>(id,std::move(geometry),triangles,bytes);
    // Publish both metadata containers before charging admission; allocation failure rolls
    // back the queued link and cannot strand an uncharged/orphaned map entry.
    queued.push_back(entry);
    try { entries.emplace(id,entry); } catch (...) { queued.pop_back();throw; }
    logical+=bytes;pending+=bytes;++pendingJobs;
    return true;
}
// Purpose: remove the pending charge exactly once after publication/cancel acknowledgement.
// Invocation: publication/retirement/forget. Contract: active writers stay charged until ack.
// Verification: cancellation and zero-ledger shutdown assertions.
void VulkanResourceQueue::leavePending(const std::shared_ptr<Entry>& entry) {
    if (entry->pendingCharge) { pending-=entry->bytes;--pendingJobs;entry->pendingCharge=false; }
}
// Purpose: release identity/logical admission only after its physical resources are safe.
// Invocation: queued cancellation or completed garbage collection. Contract: callers own
// the entry through this erase; no active writer reaches it. Verification: ID/ledger tests.
void VulkanResourceQueue::forget(const std::shared_ptr<Entry>& entry) {
    leavePending(entry);logical-=entry->bytes;entries.erase(entry->id);
}
// Purpose: move an unreferenced completed resource into fence-protected retirement.
// Invocation: explicit eviction, failed/unwanted publication or shutdown. Contract: use
// preallocated slots, keep total logical charge and await lastUse. Verification: pre-fence guards.
void VulkanResourceQueue::retireReady(const std::shared_ptr<Entry>& entry) {
    if (entry->state==State::Retired) return;
    garbage.push_back(entry);
    leavePending(entry);entry->state=State::Retired;retired+=entry->bytes;
}
// Purpose: bound retirement work while preserving unobserved GPU readers.
// Invocation: render-owner pump/shutdown. Contract: at most retirePerPump entries, no wait;
// only authoritative completed serial permits free. Verification: actual submit/fence byte tests.
void VulkanResourceQueue::collect(uint64_t completedSerial) {
    size_t count=std::min(limits.retirePerPump,garbage.size());
    while(count--) {
        retireCursor%=garbage.size();auto entry=garbage[retireCursor];
        if (entry==active || entry->lastUse>completedSerial) { ++retireCursor;continue; }
        storage.destroy(entry->indices);storage.destroy(entry->vertices);
        garbage[retireCursor]=std::move(garbage.back());garbage.pop_back();
        retired-=entry->bytes;forget(entry);
    }
}
// Purpose: adopt only completed host writes, then admit at most one new bounded fill.
// Invocation: one render-owner frame tick. Contract: no spin/drain-all loop or GPU wait;
// one reservation retry after collecting only explicitly retired, completed resources.
// Preserve first failed reservation and last attempt separately; no validation error hides.
// Verification: actual mapped flags/bytes, pending binding rejection and cancellation tests.
void VulkanResourceQueue::pump(uint64_t completedSerial) {
    collect(completedSerial);
    if (active) {
        VkResult result=active->preparation.poll();
        if (result==VK_NOT_READY) return;
        copied+=active->copied;fillNs+=active->vertices.fillNs+active->indices.fillNs;
        flushNs+=active->vertices.flushNs+active->indices.flushNs;
        if (active->obsolete || closing) retireReady(active);
        else if (result!=VK_SUCCESS) { failed=result;lastAttempt=result;retireReady(active); }
        else { leavePending(active);active->state=State::Published; }
        active.reset();collect(completedSerial);
    }
    if (closing || failed!=VK_SUCCESS || queued.empty()) return;
    active=queued.front();queued.pop_front();active->state=State::Filling;
    VkResult result=VK_SUCCESS,originalReservation=VK_SUCCESS;
    for (int attempt=0;attempt<2;++attempt) {
        result=storage.reserveUpload(active->source.vertices.size(),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,active->vertices);
        if (result==VK_SUCCESS && !active->source.indices.empty())
            result=storage.reserveUpload(active->source.indices.size(),VK_BUFFER_USAGE_INDEX_BUFFER_BIT,active->indices);
        allocationNs+=active->vertices.allocationNs+active->indices.allocationNs;
        if (result==VK_SUCCESS) break;
        storage.destroy(active->indices);storage.destroy(active->vertices);
        bool pressure=result==VK_ERROR_OUT_OF_DEVICE_MEMORY || result==VK_ERROR_OUT_OF_HOST_MEMORY;
        if (!pressure) break;
        if (originalReservation==VK_SUCCESS) originalReservation=result;
        if (firstReservation==VK_SUCCESS) firstReservation=result;
        collect(completedSerial);
    }
    if (result!=VK_SUCCESS) {
        lastAttempt=result;failed=originalReservation!=VK_SUCCESS ? originalReservation : result;
        retireReady(active);active.reset();collect(completedSerial);return;
    }
    auto* entry=active.get();auto* memory=&storage;
    result=active->preparation.start(active->bytes,[entry,memory](const std::atomic<bool>& cancelled) {
        VkResult filled=VK_SUCCESS;
        if (!cancelled.load()) {
            filled=memory->fillUpload(entry->source.vertices,entry->vertices);
            entry->copied+=entry->source.vertices.size();
        }
        if (filled==VK_SUCCESS && !entry->source.indices.empty() && !cancelled.load()) {
            filled=memory->fillUpload(entry->source.indices,entry->indices);
            entry->copied+=entry->source.indices.size();
        }
        std::vector<uint8_t>().swap(entry->source.vertices);std::vector<uint8_t>().swap(entry->source.indices);
        return filled;
    });
    if (result!=VK_SUCCESS) { failed=result;lastAttempt=result;retireReady(active);active.reset();collect(completedSerial); }
}
void VulkanResourceQueue::awaitPreparation(uint64_t waitNs) { if (active) active->preparation.poll(waitNs); }
VulkanResourceQueue::State VulkanResourceQueue::state(uint64_t id) const {
    auto found=entries.find(id);return found==entries.end() ? State::Missing : found->second->state;
}
// Purpose: expose only actual host-published GPU bindings to cohort/draw planning.
// Invocation: render owner before recording. Contract: queued/filling/retired yields no
// binding; caller retains selected resources until submission. Verification: no early promotion.
std::optional<VulkanPathBinding> VulkanResourceQueue::binding(uint64_t id) const {
    auto found=entries.find(id);if(found==entries.end() || found->second->state!=State::Published)return std::nullopt;
    const auto& e=*found->second;
    return VulkanPathBinding{e.vertices.buffer,e.indices.buffer,e.vertices.offset,e.indices.offset,e.count,e.wide,e.stroke,e.direct,true};
}
// Purpose: tie resource retirement to successful submissions, not record/enqueue time.
// Invocation: after actual queue success. Contract: published ID and nonzero serial required;
// maximum serial preserves causality. Verification: real callback before fence observation.
void VulkanResourceQueue::submitted(uint64_t id,uint64_t serial) {
    auto found=entries.find(id);
    if(!serial || found==entries.end() || found->second->state!=State::Published)throw std::logic_error("queue_submit_without_published_binding");
    found->second->lastUse=std::max(found->second->lastUse,serial);
}
// Purpose: honor explicit unreference without evicting held coverage implicitly.
// Invocation: coordinator-selected eviction. Contract: queued drops; active cancels but
// retains writer; published waits last-use fence. Verification: queued/active/live cancellation.
void VulkanResourceQueue::retire(uint64_t id) {
    auto found=entries.find(id);if(found==entries.end())return;
    auto entry=found->second;
    if(entry->state==State::Queued) {
        queued.erase(std::remove(queued.begin(),queued.end(),entry),queued.end());forget(entry);
    } else if(entry==active) { entry->obsolete=true;entry->preparation.cancel(); }
    else retireReady(entry);
}
// Purpose: cancel obsolete pending scene work without deleting already drawable coverage.
// Invocation: newer request epoch. Contract: monotonic epochs; active mapped writes retain
// buffers until acknowledgement, even if they finish after cancellation. No old completion adopts.
// Verification: same-id stale job drops while an existing published path remains drawable.
void VulkanResourceQueue::advanceEpoch(uint64_t value) {
    if(value<=epoch)throw std::invalid_argument("queue_epoch_order");
    epoch=value;
    while(!queued.empty()) { auto entry=queued.front();queued.pop_front();forget(entry); }
    if(active) { active->obsolete=true;active->preparation.cancel(); }
}
// Purpose: central finite close gate for workers and GPU readers.
// Invocation: backend retirement. Contract: false retains owner/allocator, no new admissions;
// only true device loss skips GPU completion. Verification: epoch/byte/fence and shutdown tests.
bool VulkanResourceQueue::shutdown(uint64_t completedSerial,bool deviceLost) {
    closing=true;
    while(!queued.empty()) { auto entry=queued.front();queued.pop_front();forget(entry); }
    if(active) { active->obsolete=true;if(!active->preparation.cancel())return false;pump(completedSerial); }
    for(const auto& item : entries)if(item.second->state==State::Published)retireReady(item.second);
    collect(deviceLost ? UINT64_MAX : completedSerial);
    return entries.empty() && !active;
}
// Purpose: separate pending age, logical/physical bytes and actual allocation/copy/flush time.
// Invocation: existing native-to-DiagLog drain when integrated; host verifier writes to box log.
// Contract: render-owner snapshot, no coordinates/payload, below480chars; worker metadata read
// only after publication. Verification: actual counters and record-size assertions.
std::string VulkanResourceQueue::record() const {
    uint64_t age=0;auto now=std::chrono::steady_clock::now();
    for(const auto& item : entries)if(item.second->pendingCharge)
        age=std::max(age,static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now-item.second->queuedAt).count()));
    return "vk.queue generation="+std::to_string(generation)+" queued="+std::to_string(queued.size())+
        " filling="+std::to_string(active ? 1 : 0)+" logical_bytes="+std::to_string(logical)+" pending_bytes="+std::to_string(pending)+
        " retired_bytes="+std::to_string(retired)+" committed_bytes="+std::to_string(storage.committed())+
        " copied_bytes="+std::to_string(copied)+" allocation_us="+std::to_string(allocationNs/1000)+
        " fill_us="+std::to_string(fillNs/1000)+" flush_us="+std::to_string(flushNs/1000)+" oldest_ms="+std::to_string(age)+
        " first_result="+std::to_string(firstReservation)+" last_result="+std::to_string(lastAttempt);
}
}
