#pragma once
#include "vulkan_mapped_preparation.hpp"
#include "vulkan_path.hpp"
#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
#include <optional>
#include <unordered_map>

namespace iosmaps {
// Purpose: validated admission limits, independently charging logical and physical memory.
// Invocation: backend construction from future existing rule values; host checks pass small
// limits to stress back-pressure. Contract: these are not whole-app allowances; VMA blocks,
// textures/targets and source copies remain separately observable. One fill worker only.
// Verification: invalid limits reject and pending/live/retired bytes stay charged together.
// jobs = pending (queued + filling) paths; fillBytes = source bytes one fill batch may carry (a batch
// always takes at least one path). 2026-12-10 (emulator run 48353755384 filled one path per frame): iOS
// VectorKit 24B156 (REA: ggl::MetalRenderItemEncoder::doEncode -> MetalResourceManager::upload) copies every
// dirty buffer a frame draws, with no per-frame upload cap, so a batch takes everything queued up to the
// existing one-job limit (VulkanFlatGeometry::maxBytes); jobs defaults to the entry table size (no separate
// count cap) and pendingBytes stays the back-pressure. Host tests lower fillBytes to exercise splitting.
struct VulkanQueueLimits {
    size_t pendingBytes = 16*1024*1024, logicalBytes = 192*1024*1024, fillBytes = VulkanFlatGeometry::maxBytes;
    size_t jobs = 8192, entries = 8192, retirePerPump = 32;
    void validate() const {
        if (!pendingBytes || pendingBytes>256*1024*1024 || logicalBytes<pendingBytes || logicalBytes>1024*1024*1024 ||
                !fillBytes || fillBytes>pendingBytes || fillBytes>VulkanFlatGeometry::maxBytes ||
                !jobs || jobs>65536 || entries<jobs || entries>65536 || !retirePerPump || retirePerPump>1024)
            throw std::invalid_argument("queue_limits");
    }
};
// Purpose: one bounded multi-resource admission/publication/retirement owner for compact paths.
// Invocation: render owner offers immutable worker-prepared paths, pumps once per frame, then
// binds only Published resources. Contract: stable path IDs within one backend generation;
// request epochs cancel pending work without evicting current coverage. Exactly one asynchronous
// mapped fill job at a time; each job fills a batch of queued paths (up to fillBytes) in order,
// bounded job/byte/entry queues. The batch vector is not changed while its job runs. Reservations are measured render-owner work;
// fill/flush is worker work. Future completion publishes bytes before any consuming submit.
// Caller marks actual successful submission serials, explicitly retires unreferenced paths,
// and supplies observed completion serials. Retired bytes remain charged until fence-safe free.
// No implicit LRU eviction may remove held coverage; shared coordinator selects/protects victims.
// Shutdown retains an active writer and pending GPU readers until both acknowledge retirement.
// Android frame/cache wiring is still Step6 work; this owner is exercised with actual host GPU bytes.
// Verification: bounded real-data admission, epoch cancellation and real submit/fence readbacks.
class VulkanResourceQueue {
public:
    enum class State { Missing, Queued, Filling, Published, Retired };
    VulkanResourceQueue(VulkanMemory& memory,uint64_t generation,VulkanQueueLimits limits = {});
    VulkanResourceQueue(const VulkanResourceQueue&) = delete;
    VulkanResourceQueue& operator=(const VulkanResourceQueue&) = delete;
    bool offer(uint64_t id,VulkanFlatGeometry geometry,bool triangles);
    // budgetNs: render-thread time this pump may spend reserving a batch (the frame's leftover upload time slice).
    void pump(uint64_t completedSerial, uint64_t budgetNs = UINT64_MAX);
    void awaitPreparation(uint64_t waitNs); // Finite host verifier wait; app uses pump's zero wait.
    State state(uint64_t id) const;
    std::optional<VulkanPathBinding> binding(uint64_t id) const;
    void submitted(uint64_t id,uint64_t serial);
    void retire(uint64_t id);
    void advanceEpoch(uint64_t epoch);
    void collect(uint64_t completedSerial);
    bool shutdown(uint64_t completedSerial,bool deviceLost = false);
    VkResult failure() const { return failed; }
    size_t logicalBytes() const { return logical; }
    size_t pendingBytes() const { return pending; }
    size_t retiredBytes() const { return retired; }
    std::string record() const;
private:
    struct Entry {
        Entry(uint64_t value,VulkanFlatGeometry data,bool triangles,size_t size)
            : id(value),source(std::move(data)),bytes(size),count(source.count()),wide(source.wide),
              stroke(source.stroke),direct(source.stroke||triangles) {}
        uint64_t id, lastUse = 0;
        VulkanFlatGeometry source;
        size_t bytes, copied = 0;
        uint32_t count;
        bool wide,stroke,direct,obsolete = false,pendingCharge = true,writing = false;
        State state = State::Queued;
        VulkanMemory::Buffer vertices,indices;
        std::chrono::steady_clock::time_point queuedAt = std::chrono::steady_clock::now();
    };
    VulkanMemory& storage;
    const uint64_t generation;
    VulkanQueueLimits limits;
    std::unordered_map<uint64_t,std::shared_ptr<Entry>> entries;
    std::deque<std::shared_ptr<Entry>> queued;
    std::vector<std::shared_ptr<Entry>> garbage;
    size_t retireCursor = 0;
    std::vector<std::shared_ptr<Entry>> active;          // current fill batch (capacity jobs, never reallocates)
    std::unique_ptr<VulkanMappedPreparation> job;        // declared after active: destroyed (joined) first
    uint64_t epoch = 0,allocationNs = 0,fillNs = 0,flushNs = 0,copied = 0,sliceStops = 0;
    size_t logical = 0,pending = 0,retired = 0,pendingJobs = 0;
    bool closing = false;
    VkResult failed = VK_SUCCESS,firstReservation = VK_SUCCESS,lastAttempt = VK_SUCCESS;
    void leavePending(const std::shared_ptr<Entry>& entry);
    void forget(const std::shared_ptr<Entry>& entry);
    void retireReady(const std::shared_ptr<Entry>& entry);
};
}
