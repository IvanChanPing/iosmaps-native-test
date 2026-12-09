#include "vulkan_map.hpp"
#include <algorithm>
#include <cmath>

namespace iosmaps {
// Codex review 2: the public defaults must form a valid pair (the constructor rejects a cache outside the queue).
static_assert(VulkanMapBudget{}.cacheBytes < VulkanQueueLimits{}.logicalBytes && VulkanMapBudget{}.maxPaths < VulkanQueueLimits{}.entries,
              "default map cache budget must sit inside the default queue limits");
VulkanMapPass::VulkanMapPass(uint64_t value, VkDeviceSize physicalBytes, VulkanQueueLimits caps, VulkanMapBudget cache)
    : generation(value), physicalLimit(physicalBytes), limits(caps), budget(cache) {
    limits.validate();
    if (!generation || physicalLimit < 8ull * 1024 * 1024 || physicalLimit > 512ull * 1024 * 1024)
        throw std::invalid_argument("map_generation_or_physical_limit");
    // Codex F2: the native cache must evict before the queue refuses, so it sits strictly inside the queue's limits
    // (the difference is room for retired paths still waiting for their fence).
    if (!budget.cacheBytes || budget.cacheBytes >= limits.logicalBytes || !budget.maxPaths || budget.maxPaths >= limits.entries)
        throw std::invalid_argument("map_cache_budget_must_be_inside_queue_limits");
}
VulkanMapPass::~VulkanMapPass() = default;

VkFormat VulkanMapPass::chooseStencil(VkPhysicalDevice physical) {
    for (VkFormat format : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_S8_UINT}) {
        VkFormatProperties properties{}; vkGetPhysicalDeviceFormatProperties(physical, format, &properties);
        if (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) return format;
    }
    return VK_FORMAT_UNDEFINED;
}
VkImageAspectFlags VulkanMapPass::stencilAspect() const {
    return stencil == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
}
// Purpose: create the shared allocator/queue once per logical device.
// Invocation: VulkanClearRenderer::initializeLocked after device creation. Contract: the physical limit is ONE combined
// ceiling: VulkanMemory::initialize ignores its split argument and divides it into fixed per-heap VMA quotas
// (total/heapCount each, summing exactly to the limit; unused quota on one heap is not borrowed by another). Paths, cover,
// stencil, Satellite and building resources share this allocator; failure leaves no queue (and no building passes).
VkResult VulkanMapPass::initialize(VkInstance instance, VkPhysicalDevice value, VkDevice logical, bool astc) {
    if (device || !value || !logical) return VK_ERROR_INITIALIZATION_FAILED;
    stencil = chooseStencil(value);
    if (stencil == VK_FORMAT_UNDEFINED) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    // split=false is ignored by VulkanMemory (vulkan_memory.cpp initialize): on a multi-heap device whichever heap
    // holds the path/cover/building buffers gets only physicalLimit/heapCount of this budget (open note, not changed here).
    VkResult result = storage.initialize(instance, value, logical, physicalLimit, false);
    if (result != VK_SUCCESS) return result;
    // Paths are ranges of shared 4MiB pages (VulkanMemory::usePages): no driver buffer per path. Refusal only
    // means dedicated buffers per path, visible as pages=0 in the vk.queue record.
    (void) storage.usePages(4ull << 20);
    physical = value; device = logical; volkLoadDeviceTable(&api, device);
    // Satellite mode's sampler/descriptor objects (RGBA8 sampling + blits are mandatory formats; failure = out of memory).
    result = satellite.initialize(value, logical, storage);
    if (result != VK_SUCCESS) { storage.shutdown(); physical = VK_NULL_HANDLE; device = VK_NULL_HANDLE; return result; }
    // Step 7b: building lighting slots, sky cube and descriptors, one family per render pass it draws into. Nothing is
    // submitted yet, so a failure releases both (gate passes) and everything above before the allocator goes.
    result = mainBuildings.initialize(value, logical, storage);
    if (result == VK_SUCCESS) result = layerBuildings.initialize(value, logical, storage);
    // Step 7d: tree sampler/descriptors/white stand-in; ASTC atlases only when the caller enabled the feature on this device.
    if (result == VK_SUCCESS) result = treePass.initialize(value, logical, storage, astc);
    if (result != VK_SUCCESS) {
        treePass.shutdown(UINT64_MAX, true);
        mainBuildings.shutdown(UINT64_MAX); layerBuildings.shutdown(UINT64_MAX); satellite.shutdown();
        storage.shutdown(); physical = VK_NULL_HANDLE; device = VK_NULL_HANDLE; return result;
    }
    queue = std::make_unique<VulkanResourceQueue>(storage, generation, limits);
    return VK_SUCCESS;
}
// Purpose: per-swapchain stencil attachment and path pipelines for the current render pass.
// Invocation: makeSwapchain after the render pass exists. Contract: caller already retired every
// reader of the previous target (retireSwapchain). Stencil memory comes from the same allocator.
VkResult VulkanMapPass::target(VkRenderPass renderPass, uint32_t width, uint32_t height) {
    if (!device || !renderPass || !width || !height) return VK_ERROR_INITIALIZATION_FAILED;
    releaseTarget();
    VkImageCreateInfo info{}; info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D; info.format = stencil; info.extent = {width, height, 1};
    info.mipLevels = info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL; info.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo allocation{}; allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkResult result = vmaCreateImage(storage.handle(), &info, &allocation, &depth.image, &depth.allocation, nullptr);
    if (result != VK_SUCCESS) { depth = {}; return result; }
    VkImageViewCreateInfo view{}; view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view.image = depth.image; view.viewType = VK_IMAGE_VIEW_TYPE_2D; view.format = stencil;
    view.subresourceRange = {stencilAspect(), 0, 1, 0, 1};
    result = api.vkCreateImageView(device, &view, nullptr, &depth.view);
    if (result != VK_SUCCESS) { destroyImage(); return result; }
    result = path.initialize(physical, device, renderPass, VK_SAMPLE_COUNT_1_BIT, stencil, storage);
    if (result != VK_SUCCESS) { destroyImage(); return result; }
    result = satellite.target(renderPass);
    if (result != VK_SUCCESS) { satellite.releaseTarget(); path.shutdown(); destroyImage(); return result; }
    // Step 6b: the fade layer (GLES layerFbo_: screen-sized colour + depth/stencil) and path pipelines for its own pass
    // (a differently-bound pass is not render-pass compatible, so the map pipelines cannot be reused there).
    result = fade.initialize(physical, device, renderPass, width, height, stencil, storage);
    if (result == VK_SUCCESS) result = layerPath.initialize(physical, device, fade.pass(), VK_SAMPLE_COUNT_1_BIT, stencil, storage);
    if (result != VK_SUCCESS) {
        layerPath.shutdown(); fade.shutdown(UINT64_MAX); satellite.releaseTarget(); path.shutdown(); destroyImage(); return result;
    }
    // Step 7b: building pipelines for the swapchain pass and the fade layer pass. An S8-only stencil (no depth) cannot draw
    // raised buildings: the flat map still runs and the stats show bldg_targets=0 (Vulkan formats.adoc: a conformant device
    // exposes D24S8 or D32S8, which chooseStencil prefers). Any other failure is fatal like the other pipelines.
    result = mainBuildings.target(renderPass, VK_SAMPLE_COUNT_1_BIT, stencil, completedSerial);
    if (result == VK_SUCCESS) result = layerBuildings.target(fade.pass(), VK_SAMPLE_COUNT_1_BIT, stencil, completedSerial);
    buildingTargets = result == VK_SUCCESS;
    if (!buildingTargets) {
        mainBuildings.releaseTarget(UINT64_MAX); layerBuildings.releaseTarget(UINT64_MAX);
        if (result != VK_ERROR_FORMAT_NOT_SUPPORTED) {
            layerPath.shutdown(); fade.shutdown(UINT64_MAX); satellite.releaseTarget(); path.shutdown(); destroyImage(); return result;
        }
    }
    // Step 7d: tree pipelines (same depth+stencil requirement and failure policy as the buildings): slot 0 = this pass,
    // slot 1 = the fade layer pass. Atlases stay with the pass across swapchain targets.
    VkResult treeResult = treePass.target(0, renderPass, VK_SAMPLE_COUNT_1_BIT, stencil, completedSerial);
    if (treeResult == VK_SUCCESS) treeResult = treePass.target(1, fade.pass(), VK_SAMPLE_COUNT_1_BIT, stencil, completedSerial);
    treeTargets = treeResult == VK_SUCCESS;
    if (!treeTargets) {
        treePass.releaseTarget(UINT64_MAX);
        if (treeResult != VK_ERROR_FORMAT_NOT_SUPPORTED) {
            mainBuildings.releaseTarget(UINT64_MAX); layerBuildings.releaseTarget(UINT64_MAX);
            layerPath.shutdown(); fade.shutdown(UINT64_MAX); satellite.releaseTarget(); path.shutdown(); destroyImage(); return treeResult;
        }
    }
    pipelines = true;
    return VK_SUCCESS;
}
void VulkanMapPass::destroyImage() {
    if (depth.view) api.vkDestroyImageView(device, depth.view, nullptr);
    if (depth.image) vmaDestroyImage(storage.handle(), depth.image, depth.allocation);
    depth = {};
}
// Callers (target, retireSwapchain, shutdown) run after every reader's fence was observed or the device was lost, so the
// fade layer's last use has completed: it is destroyed without a serial gate (UINT64_MAX).
void VulkanMapPass::releaseTarget() {
    if (pipelines) {
        path.shutdown(); layerPath.shutdown(); fade.shutdown(UINT64_MAX); satellite.releaseTarget();
        mainBuildings.releaseTarget(UINT64_MAX); layerBuildings.releaseTarget(UINT64_MAX);   // same fence argument as fade
        treePass.releaseTarget(UINT64_MAX);
    }
    pipelines = false; buildingTargets = false; treeTargets = false;
    if (device) destroyImage();
}
// Purpose: admit one immutable path; a duplicate or already-published id is answered, not re-copied.
// Invocation: JNI mapOffer on the render owner. Contract: malformed geometry returns -1 (Java marks it
// failed, never retried); back-pressure returns 0 so Java retries next frame.
int VulkanMapPass::offer(uint64_t tile, uint64_t id, VulkanFlatGeometry geometry, bool triangles) {
    const size_t size = geometry.vertices.size() + geometry.indices.size();
    return admit(tile, id, size, VulkanResourceQueue::Kind::Path, [&] { return queue->offer(id, std::move(geometry), triangles); });
}
// Step 7b: a tile's building mesh joins the same residency as its paths (evicted, protected and trimmed with the tile).
int VulkanMapPass::offerBuildings(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes, bool terrain) {
    const size_t size = bytes.size();
    return admit(tile, id, size, VulkanResourceQueue::Kind::Building, [&] { return queue->offerBuilding(id, std::move(bytes), terrain); });
}
// Step 7d: a tree mesh (shared library model; caller's shared tile key) or a tile group's instances join the same residency.
int VulkanMapPass::offerTreeMesh(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes, const std::vector<uint8_t>& atlas) {
    const size_t size = bytes.size();
    const int answer = admit(tile, id, size, VulkanResourceQueue::Kind::TreeMesh,
                             [&] { return queue->offerTree(id, std::move(bytes), VulkanResourceQueue::Kind::TreeMesh); });
    if (answer == 1 && !atlas.empty() && !treeTextures.count(id)) {
        const uint64_t texture = treePass.texture(atlas);   // 0 = untextured (no ASTC / invalid file / Vulkan failure), as GLES
        if (texture) treeTextures.emplace(id, texture);
    }
    return answer;
}
int VulkanMapPass::offerTreeInstances(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes) {
    const size_t size = bytes.size();
    return admit(tile, id, size, VulkanResourceQueue::Kind::TreeInstances,
                 [&] { return queue->offerTree(id, std::move(bytes), VulkanResourceQueue::Kind::TreeInstances); });
}
// A tree mesh id leaving residency drops its atlas reference (freed by VulkanTreePass::collect after the last reader's fence).
void VulkanMapPass::releaseTreeTexture(uint64_t id) noexcept {
    auto found = treeTextures.find(id);
    if (found == treeTextures.end()) return;
    treePass.releaseTexture(found->second);
    treeTextures.erase(found);
}
int VulkanMapPass::admit(uint64_t tile, uint64_t id, size_t size, VulkanResourceQueue::Kind kind, const std::function<bool()>& queueOffer) {
    if (!queue || !id || !tile) return 0;
    // Step 7b: an id already held as the other kind is a caller error (separate id spaces), answered "rejected" before the
    // duplicate shortcut below could answer it as already resident.
    if (!queue->sameKind(id, kind)) { ++rejected; return -1; }
    // find, never operator[] (LWG 2469: [] inserts): a tile enters residency only when one of its paths is admitted, like
    // MapLibre TileCache::add, which never caches a tile with nothing renderable. (Refused/rejected offers used to leave
    // empty phantom tiles that were then "evicted" first — host trace evicted=20,10, 2026-12-09.)
    auto known = tiles.find(tile);
    if (known != tiles.end()) stamp(known->second);
    auto state = queue->state(id);
    if (state == VulkanResourceQueue::State::Published) { events.push_back(static_cast<int64_t>(id)); return 1; }
    if (state == VulkanResourceQueue::State::Queued || state == VulkanResourceQueue::State::Filling) return 1;
    // Make room inside the native cache first (MapLibre TileCache::setSize analogue): only unprotected whole tiles go.
    auto over = [&] { return residentBytes + size > budget.cacheBytes || pathTile.size() + 1 > budget.maxPaths; };
    while (over() && evictOne()) {}
    if (over()) ++overBudget;   // everything left is needed now: admit if the queue still can, never evict a needed tile
    dropPath(id);   // stale record of a path the queue already forgot (failed/cancelled before its event was read)
    // Two-phase commit (Codex review 1; Abrahams; [unord.req.except], [container.reqmts]): record the path first — each
    // single-element insert/push_back either succeeds or has no effect — then the queue's own transactional admission.
    // Refusal or any exception undoes the records with erase/pop_back, which never throw: no admitted path is untracked
    // and no tracked path is unadmitted. Nothing that can throw runs after a successful admission.
    auto placed = tiles.try_emplace(tile);
    TileEntry& entry = placed.first->second;
    bool pushed = false, recorded = false, watched = false;
    auto undo = [&]() noexcept {
        if (watched) watching.pop_back();
        if (recorded) pathTile.erase(id);
        if (pushed) entry.paths.pop_back();
        if (placed.second) tiles.erase(tile);
    };
    bool admitted = false;
    try {
        entry.paths.push_back(id); pushed = true;
        pathTile.emplace(id, std::make_pair(tile, size)); recorded = true;
        if (std::find(watching.begin(), watching.end(), id) == watching.end()) { watching.push_back(id); watched = true; }
        admitted = queueOffer();
    } catch (const std::invalid_argument&) { undo(); ++rejected; return -1; }
    catch (...) { undo(); throw; }
    if (!admitted) { undo(); ++refused; return 0; }
    stamp(entry); residentBytes += size; ++offered;
    return 1;
}
void VulkanMapPass::retire(const std::vector<uint64_t>& ids) {
    if (!queue) return;
    for (uint64_t id : ids) {
        queue->retire(id);   // may throw (records garbage): earlier ids are complete, this one and later ones untouched
        watching.erase(std::remove(watching.begin(), watching.end(), id), watching.end());
        dropPath(id);
    }
}
// Purpose: forget one path's residency record (tile membership + bytes). A tile emptied this way leaves residency WITHOUT
// an eviction report: its paths left through Java's own retire or a failure event Java already receives. Never throws
// (vector erase of integers, unordered_map erase with the std::hash<uint64_t> key).
void VulkanMapPass::dropPath(uint64_t id) noexcept {
    releaseTreeTexture(id);   // Step 7d: no-op unless id is a textured tree mesh
    auto found = pathTile.find(id);
    if (found == pathTile.end()) return;
    auto tile = tiles.find(found->second.first);
    if (tile != tiles.end()) {
        auto& paths = tile->second.paths;
        paths.erase(std::remove(paths.begin(), paths.end(), id), paths.end());
        if (paths.empty()) tiles.erase(tile);
    }
    residentBytes -= found->second.second;
    pathTile.erase(found);
}
// Evict one whole tile: queued paths are dropped now, a filling one is cancelled, published ones are freed only after their
// last submit fence (VulkanResourceQueue::retire). The tile key is reported so Java forgets it and re-offers if needed again.
void VulkanMapPass::dropTile(uint64_t key) {
    auto found = tiles.find(key);
    if (found == tiles.end()) return;
    evicted.reserve(evicted.size() + 1);   // the only allocation, before any change: the report below cannot throw
    auto& paths = found->second.paths;
    try {
        // Back to front: queue->retire may throw; every id before it is then fully retired and forgotten, the rest stay
        // tracked, so records never diverge from the queue.
        while (!paths.empty()) {
            uint64_t id = paths.back();
            queue->retire(id);
            releaseTreeTexture(id);
            watching.erase(std::remove(watching.begin(), watching.end(), id), watching.end());
            auto record = pathTile.find(id);
            if (record != pathTile.end()) { residentBytes -= record->second.second; pathTile.erase(record); }
            paths.pop_back();
        }
    } catch (...) { evicted.push_back(static_cast<int64_t>(key)); throw; }   // Java re-plans the tile; survivors answer +id
    tiles.erase(found);
    evicted.push_back(static_cast<int64_t>(key));
}
bool VulkanMapPass::evictOne() {
    // Least recently touched by the per-touch sequence number (unique ranks, no ties — MapLibre's ordered key list).
    uint64_t victim = 0, oldest = UINT64_MAX;
    for (const auto& [key, t] : tiles)
        if (!protectedTile(t) && t.order < oldest) { oldest = t.order; victim = key; }
    if (!victim) return false;
    dropTile(victim); ++evictedTiles;
    return true;
}
size_t VulkanMapPass::trim() {
    size_t count = 0;
    while (evictOne()) ++count;
    return count;
}
void VulkanMapPass::beginFrame() {
    ++frameNo;
    if (!queue) return;
    // Codex F4: a tile not needed this frame or the previous one whose upload is still incomplete is obsolete work.
    std::vector<uint64_t> stale;
    for (const auto& [key, t] : tiles) {
        if (protectedTile(t)) continue;
        for (uint64_t id : t.paths)
            if (queue->state(id) != VulkanResourceQueue::State::Published) { stale.push_back(key); break; }
    }
    for (uint64_t key : stale) { dropTile(key); ++staleTiles; }
}
void VulkanMapPass::touch(uint64_t tile) {
    auto found = tiles.find(tile);
    if (found != tiles.end()) stamp(found->second);
}
std::vector<int64_t> VulkanMapPass::takeEvicted() { std::vector<int64_t> out; out.swap(evicted); return out; }
int VulkanMapPass::pending() {
    int bits = (publishedSince ? 1 : 0) | (watching.empty() ? 0 : 2);
    publishedSince = false;
    return bits;
}
void VulkanMapPass::frame(float p, float b, uint32_t clear, std::vector<VulkanMapDraw> list, uint64_t budgetNs) {
    pitch = p; bearing = b; background = clear; draws = std::move(list); uploadBudgetNs = budgetNs;
    layerKind = VulkanMapLayerNone; layerDraws.clear(); composites.clear();
    satellite.frame({});   // Satellite quads are per frame too (satFrame after this call)
    buildingDraws.clear(); layerBuildingDraws.clear();   // Step 7b: buildings() after this call
    treeDraws.clear(); layerTreeDraws.clear();           // Step 7d: trees() after this call
}
void VulkanMapPass::buildings(std::vector<VulkanMapBuildingDraw> main, std::vector<VulkanMapBuildingDraw> layer, DaVinciLighting light) {
    buildingDraws = std::move(main); layerBuildingDraws = std::move(layer); lighting = light;
}
void VulkanMapPass::trees(std::vector<VulkanMapTreeDraw> main, std::vector<VulkanMapTreeDraw> layer) {
    for (const auto* list : {&main, &layer})
        for (size_t i = 1; i < list->size(); ++i)
            if ((*list)[i].before < (*list)[i - 1].before) throw std::invalid_argument("map_tree_order");
    treeDraws = std::move(main); layerTreeDraws = std::move(layer);
}
// Step 7b: every building pass that draws this frame first publishes its lighting into the frame slot (VulkanBuildingPass
// contract: prepareFrame + encodeUploads before any draw), so a put-off frame has recorded nothing; then Satellite uploads and
// the passes' one-time sky-cube uploads are recorded. Result boundary (Codex review 2026-12-10; Vulkan fundamentals: success
// codes are non-negative, VK_NOT_READY = "not yet completed"): VK_NOT_READY is returned for the caller to put the frame off;
// every other non-success comes back unchanged for the caller's failure handling. Requested buildings are never skipped:
// a target without a depth+stencil format (S8 only) cannot draw them and answers VK_ERROR_FORMAT_NOT_SUPPORTED.
VkResult VulkanMapPass::encodeUploads(VkCommandBuffer command, uint32_t slot) {
    recordSlot = slot; mainBuildingsPrepared = layerBuildingsPrepared = false;
    const bool wantMain = !buildingDraws.empty(), wantLayer = layerKind != VulkanMapLayerNone && !layerBuildingDraws.empty();
    // Step 7d: requested trees are never dropped silently either (same answers as the buildings).
    const bool wantTrees = !treeDraws.empty() || (layerKind != VulkanMapLayerNone && !layerTreeDraws.empty());
    if (wantTrees) {
        if (!queue || !pipelines) return VK_ERROR_INITIALIZATION_FAILED;
        if (!treeTargets) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if (wantMain || wantLayer) {
        if (!queue || !pipelines) return VK_ERROR_INITIALIZATION_FAILED;
        if (!buildingTargets) return VK_ERROR_FORMAT_NOT_SUPPORTED;
        auto prepare = [&](VulkanBuildingPass& pass) {
            VkResult result = pass.prepareFrame(slot, completedSerial, lighting);
            if (result == VK_NOT_READY) ++buildingDeferred;
            return result;
        };
        VkResult result = wantMain ? prepare(mainBuildings) : VK_SUCCESS;
        if (result == VK_SUCCESS && wantLayer) result = prepare(layerBuildings);
        if (result != VK_SUCCESS) return result;
        mainBuildingsPrepared = wantMain; layerBuildingsPrepared = wantLayer;
    }
    satellite.encodeUploads(command);
    if (treePass.initialized()) treePass.encodeUploads(command);   // Step 7d: new tree atlases (staging -> image)
    if (mainBuildingsPrepared) mainBuildings.encodeUploads(command);
    if (layerBuildingsPrepared) layerBuildings.encodeUploads(command);
    return VK_SUCCESS;
}
void VulkanMapPass::discardRecording() {
    mainBuildings.discardRecording(); layerBuildings.discardRecording(); treePass.discardRecording();
    mainBuildingsPrepared = layerBuildingsPrepared = false;
}
// Step 7b/7d: GLES drawBuildingPass order — after every flat draw of the pass, in the planner's order; only Published resources.
// Each tree draw goes right before the building draw it names (GLES drawTileTrees then drawBuildings per tile), the rest after.
void VulkanMapPass::record3d(VkCommandBuffer command, VulkanBuildingPass& pass, bool buildingsPrepared,
        const std::vector<VulkanMapBuildingDraw>& buildingList, const std::vector<VulkanMapTreeDraw>& treeList, uint32_t treeSlot,
        uint32_t width, uint32_t height, uint32_t logicalWidth, uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform) {
    size_t nextTree = 0;
    auto treesBefore = [&](size_t limit) {
        for (; nextTree < treeList.size() && treeList[nextTree].before <= limit; ++nextTree) {
            const auto& d = treeList[nextTree];
            auto mesh = queue->treeBinding(d.mesh, VulkanResourceQueue::Kind::TreeMesh);
            auto instances = queue->treeBinding(d.instances, VulkanResourceQueue::Kind::TreeInstances);
            if (!treeTargets || !mesh || !instances) { ++treeMissing; continue; }
            uint64_t texture = 0;
            if (d.textured) { auto found = treeTextures.find(d.mesh); if (found != treeTextures.end()) texture = found->second; }
            try {
                auto push = make_tree_push(static_cast<int>(logicalWidth), static_cast<int>(logicalHeight), pitch, bearing,
                                           d.tx, d.ty, d.unit, d.lift, d.heightMode, d.ambient, d.sun, transform);
                treePass.draw(command, treeSlot, width, height, *mesh, *instances, texture, push);
                used.push_back(d.mesh); used.push_back(d.instances); ++treeDrawn;
            } catch (const std::invalid_argument&) { ++invalid; }
        }
    };
    for (size_t k = 0; k < buildingList.size(); ++k) {
        treesBefore(k);
        if (!buildingsPrepared) continue;
        const auto& d = buildingList[k];
        auto resource = queue->buildingBinding(d.id);
        if (!resource) { ++buildingMissing; continue; }
        try {
            auto push = make_building_push(static_cast<int>(logicalWidth), static_cast<int>(logicalHeight), pitch, bearing,
                                           d.tx, d.ty, d.unit, d.lift, resource->mesh->terrain, transform);
            push.aoRadius = d.aoRadius;
            pass.draw(command, recordSlot, width, height, resource->binding, *resource->mesh, push, d.palette);
            used.push_back(d.id); ++buildingDrawn;
        } catch (const std::invalid_argument&) { ++invalid; }
    }
    treesBefore(SIZE_MAX);
}
void VulkanMapPass::fades(int kind, std::vector<VulkanMapDraw> layer, std::vector<VulkanMapComposite> blends) {
    if (kind < VulkanMapLayerNone || kind > VulkanMapLayerOutgoing) throw std::invalid_argument("map_fade_layer_kind");
    layerKind = kind; layerDraws = std::move(layer); composites = std::move(blends);
}
// Purpose: adopt completed fills, start one new fill batch (up to fillBytes), and report each watched id once.
// Invocation: start of every render-owner draw, after the current frame slot's fence was observed.
void VulkanMapPass::pump() {
    if (!queue) return;
    satellite.collect(completedSerial);   // free removed textures / used staging whose last submit finished
    mainBuildings.collect(completedSerial); layerBuildings.collect(completedSerial);   // Step 7b: sky-cube staging
    treePass.collect(completedSerial);   // Step 7d: atlas staging after its upload fence, released atlases after their last reader
    queue->pump(completedSerial, uploadBudgetNs);
    for (size_t i = 0; i < watching.size();) {
        auto state = queue->state(watching[i]);
        if (state == VulkanResourceQueue::State::Published) { events.push_back(static_cast<int64_t>(watching[i])); publishedSince = true; }
        else if (state == VulkanResourceQueue::State::Missing || state == VulkanResourceQueue::State::Retired) {
            events.push_back(-static_cast<int64_t>(watching[i]));
            dropPath(watching[i]);   // failed/cancelled: its bytes no longer count against the native cache
        }
        else { ++i; continue; }
        watching[i] = watching.back(); watching.pop_back();
    }
}
// Purpose: record the planner's ordered list with only Published bindings.
// Invocation: inside the swapchain render pass (colour + stencil). Contract: a missing binding or
// invalid placement skips that draw and is counted; it never records an unpublished range.
void VulkanMapPass::encode(VkCommandBuffer command, uint32_t width, uint32_t height, uint32_t logicalWidth,
        uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform) {
    if (!layerRecorded) used.clear();   // encodeLayer of this frame already started the used list
    layerRecorded = false;
    if (!queue || !pipelines) return;
    ++frames;
    // Satellite mode: the raster quads (GLES SatelliteTiles.draw, opaque, before anything else; Map mode sends none).
    satellite.draw(command, width, height, logicalWidth, logicalHeight, transform, pitch, bearing);
    recordDraws(command, draws, path, width, height, logicalWidth, logicalHeight, transform);
    if (mainBuildingsPrepared || !treeDraws.empty())
        record3d(command, mainBuildings, mainBuildingsPrepared, buildingDraws, treeDraws, 0, width, height, logicalWidth,
                 logicalHeight, transform);
}
// One ordered list into the given pass. Id 0 = a tile's ground cover (GLES groundTile); other ids need a Published binding.
void VulkanMapPass::recordDraws(VkCommandBuffer command, const std::vector<VulkanMapDraw>& list, VulkanPathPass& pass,
        uint32_t width, uint32_t height, uint32_t logicalWidth, uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform) {
    for (const auto& d : list) {
        std::optional<VulkanPathBinding> binding;
        if (d.id) { binding = queue->binding(d.id); if (!binding) { ++missing; continue; } }
        try {
            auto push = make_path_push(logicalWidth, logicalHeight, pitch, bearing, d.tx, d.ty, d.unit, d.clip,
                                       d.radius, d.colour, d.stripe, transform);
            if (!d.id) { pass.drawCover(command, width, height, push); continue; }
            pass.draw(command, width, height, *binding, push);
            used.push_back(d.id); ++drawn;
        } catch (const std::invalid_argument&) { ++invalid; }
    }
}
// Purpose: GLES beginLayer (transparent; tile fades) or drawOutgoingScene (opaque ground; whole-scene fade) .. endLayer.
// Invocation: render owner, before the swapchain render pass. Contract: the layer's draws count as used by this submission.
void VulkanMapPass::encodeLayer(VkCommandBuffer command, uint32_t width, uint32_t height, uint32_t logicalWidth,
        uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform) {
    used.clear(); layerRecorded = true; layerPainted = false;
    if (!queue || !pipelines || layerKind == VulkanMapLayerNone) return;
    VkClearColorValue clear{};   // transparent: only pixels a fading tile paints are blended back
    if (layerKind == VulkanMapLayerOutgoing)   // GLES begin(): the opaque land colour, then the old scene on top
        clear = {{((background >> 16) & 255) / 255.f, ((background >> 8) & 255) / 255.f, (background & 255) / 255.f, 1.f}};
    fade.begin(command, completedSerial, clear);
    recordDraws(command, layerDraws, layerPath, width, height, logicalWidth, logicalHeight, transform);
    if (layerBuildingsPrepared || !layerTreeDraws.empty())   // NativeGpuRenderer.drawOutgoingScene (MODE_3D): drawBuildingPass
        record3d(command, layerBuildings, layerBuildingsPrepared, layerBuildingDraws, layerTreeDraws, 1, width, height,
                 logicalWidth, logicalHeight, transform);
    fade.end(command);
    layerPainted = true; fadeUsed = true; ++fadeLayers;
}
// Purpose: GLES composite() for every blend of this frame, inside the swapchain render pass after encode.
void VulkanMapPass::composite(VkCommandBuffer command, VkFramebuffer destination, uint32_t width, uint32_t height,
        uint32_t logicalWidth, uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform) {
    if (!layerPainted) { if (!composites.empty()) ++fadeSkipped; return; }
    layerPainted = false;
    for (const auto& c : composites) {
        VkRect2D scissor{};
        if (!fadeScissor(c, width, height, logicalWidth, logicalHeight, transform, scissor)) continue;
        fade.composite(command, destination, c.alpha, scissor); ++fadeComposites;
    }
}
// Purpose: the GLES composite() scissor. Tile blends: the clip rectangle's screen bounds (bottom-left origin) under the
// pitched/rotated camera (TileGpuRenderer::projectedBounds; whole screen if a corner is at/behind the camera), padded by one
// pixel and clamped; the outgoing scene: the whole screen. Then GL bottom-left pixels -> the physical framebuffer: the same
// clip-space pre-rotation orient_flat_push applies to the camera, run on the rectangle's corners, then the shader's Y flip.
// False = nothing to blend.
bool VulkanMapPass::fadeScissor(const VulkanMapComposite& c, uint32_t width, uint32_t height, uint32_t logicalWidth,
        uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform, VkRect2D& out) const {
    if (!width || !height || !logicalWidth || !logicalHeight) return false;
    const float lw = static_cast<float>(logicalWidth), lh = static_cast<float>(logicalHeight);
    int sx = 0, sy = 0, ex = static_cast<int>(logicalWidth), ey = static_cast<int>(logicalHeight);
    if (!c.full) {
        if (!std::isfinite(c.tx) || !std::isfinite(c.ty) || !std::isfinite(c.unit)) return false;
        for (float v : c.clip) if (!std::isfinite(v)) return false;
        float x0 = c.tx + c.clip[0] * c.unit, x1 = c.tx + c.clip[2] * c.unit;
        float y0 = lh - c.ty + c.clip[1] * c.unit, y1 = lh - c.ty + c.clip[3] * c.unit;
        if (pitch != 0.f || bearing != 0.f) {
            auto camera = build_map_camera(static_cast<int>(logicalWidth), static_cast<int>(logicalHeight), pitch, bearing);
            const float* m = camera.ndc.data();
            float mnx = 1e30f, mny = 1e30f, mxx = -1e30f, mxy = -1e30f;
            bool behind = false;
            for (int i = 0; i < 4; ++i) {
                const float u = (i & 1) ? c.clip[2] : c.clip[0], v = (i & 2) ? c.clip[3] : c.clip[1];
                const float nx = u * 2 * c.unit / lw + 2 * c.tx / lw - 1, ny = v * 2 * c.unit / lh + 1 - 2 * c.ty / lh;
                const float cx = m[0] * nx + m[4] * ny + m[12], cy = m[1] * nx + m[5] * ny + m[13], cw = m[3] * nx + m[7] * ny + m[15];
                if (cw <= 1e-4f) { behind = true; break; }
                const float px = (cx / cw * 0.5f + 0.5f) * lw, py = (cy / cw * 0.5f + 0.5f) * lh;
                mnx = std::min(mnx, px); mxx = std::max(mxx, px); mny = std::min(mny, py); mxy = std::max(mxy, py);
            }
            if (behind) { x0 = 0; y0 = 0; x1 = lw; y1 = lh; } else { x0 = mnx; y0 = mny; x1 = mxx; y1 = mxy; }
        }
        sx = std::max(0, static_cast<int>(std::floor(std::min(x0, x1))) - 1);
        sy = std::max(0, static_cast<int>(std::floor(std::min(y0, y1))) - 1);
        ex = std::min(static_cast<int>(logicalWidth), static_cast<int>(std::ceil(std::max(x0, x1))) + 1);
        ey = std::min(static_cast<int>(logicalHeight), static_cast<int>(std::ceil(std::max(y0, y1))) + 1);
        if (ex <= sx || ey <= sy) return false;
    }
    float px[2], py[2];
    for (int k = 0; k < 2; ++k) {
        VulkanFlatPush probe{};
        probe.camera[0] = 2.f * static_cast<float>(k ? ex : sx) / lw - 1.f;
        probe.camera[1] = 2.f * static_cast<float>(k ? ey : sy) / lh - 1.f;
        probe = orient_flat_push(probe, transform);
        px[k] = (probe.camera[0] + 1.f) * 0.5f * static_cast<float>(width);
        py[k] = (1.f - probe.camera[1]) * 0.5f * static_cast<float>(height);
    }
    long x = std::lround(std::min(px[0], px[1])), y = std::lround(std::min(py[0], py[1]));
    long r = std::lround(std::max(px[0], px[1])), b = std::lround(std::max(py[0], py[1]));
    x = std::clamp(x, 0L, static_cast<long>(width)); r = std::clamp(r, 0L, static_cast<long>(width));
    y = std::clamp(y, 0L, static_cast<long>(height)); b = std::clamp(b, 0L, static_cast<long>(height));
    if (r <= x || b <= y) return false;
    out = {{static_cast<int32_t>(x), static_cast<int32_t>(y)}, {static_cast<uint32_t>(r - x), static_cast<uint32_t>(b - y)}};
    return true;
}
void VulkanMapPass::submitted(uint64_t serial) {
    satellite.submitted(serial);   // this submission's uploads (staging readers) and drawn textures
    // Step 7b: lighting slots / sky-cube uploads prepared for this submission (the slot recorded by encodeUploads).
    if (mainBuildingsPrepared) { mainBuildings.submitted(recordSlot, serial); mainBuildingsPrepared = false; }
    if (layerBuildingsPrepared) { layerBuildings.submitted(recordSlot, serial); layerBuildingsPrepared = false; }
    if (treePass.initialized()) treePass.submitted(serial);   // Step 7d: atlas uploads + atlases read by this submission
    if (!queue) return;
    for (uint64_t id : used) queue->submitted(id, serial);
    if (fadeUsed) { fade.submitted(serial); fadeUsed = false; }   // the layer's last reader, for its destruction gate
}
std::vector<int64_t> VulkanMapPass::takeEvents() { std::vector<int64_t> out; out.swap(events); return out; }
// Purpose: finite close; false retains allocator/queue until the writer and readers retire.
// Invocation: VulkanClearRenderer::shutdownLocked after retireSwapchain observed every fence.
bool VulkanMapPass::shutdown(bool deviceLost) {
    if (queue) {
        if (!queue->shutdown(completedSerial, deviceLost)) return false;
        queue.reset();
    }
    // Step 7b: lighting buffers, sky cubes and descriptors come from `storage`; their last reader's fence gates destruction
    // (false keeps them for a later retry, like the queue; a repeated shutdown of a released pass is a no-op).
    if (!mainBuildings.shutdown(completedSerial, deviceLost) || !layerBuildings.shutdown(completedSerial, deviceLost)) return false;
    if (!treePass.shutdown(completedSerial, deviceLost)) return false;   // Step 7d: atlases/sampler from `storage`
    treeTextures.clear();
    releaseTarget();
    satellite.shutdown();   // its images/staging come from `storage`: before the allocator goes
    if (device) storage.shutdown();
    device = VK_NULL_HANDLE; watching.clear(); draws.clear(); used.clear();
    tiles.clear(); pathTile.clear(); residentBytes = 0;
    return true;
}
std::string VulkanMapPass::stats() const {
    return "vk.map generation=" + std::to_string(generation) + " frames=" + std::to_string(frames) +
        " drawn=" + std::to_string(drawn) + " missing=" + std::to_string(missing) + " invalid=" + std::to_string(invalid) +
        " offered=" + std::to_string(offered) + " refused=" + std::to_string(refused) + " rejected=" + std::to_string(rejected) +
        " watching=" + std::to_string(watching.size()) + " stencil=" + std::to_string(stencil) +
        " tiles=" + std::to_string(tiles.size()) + " paths=" + std::to_string(pathTile.size()) + " resident_kb=" + std::to_string(residentBytes >> 10) +
        " evicted=" + std::to_string(evictedTiles) + " stale=" + std::to_string(staleTiles) + " over=" + std::to_string(overBudget) +
        " fade_layers=" + std::to_string(fadeLayers) + " fades=" + std::to_string(fadeComposites) + " fade_skipped=" + std::to_string(fadeSkipped) +
        " completed=" + std::to_string(completedSerial) + " physical_limit_mb=" + std::to_string(physicalLimit >> 20) +
        " bldg=" + std::to_string(buildingDrawn) + " bldg_missing=" + std::to_string(buildingMissing) +
        " bldg_deferred=" + std::to_string(buildingDeferred) + " bldg_targets=" + (buildingTargets ? "1" : "0") +
        " tree=" + std::to_string(treeDrawn) + " tree_missing=" + std::to_string(treeMissing) +
        " tree_tex=" + std::to_string(treeTextures.size()) + " tree_targets=" + (treeTargets ? "1" : "0") +
        " astc=" + (treePass.astc() ? "1" : "0");
}
std::string VulkanMapPass::queueStats() const { return queue ? queue->record() : std::string(); }
}
