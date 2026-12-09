#pragma once
#include "vulkan_mapped_preparation.hpp"
#include "vulkan_path.hpp"
#include "vulkan_building.hpp"
#include "vulkan_tree.hpp"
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
    // Entry kinds never mix under one id (Step 7b buildings, Step 7d trees: mesh = 28-byte vertices, instances = 28-byte records).
    enum class Kind : uint8_t { Path, Building, TreeMesh, TreeInstances };
    VulkanResourceQueue(VulkanMemory& memory,uint64_t generation,VulkanQueueLimits limits = {});
    VulkanResourceQueue(const VulkanResourceQueue&) = delete;
    VulkanResourceQueue& operator=(const VulkanResourceQueue&) = delete;
    bool offer(uint64_t id,VulkanFlatGeometry geometry,bool triangles);
    // budgetNs: render-thread time this pump may spend reserving a batch (the frame's leftover upload time slice).
    void pump(uint64_t completedSerial, uint64_t budgetNs = UINT64_MAX);
    void awaitPreparation(uint64_t waitNs); // Finite host verifier wait; app uses pump's zero wait.
    State state(uint64_t id) const;
    // Step 7b: true when `id` is unknown or already held as the same kind (building mesh vs path); never throws.
    bool sameKind(uint64_t id, bool building) const { return sameKind(id, building ? Kind::Building : Kind::Path); }
    bool sameKind(uint64_t id, Kind kind) const;
    std::optional<VulkanPathBinding> binding(uint64_t id) const;
    // Purpose (Step 7b, 2026-12-10): admit one tile's immutable building mesh — the exact building_mesh bytes GLES
    // addBuildings takes (legacy 12-byte or terrain 32-byte vertices) — as its own entry kind, never disguised as a path.
    // Contract: same ledger, single fill job, publication, epoch cancel and fence retirement as paths. The layout is
    // validated by VulkanBuildingMesh::describe; a malformed, empty, wrong-kind or never-admissible (larger than
    // pendingBytes) mesh throws std::invalid_argument (rejected, like a malformed path); back-pressure returns false.
    bool offerBuilding(uint64_t id,std::vector<uint8_t> bytes,bool terrain);
    struct BuildingResource { VulkanBuildingBinding binding; const VulkanBuildingMesh* mesh = nullptr; };
    // Published building entries only (paths never answer here, buildings never answer binding()). The mesh pointer is
    // owned by the entry and stays valid until that id is retired.
    std::optional<BuildingResource> buildingBinding(uint64_t id) const;
    // Step 7b: the material ids of a building mesh this queue holds in any state (described at offer, kept after publication),
    // in palette order (VulkanBuildingMesh::describe); empty for an unknown id or a path.
    std::vector<uint64_t> buildingMaterials(uint64_t id) const;
    // Purpose (Step 7d, 2026-12-10): admit one immutable tree resource — a TreeAssets.buildMesh mesh (kind TreeMesh: whole
    // triangles of 28-byte vertices) or a tile group's instance list (kind TreeInstances: 28-byte records) — the exact bytes
    // GLES addTreeMesh / addTreeInstances(elevated) take. Contract and answers as offerBuilding (stride = the GLES check);
    // kind must be TreeMesh or TreeInstances (else std::invalid_argument).
    bool offerTree(uint64_t id,std::vector<uint8_t> bytes,Kind kind);
    // Published tree entries of exactly that kind only.
    std::optional<VulkanTreeBinding> treeBinding(uint64_t id,Kind kind) const;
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
        Entry(uint64_t value,std::vector<uint8_t> data,VulkanBuildingMesh described)
            : id(value),bytes(data.size()),count(described.count),wide(false),stroke(false),direct(false),
              kind(Kind::Building),raw(std::move(data)),mesh(std::move(described)) {}
        Entry(uint64_t value,std::vector<uint8_t> data,Kind treeKind)
            : id(value),bytes(data.size()),count(static_cast<uint32_t>(data.size()/VulkanTreePass::meshStride)),wide(false),
              stroke(false),direct(false),kind(treeKind),raw(std::move(data)) {}
        uint64_t id, lastUse = 0;
        VulkanFlatGeometry source;
        size_t bytes, copied = 0;
        uint32_t count;
        bool wide,stroke,direct,obsolete = false,pendingCharge = true,writing = false;
        State state = State::Queued;
        VulkanMemory::Buffer vertices,indices;
        std::chrono::steady_clock::time_point queuedAt = std::chrono::steady_clock::now();
        Kind kind = Kind::Path;
        std::vector<uint8_t> raw;          // building (7b) / tree (7d) vertex bytes; paths keep theirs in source
        VulkanBuildingMesh mesh;           // building layout/material runs, read by the draw while published
        std::vector<uint8_t>& vertexBytes() { return kind != Kind::Path ? raw : source.vertices; }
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
