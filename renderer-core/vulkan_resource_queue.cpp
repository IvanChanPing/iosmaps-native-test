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
    active.reserve(limits.jobs);   // a batch never holds more than the pending paths: push_back never reallocates
}
// Purpose: admit immutable source bytes with back-pressure before creating GPU resources.
// Invocation: render-owner requests for missing paths. Contract: stable IDs, validated ABI,
// transactional metadata insertion and all live/pending/retired logical bytes charged together.
// Verification: real payload bounds and20 injected standard-container allocation failures.
bool VulkanResourceQueue::offer(uint64_t id,VulkanFlatGeometry geometry,bool triangles) {
    if (closing || failed!=VK_SUCCESS || !id) return false;
    if (entries.count(id)) {
        if (entries.at(id)->kind!=Kind::Path) throw std::invalid_argument("queue_id_kind_mismatch");   // Step 7b: kinds never mix
        return entries.at(id)->state!=State::Retired && !entries.at(id)->obsolete;
    }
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
// Purpose: Step 7b building-mesh admission (see header). Same two-container commit and ledger as offer().
bool VulkanResourceQueue::offerBuilding(uint64_t id,std::vector<uint8_t> bytes,bool terrain) {
    if (closing || failed!=VK_SUCCESS || !id) return false;
    if (entries.count(id)) {
        const auto& known=entries.at(id);
        if (known->kind!=Kind::Building) throw std::invalid_argument("queue_id_kind_mismatch");
        return known->state!=State::Retired && !known->obsolete;
    }
    // GLES uploads a mesh only when it has bytes; one larger than the pending window could never be admitted.
    if (bytes.empty() || bytes.size()>limits.pendingBytes) throw std::invalid_argument("building_bytes_outside_queue_limit");
    VulkanBuildingMesh mesh=VulkanBuildingMesh::describe(bytes,terrain);
    const size_t size=bytes.size();
    if (pendingJobs>=limits.jobs || entries.size()>=limits.entries || size>limits.pendingBytes-pending ||
            size>limits.logicalBytes-logical) return false;
    auto entry=std::make_shared<Entry>(id,std::move(bytes),std::move(mesh));
    queued.push_back(entry);
    try { entries.emplace(id,entry); } catch (...) { queued.pop_back();throw; }
    logical+=size;pending+=size;++pendingJobs;
    return true;
}
// Purpose: Step 7d tree mesh / instance admission (see header). Same two-container commit and ledger as offerBuilding().
bool VulkanResourceQueue::offerTree(uint64_t id,std::vector<uint8_t> bytes,Kind kind) {
    if (kind!=Kind::TreeMesh && kind!=Kind::TreeInstances) throw std::invalid_argument("tree_kind");
    if (closing || failed!=VK_SUCCESS || !id) return false;
    if (entries.count(id)) {
        const auto& known=entries.at(id);
        if (known->kind!=kind) throw std::invalid_argument("queue_id_kind_mismatch");
        return known->state!=State::Retired && !known->obsolete;
    }
    // GLES addTreeMesh / addTreeInstances(elevated): non-empty, whole 28-byte records; the draw needs whole triangles.
    const size_t record=kind==Kind::TreeMesh ? VulkanTreePass::meshStride*3 : VulkanTreePass::instanceStride;
    if (bytes.empty() || bytes.size()%record || bytes.size()>limits.pendingBytes) throw std::invalid_argument("tree_bytes");
    const size_t size=bytes.size();
    if (pendingJobs>=limits.jobs || entries.size()>=limits.entries || size>limits.pendingBytes-pending ||
            size>limits.logicalBytes-logical) return false;
    auto entry=std::make_shared<Entry>(id,std::move(bytes),kind);
    queued.push_back(entry);
    try { entries.emplace(id,entry); } catch (...) { queued.pop_back();throw; }
    logical+=size;pending+=size;++pendingJobs;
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
        if (entry->writing || entry->lastUse>completedSerial) { ++retireCursor;continue; }
        storage.destroy(entry->indices);storage.destroy(entry->vertices);
        garbage[retireCursor]=std::move(garbage.back());garbage.pop_back();
        retired-=entry->bytes;forget(entry);
    }
}
// Purpose: adopt only completed host writes, then admit one new bounded fill batch.
// Invocation: one render-owner frame tick. Contract: no spin/drain-all loop or GPU wait;
// one reservation retry after collecting only explicitly retired, completed resources.
// The batch takes queued paths in order while their source bytes fit fillBytes (always at
// least one); a later path under memory pressure waits for the next pump, while a failure on
// the batch's first path stays terminal as before. One worker job fills the whole batch. The batch also stops
// when this pump's reservations used budgetNs (user 2026-12-10: take everything only if it does not lag; Unity
// asyncUploadTimeSlice / GLES UPLOAD_TIME_BUDGET_NS pattern); the first path is always taken so the map fills.
// Preserve first failed reservation and last attempt separately; no validation error hides.
// Verification: actual mapped flags/bytes, pending binding rejection and cancellation tests.
void VulkanResourceQueue::pump(uint64_t completedSerial,uint64_t budgetNs) {
    collect(completedSerial);
    if (job) {
        VkResult result=job->poll();
        if (result==VK_NOT_READY) return;
        job.reset();   // acknowledged: the worker no longer reads the batch
        bool wanted=false;
        for (const auto& entry : active) {
            entry->writing=false;
            copied+=entry->copied;fillNs+=entry->vertices.fillNs+entry->indices.fillNs;
            flushNs+=entry->vertices.flushNs+entry->indices.flushNs;
            if (entry->obsolete || closing || result!=VK_SUCCESS) { wanted|=!entry->obsolete && !closing;retireReady(entry); }
            else { leavePending(entry);entry->state=State::Published; }
        }
        if (wanted) { failed=result;lastAttempt=result; }
        active.clear();collect(completedSerial);
    }
    if (closing || failed!=VK_SUCCESS || queued.empty()) return;
    size_t batchBytes=0;const auto sliceStart=std::chrono::steady_clock::now();
    while (!queued.empty()) {
        auto entry=queued.front();
        if (!active.empty() && batchBytes+entry->bytes>limits.fillBytes) break;
        if (!active.empty() && static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now()-sliceStart).count())>=budgetNs) { ++sliceStops;break; }
        VkResult result=VK_SUCCESS,originalReservation=VK_SUCCESS;bool pressure=false;
        for (int attempt=0;attempt<2;++attempt) {
            result=storage.reserveUpload(entry->vertexBytes().size(),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,entry->vertices);
            if (result==VK_SUCCESS && !entry->source.indices.empty())
                result=storage.reserveUpload(entry->source.indices.size(),VK_BUFFER_USAGE_INDEX_BUFFER_BIT,entry->indices);
            allocationNs+=entry->vertices.allocationNs+entry->indices.allocationNs;
            if (result==VK_SUCCESS) break;
            storage.destroy(entry->indices);storage.destroy(entry->vertices);
            pressure=result==VK_ERROR_OUT_OF_DEVICE_MEMORY || result==VK_ERROR_OUT_OF_HOST_MEMORY;
            if (!pressure) break;
            if (originalReservation==VK_SUCCESS) originalReservation=result;
            if (firstReservation==VK_SUCCESS) firstReservation=result;
            collect(completedSerial);
        }
        if (result!=VK_SUCCESS) {
            lastAttempt=result;
            if (pressure && !active.empty()) break;   // this batch holds the memory; the path stays queued
            queued.pop_front();failed=originalReservation!=VK_SUCCESS ? originalReservation : result;
            retireReady(entry);
            for (const auto& held : active) { held->writing=false;retireReady(held); }   // terminal: nothing more fills
            active.clear();collect(completedSerial);return;
        }
        queued.pop_front();entry->state=State::Filling;entry->writing=true;
        active.push_back(entry);batchBytes+=entry->bytes;
    }
    if (active.empty()) return;
    auto* batch=&active;auto* memory=&storage;
    VkResult result=VK_ERROR_OUT_OF_HOST_MEMORY;
    try { job=std::make_unique<VulkanMappedPreparation>(); } catch (const std::bad_alloc&) { job.reset(); }
    if (job) result=job->start(batchBytes,[batch,memory](const std::atomic<bool>& cancelled) {
        VkResult filled=VK_SUCCESS;
        for (const auto& item : *batch) {
            Entry* entry=item.get();
            if (filled==VK_SUCCESS && !cancelled.load()) {
                filled=memory->fillUpload(entry->vertexBytes(),entry->vertices);
                entry->copied+=entry->vertexBytes().size();
            }
            if (filled==VK_SUCCESS && !entry->source.indices.empty() && !cancelled.load()) {
                filled=memory->fillUpload(entry->source.indices,entry->indices);
                entry->copied+=entry->source.indices.size();
            }
            std::vector<uint8_t>().swap(entry->vertexBytes());std::vector<uint8_t>().swap(entry->source.indices);
        }
        return filled;
    });
    if (result!=VK_SUCCESS) {
        job.reset();   // start failed: no worker owns the batch
        failed=result;lastAttempt=result;
        for (const auto& held : active) { held->writing=false;retireReady(held); }
        active.clear();collect(completedSerial);
    }
}
void VulkanResourceQueue::awaitPreparation(uint64_t waitNs) { if (job) job->poll(waitNs); }
VulkanResourceQueue::State VulkanResourceQueue::state(uint64_t id) const {
    auto found=entries.find(id);return found==entries.end() ? State::Missing : found->second->state;
}
bool VulkanResourceQueue::sameKind(uint64_t id, Kind kind) const {
    auto found=entries.find(id);return found==entries.end() || found->second->kind==kind;
}
// Purpose: expose only actual host-published GPU bindings to cohort/draw planning.
// Invocation: render owner before recording. Contract: queued/filling/retired yields no
// binding; caller retains selected resources until submission. Verification: no early promotion.
std::optional<VulkanPathBinding> VulkanResourceQueue::binding(uint64_t id) const {
    auto found=entries.find(id);
    if(found==entries.end() || found->second->kind!=Kind::Path || found->second->state!=State::Published)return std::nullopt;
    const auto& e=*found->second;
    return VulkanPathBinding{e.vertices.buffer,e.indices.buffer,e.vertices.offset,e.indices.offset,e.count,e.wide,e.stroke,e.direct,true};
}
std::optional<VulkanResourceQueue::BuildingResource> VulkanResourceQueue::buildingBinding(uint64_t id) const {
    auto found=entries.find(id);
    if(found==entries.end() || found->second->kind!=Kind::Building || found->second->state!=State::Published)return std::nullopt;
    const auto& e=*found->second;
    return BuildingResource{VulkanBuildingBinding{e.vertices.buffer,e.vertices.offset,e.bytes,true},&e.mesh};
}
std::vector<uint64_t> VulkanResourceQueue::buildingMaterials(uint64_t id) const {
    auto found=entries.find(id);
    if(found==entries.end() || found->second->kind!=Kind::Building)return {};
    return found->second->mesh.materials;
}
std::optional<VulkanTreeBinding> VulkanResourceQueue::treeBinding(uint64_t id,Kind kind) const {
    auto found=entries.find(id);
    if(found==entries.end() || found->second->kind!=kind || (kind!=Kind::TreeMesh && kind!=Kind::TreeInstances) ||
            found->second->state!=State::Published)return std::nullopt;
    const auto& e=*found->second;
    return VulkanTreeBinding{e.vertices.buffer,e.vertices.offset,e.bytes};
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
// Invocation: coordinator-selected eviction. Contract: queued drops; a batch member is marked
// obsolete (the job still writes it, adoption retires it; its batch-mates are unaffected);
// published waits last-use fence. Verification: queued/active/live cancellation.
void VulkanResourceQueue::retire(uint64_t id) {
    auto found=entries.find(id);if(found==entries.end())return;
    auto entry=found->second;
    if(entry->state==State::Queued) {
        queued.erase(std::remove(queued.begin(),queued.end(),entry),queued.end());forget(entry);
    } else if(entry->writing) entry->obsolete=true;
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
    for(const auto& entry : active)entry->obsolete=true;
    if(job)job->cancel();
}
// Purpose: central finite close gate for workers and GPU readers.
// Invocation: backend retirement. Contract: false retains owner/allocator, no new admissions;
// only true device loss skips GPU completion. Verification: epoch/byte/fence and shutdown tests.
bool VulkanResourceQueue::shutdown(uint64_t completedSerial,bool deviceLost) {
    closing=true;
    while(!queued.empty()) { auto entry=queued.front();queued.pop_front();forget(entry); }
    if(job) {
        for(const auto& entry : active)entry->obsolete=true;
        if(!job->cancel())return false;
        pump(completedSerial);
    }
    for(const auto& item : entries)if(item.second->state==State::Published)retireReady(item.second);
    collect(deviceLost ? UINT64_MAX : completedSerial);
    return entries.empty() && !job;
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
        " filling="+std::to_string(active.size())+" pages="+std::to_string(storage.pageCount())+
        " ranges="+std::to_string(storage.rangeCount())+" logical_bytes="+std::to_string(logical)+" pending_bytes="+std::to_string(pending)+
        " retired_bytes="+std::to_string(retired)+" committed_bytes="+std::to_string(storage.committed())+
        " copied_bytes="+std::to_string(copied)+" allocation_us="+std::to_string(allocationNs/1000)+
        " fill_us="+std::to_string(fillNs/1000)+" flush_us="+std::to_string(flushNs/1000)+" oldest_ms="+std::to_string(age)+" slice_stops="+std::to_string(sliceStops)+
        " first_result="+std::to_string(firstReservation)+" last_result="+std::to_string(lastAttempt);
}
}
