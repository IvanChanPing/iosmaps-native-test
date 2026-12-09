#include "vulkan_map.hpp"
#include <algorithm>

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
// Invocation: VulkanClearRenderer::initializeLocked after device creation. Contract: the physical limit is
// applied to EACH VMA heap separately (split=false); it does not yet bound all heaps together — that combined
// ceiling is open item S2 (VulkanMemory). Paths, cover and stencil share this allocator; failure leaves no queue.
VkResult VulkanMapPass::initialize(VkInstance instance, VkPhysicalDevice value, VkDevice logical) {
    if (device || !value || !logical) return VK_ERROR_INITIALIZATION_FAILED;
    stencil = chooseStencil(value);
    if (stencil == VK_FORMAT_UNDEFINED) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    // Per-heap limit (split=false): every path/cover buffer lands in the one host-visible heap, so a
    // per-heap share (limit/heapCount) would silently shrink the budget on multi-heap devices.
    VkResult result = storage.initialize(instance, value, logical, physicalLimit, false);
    if (result != VK_SUCCESS) return result;
    // Paths are ranges of shared 4MiB pages (VulkanMemory::usePages): no driver buffer per path. Refusal only
    // means dedicated buffers per path, visible as pages=0 in the vk.queue record.
    (void) storage.usePages(4ull << 20);
    physical = value; device = logical; volkLoadDeviceTable(&api, device);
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
    pipelines = true;
    return VK_SUCCESS;
}
void VulkanMapPass::destroyImage() {
    if (depth.view) api.vkDestroyImageView(device, depth.view, nullptr);
    if (depth.image) vmaDestroyImage(storage.handle(), depth.image, depth.allocation);
    depth = {};
}
void VulkanMapPass::releaseTarget() {
    if (pipelines) path.shutdown();
    pipelines = false;
    if (device) destroyImage();
}
// Purpose: admit one immutable path; a duplicate or already-published id is answered, not re-copied.
// Invocation: JNI mapOffer on the render owner. Contract: malformed geometry returns -1 (Java marks it
// failed, never retried); back-pressure returns 0 so Java retries next frame.
int VulkanMapPass::offer(uint64_t tile, uint64_t id, VulkanFlatGeometry geometry, bool triangles) {
    if (!queue || !id || !tile) return 0;
    // find, never operator[] (LWG 2469: [] inserts): a tile enters residency only when one of its paths is admitted, like
    // MapLibre TileCache::add, which never caches a tile with nothing renderable. (Refused/rejected offers used to leave
    // empty phantom tiles that were then "evicted" first — host trace evicted=20,10, 2026-12-09.)
    auto known = tiles.find(tile);
    if (known != tiles.end()) stamp(known->second);
    auto state = queue->state(id);
    if (state == VulkanResourceQueue::State::Published) { events.push_back(static_cast<int64_t>(id)); return 1; }
    if (state == VulkanResourceQueue::State::Queued || state == VulkanResourceQueue::State::Filling) return 1;
    // Make room inside the native cache first (MapLibre TileCache::setSize analogue): only unprotected whole tiles go.
    size_t size = geometry.vertices.size() + geometry.indices.size();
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
        admitted = queue->offer(id, std::move(geometry), triangles);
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
}
// Purpose: adopt completed fills, start one new fill batch (up to fillBytes), and report each watched id once.
// Invocation: start of every render-owner draw, after the current frame slot's fence was observed.
void VulkanMapPass::pump() {
    if (!queue) return;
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
    used.clear();
    if (!queue || !pipelines) return;
    ++frames;
    for (const auto& d : draws) {
        auto binding = queue->binding(d.id);
        if (!binding) { ++missing; continue; }
        try {
            auto push = make_path_push(logicalWidth, logicalHeight, pitch, bearing, d.tx, d.ty, d.unit, d.clip,
                                       d.radius, d.colour, d.stripe, transform);
            path.draw(command, width, height, *binding, push);
            used.push_back(d.id); ++drawn;
        } catch (const std::invalid_argument&) { ++invalid; }
    }
}
void VulkanMapPass::submitted(uint64_t serial) {
    if (!queue) return;
    for (uint64_t id : used) queue->submitted(id, serial);
}
std::vector<int64_t> VulkanMapPass::takeEvents() { std::vector<int64_t> out; out.swap(events); return out; }
// Purpose: finite close; false retains allocator/queue until the writer and readers retire.
// Invocation: VulkanClearRenderer::shutdownLocked after retireSwapchain observed every fence.
bool VulkanMapPass::shutdown(bool deviceLost) {
    if (queue) {
        if (!queue->shutdown(completedSerial, deviceLost)) return false;
        queue.reset();
    }
    releaseTarget();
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
        " completed=" + std::to_string(completedSerial) + " physical_limit_mb=" + std::to_string(physicalLimit >> 20) +
        (queue ? " " + queue->record() : std::string());
}
}
