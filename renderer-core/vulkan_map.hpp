#pragma once
#include "vulkan_resource_queue.hpp"
#include "vulkan_path.hpp"
#include "vulkan_fade.hpp"
#include "vulkan_satellite.hpp"
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace iosmaps {
// Purpose: one ordered flat-map draw, already placed by the shared Java layer stack.
// Invocation: VulkanMapPlanner records one per MapFlatLayers sink call. Contract: tx/ty/unit and
// clip are the exact GLES drawPrepared/path() arguments (clip = left,1-bottom,right,1-top);
// stripe = (a,b,c,on) exactly as the GLES draw call; colour is straight ARGB.
// Verification: same make_path_push owner as the host path/GLES image matrix.
struct VulkanMapDraw {
    uint64_t id = 0;
    float tx = 0, ty = 0, unit = 1, radius = 0;
    float clip[4]{0,0,1,1};
    float stripe[4]{0,0,0,0};
    uint32_t colour = 0;
};

// Purpose: one fade blend, the GLES TileGpuRenderer::composite call (Step 6b, 2026-12-10).
// Invocation: VulkanMapPlanner, one per fading tile (alpha = FADE_EASE of its own clock) or one full-screen blend of the
// outgoing scene (alpha = 1 - FADE_EASE). Contract: tx/ty/unit/clip are the tile's drawPrepared placement; the blended
// area is GLES's: the tile clip projected through the camera (projectedBounds) padded by one pixel, or the whole screen.
// Verification: verify_vulkan_map fade cases against GLES.
struct VulkanMapComposite {
    float alpha = 0, tx = 0, ty = 0, unit = 1;
    float clip[4]{0,0,1,1};
    bool full = false;
};
// Purpose (Step 7b, 2026-12-10): one tile's raised-building draw = GLES NativeGpuRenderer.drawBuildingPass ->
// drawBuildings(id, tx, ty, unit, lift * rise, colours). Contract: id names a mesh admitted with offerBuildings (its
// layout says legacy or terrain); tx/ty/unit = the tile placement; lift = unit / metres / distance * rise; aoRadius = the
// tile's configureDaVinci AO radius (-1 = the frame lighting's); palette = per-material ARGB in the mesh's material order
// (terrain only; 0 = vertex colour; empty = vertex colours). Verification: map host check vs VulkanBuildingPass directly.
struct VulkanMapBuildingDraw {
    uint64_t id = 0;
    float tx = 0, ty = 0, unit = 1, lift = 0, aoRadius = -1;
    std::vector<uint32_t> palette;
};
// Purpose (Step 7d, 2026-12-10): one tree group draw = GLES NativeGpuRenderer.drawTileTrees -> drawTrees(mesh, instances, tx, ty,
// unit, unit / distance, textured, terrain, ambient, sun). Contract: mesh / instances name ids admitted with offerTreeMesh /
// offerTreeInstances; heightMode = GLES uTerrain (0 legacy clamp, 1 ground-relative, 2 absolute base); textured = the GLES
// `textured` argument (TESTAPP_TREE_TEXTURES), drawn textured only when the mesh's atlas became a texture; before = index of
// the building draw in the same frame list that this tree draw precedes (GLES draws a tile's trees right before that tile's
// buildings; >= list size = after every building). Lists must be ordered by `before`. Verification: map host check.
struct VulkanMapTreeDraw {
    uint64_t mesh = 0, instances = 0;
    float tx = 0, ty = 0, unit = 1, lift = 0, ambient = 0.62f, sun = 0.38f;
    int heightMode = 0;
    bool textured = false;
    uint32_t before = 0;
};

// Layer content for one frame: none, fading tiles on a transparent layer, or the outgoing scene on an opaque one.
enum : int { VulkanMapLayerNone = 0, VulkanMapLayerTiles = 1, VulkanMapLayerOutgoing = 2 };

// Purpose: native tile residency budget (moved from Java, user 2026-12-09 "move more of what Java did into the C++").
// Contract (MapLibre Native TilePyramid model: a retain set is never evicted, the rest is an LRU TileCache):
// cacheBytes / maxPaths must stay strictly below the queue's logicalBytes / entries (constructor rejects otherwise) so
// eviction normally starts before the queue refuses. The gap is headroom for retired paths still waiting for their fence,
// NOT a guarantee: when every tile is needed now, or retired bytes fill the gap, the queue still refuses and offer
// answers 0 (caller retries next frame). Tiles touched this frame or the previous one are protected.
// Defaults pair with VulkanQueueLimits{} (static_assert in vulkan_map.cpp); the app passes its own live-key values.
struct VulkanMapBudget {
    size_t cacheBytes = 160ull << 20;
    size_t maxPaths = 6144;
};

// Purpose: Step 6a full ordered 2D map on Vulkan — admission, publication, ordered stencil/direct
// drawing and fence-safe retirement for every flat map path the shared planner records.
// Invocation: VulkanClearRenderer map mode on its render owner, under the probe dispatch mutex.
// Contract: one VMA allocator (physical byte limit chosen by the caller), one bounded
// VulkanResourceQueue, one VulkanPathPass per render pass, one stencil image per swapchain extent.
// Only Published bindings are recorded; ids used by a frame are marked with the real submit serial;
// the caller reports observed fence serials. Java receives publication/failure events once.
// Residency is native (tile LRU + stale-incomplete drop + trim, reported as evicted tile keys); Java may still retire ids
// explicitly (mapRetire), the 6a planner leaves residency to this owner. Step 6b fades (2026-12-10): one VulkanFadeLayer per
// target, painted by encodeLayer before the swapchain pass and blended by composite inside it (GLES layer/composite).
// Paint and 3D are not part of it.
// Verification: host offscreen map-frame test with real fixture paths; Android pixels via CI.
class VulkanMapPass {
public:
    VulkanMapPass(uint64_t generation, VkDeviceSize physicalBytes, VulkanQueueLimits limits = {}, VulkanMapBudget budget = {});
    ~VulkanMapPass();
    VulkanMapPass(const VulkanMapPass&) = delete;
    VulkanMapPass& operator=(const VulkanMapPass&) = delete;
    // astc: the caller enabled textureCompressionASTC_LDR on `device` (Step 7d tree atlases; false = untextured trees).
    VkResult initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice device, bool astc = false);
    // Purpose: choose the first stencil format the device supports as an optimal-tiling attachment.
    // Contract: D24S8, then D32S8, then S8 (all accepted by VulkanPathPass); UNDEFINED if none.
    static VkFormat chooseStencil(VkPhysicalDevice physical);
    VkFormat stencilFormat() const { return stencil; }
    VkImageAspectFlags stencilAspect() const;
    // Per swapchain generation: stencil image + path pipelines for this render pass.
    VkResult target(VkRenderPass renderPass, uint32_t width, uint32_t height);
    VkImageView stencilView() const { return depth.view; }
    void releaseTarget();
    // 1 = queued/filling/published (+id event when published), 0 = back-pressure (retry next frame),
    // -1 = rejected by the canonical geometry validator (never admitted; caller marks the path failed).
    int offer(uint64_t tile, uint64_t id, VulkanFlatGeometry geometry, bool triangles);
    // Step 7b: admit one tile's building mesh (exact GLES addBuildings bytes, legacy or terrain layout) into the same
    // residency (tile LRU, protection, eviction) and answers as offer().
    int offerBuildings(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes, bool terrain);
    // Step 7b: this frame's building draws for the swapchain pass and for the fade layer (drawn there only when a layer
    // is painted), with one DaVinci lighting per frame (per-tile AO rides in each draw). Call after frame()/fades();
    // frame() clears both lists.
    void buildings(std::vector<VulkanMapBuildingDraw> main, std::vector<VulkanMapBuildingDraw> layer, DaVinciLighting light);
    // Step 7d trees: a library model mesh (TreeAssets.buildMesh bytes; atlas = TreeAssets.atlas .astc file, empty = none) and
    // a tile group's instance list join the same residency and answer as offer(). Shared meshes use one caller-chosen tile key.
    // The atlas becomes a texture on first admission (0 = untextured, the GLES treeTexture false branch) and is released when
    // the mesh id leaves (retire, eviction, failure).
    int offerTreeMesh(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes, const std::vector<uint8_t>& atlas);
    int offerTreeInstances(uint64_t tile, uint64_t id, std::vector<uint8_t> bytes);
    // This frame's tree draws (main pass, fade layer); call after frame(), which clears both. Throws invalid_argument when a
    // list is not ordered by `before`.
    void trees(std::vector<VulkanMapTreeDraw> main, std::vector<VulkanMapTreeDraw> layer);
    // Step 7b: the caller threw away a recorded command buffer before a successful submit (VulkanClearRenderer
    // end/submit failure): building uploads and lighting slots recorded into it are not consumed.
    void discardRecording();
    void retire(const std::vector<uint64_t>& ids);
    // Residency (native since 2026-12-09): beginFrame starts a planning frame and drops stale INCOMPLETE tiles (not touched
    // this frame or the previous one: their queued work is obsolete, Codex F4); touch marks a tile needed in this frame.
    // A full budget evicts least-recently-touched unprotected whole tiles (F2). Evicted tile keys are reported once.
    void beginFrame();
    void touch(uint64_t tile);
    // onTrimMemory (MapLibre TilePyramid::reduceMemoryUse = cache.clear(): only non-retained tiles): evict every unprotected
    // tile now through the same LRU path (keys reported by takeEvicted). Returns the number of tiles evicted.
    size_t trim();
    std::vector<int64_t> takeEvicted();
    // bit0: something published since the last call (a redraw can adopt it, F3); bit1: uploads still queued/filling.
    int pending();
    // background = straight ARGB clear colour the GLES map clears with (planner supplies it per frame).
    // uploadBudgetNs: what is left of this frame's upload time slice after the planner's offers (pump uses it).
    void frame(float pitch, float bearing, uint32_t background, std::vector<VulkanMapDraw> draws, uint64_t uploadBudgetNs = UINT64_MAX);
    // Step 6b fades for the frame set by frame() (which clears them): layer kind, the layer's ordered draws (id 0 = a tile's
    // ground cover, GLES groundTile) and the blends. Throws invalid_argument on an unknown kind.
    void fades(int layerKind, std::vector<VulkanMapDraw> layerDraws, std::vector<VulkanMapComposite> composites);
    uint32_t clearColour() const { return background; }
    void pump();
    // Finite host-verifier wait for the active fill (same hook as VulkanResourceQueue); the app only uses pump().
    void awaitPreparation(uint64_t waitNs) { if (queue) queue->awaitPreparation(waitNs); }
    void encode(VkCommandBuffer command, uint32_t width, uint32_t height, uint32_t logicalWidth,
                uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform);
    // Fades: encodeLayer records the layer pass BEFORE the swapchain render pass (GLES beginLayer..endLayer); composite
    // blends it INSIDE that pass after encode (GLES composite). Both are no-ops without a layer this frame.
    void encodeLayer(VkCommandBuffer command, uint32_t width, uint32_t height, uint32_t logicalWidth,
                     uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform);
    void composite(VkCommandBuffer command, VkFramebuffer destination, uint32_t width, uint32_t height, uint32_t logicalWidth,
                   uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform);
    // Step 9 Satellite mode (2026-12-10): the GLES SatelliteTiles textures and this frame's quads (VulkanSatellitePass, same
    // allocator). satFrame must follow frame(), which clears the previous frame's quads (a Map-mode frame draws none).
    // encodeUploads records new textures BEFORE the swapchain render pass and the fade layer; encode draws the quads first.
    uint64_t satUpload(uint64_t id, uint32_t width, uint32_t height, const uint8_t* rgb5551, size_t rgbBytes,
                       const uint8_t* rgba8, size_t rgbaBytes) {
        return satellite.upload(id, width, height, rgb5551, rgbBytes, rgba8, rgbaBytes);
    }
    void satRemove(uint64_t id) { satellite.remove(id); }
    void satFrame(std::vector<VulkanSatelliteDraw> list) { satellite.frame(std::move(list)); }
    // Outside any render pass, before encodeLayer: (Step 7b) each building pass that draws this frame first publishes its
    // lighting into frame slot `slot` (VulkanClearRenderer's frame slot); then Satellite texture uploads and the passes'
    // one-time sky-cube uploads are recorded. Requested buildings are never dropped silently (Codex review 2026-12-10):
    // VK_NOT_READY = a slot's previous reader is unobserved, nothing recorded, the caller puts the frame off (bldg_deferred);
    // any other non-success (no building pipelines, lighting/flush error) is returned unchanged. On any non-success the
    // caller must also call discardRecording.
    [[nodiscard]] VkResult encodeUploads(VkCommandBuffer command, uint32_t slot = 0);
    std::string satelliteStats() const { return satellite.stats(); }
    void submitted(uint64_t serial);
    void completed(uint64_t serial) { completedSerial = std::max(completedSerial, serial); }
    // +id = published (drawable), -id = failed/cancelled before publication.
    std::vector<int64_t> takeEvents();
    VkResult failure() const { return queue ? queue->failure() : VK_SUCCESS; }
    bool shutdown(bool deviceLost);
    // Two self-describing DiagLog records ("vk.map ..." and "vk.queue ..."), each below VulkanClearRenderer::record's
    // 480-char cap (2026-12-10: the joined record reached 489 after the 6b fade counters and lost its tail on the phone).
    std::string stats() const;
    std::string queueStats() const;
    // Step 7b: palette order of a building mesh offered here (any state; empty if unknown). GLES equivalent: buildingMaterials JNI.
    std::vector<uint64_t> buildingMaterials(uint64_t id) const { return queue ? queue->buildingMaterials(id) : std::vector<uint64_t>{}; }
private:
    struct Image { VkImage image = VK_NULL_HANDLE; VmaAllocation allocation = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; };
    // touched = planning frame (protection); order = per-touch sequence number, unique, so LRU never ties.
    struct TileEntry { std::vector<uint64_t> paths; uint64_t touched = 0, order = 0; };
    const uint64_t generation;
    const VkDeviceSize physicalLimit;
    VulkanQueueLimits limits;
    VulkanMapBudget budget;
    std::unordered_map<uint64_t, TileEntry> tiles;
    std::unordered_map<uint64_t, std::pair<uint64_t, size_t>> pathTile;   // path id -> (tile key, bytes)
    std::vector<int64_t> evicted;
    uint64_t frameNo = 1, touchSeq = 0;
    size_t residentBytes = 0;
    bool publishedSince = false;
    uint64_t evictedTiles = 0, staleTiles = 0, overBudget = 0;
    bool protectedTile(const TileEntry& t) const { return t.touched + 1 >= frameNo; }
    void stamp(TileEntry& t) { t.touched = frameNo; t.order = ++touchSeq; }
    bool evictOne();
    void dropTile(uint64_t key);
    void dropPath(uint64_t id) noexcept;
    VulkanMemory storage;
    std::unique_ptr<VulkanResourceQueue> queue;
    VulkanPathPass path;
    // Step 6b: one fade layer (GLES layerFbo_) + path pipelines for its render pass; created per swapchain target.
    VulkanFadeLayer fade;
    VulkanPathPass layerPath;
    VulkanSatellitePass satellite;   // Step 9: Satellite-mode raster (initialized with the allocator, pipeline per target)
    // Step 7b: building passes for the swapchain pass and the fade layer pass (render-pass compatibility, like path /
    // layerPath; Codex 2026-12-10). Each owns its two lighting slots and sky cube; both borrow the queue's published meshes.
    VulkanBuildingPass mainBuildings, layerBuildings;
    std::vector<VulkanMapBuildingDraw> buildingDraws, layerBuildingDraws;
    DaVinciLighting lighting;
    bool buildingTargets = false, mainBuildingsPrepared = false, layerBuildingsPrepared = false;
    uint32_t recordSlot = 0;
    uint64_t buildingDrawn = 0, buildingMissing = 0, buildingDeferred = 0;
    // Step 7d: one tree pass (atlases shared) with pipeline slot 0 = swapchain pass, 1 = fade layer pass.
    VulkanTreePass treePass;
    std::vector<VulkanMapTreeDraw> treeDraws, layerTreeDraws;
    std::unordered_map<uint64_t, uint64_t> treeTextures;   // tree mesh id -> VulkanTreePass texture handle (one reference)
    bool treeTargets = false;
    uint64_t treeDrawn = 0, treeMissing = 0;
    void releaseTreeTexture(uint64_t id) noexcept;
    // GLES drawBuildingPass order: each tree draw right before the building draw it names, then the rest after all buildings.
    void record3d(VkCommandBuffer command, VulkanBuildingPass& pass, bool buildingsPrepared,
                  const std::vector<VulkanMapBuildingDraw>& buildingList, const std::vector<VulkanMapTreeDraw>& treeList,
                  uint32_t treeSlot, uint32_t width, uint32_t height, uint32_t logicalWidth, uint32_t logicalHeight,
                  VkSurfaceTransformFlagBitsKHR transform);
    // Shared admission for paths, building meshes and tree resources: residency records first, then the queue's own offer.
    int admit(uint64_t tile, uint64_t id, size_t size, VulkanResourceQueue::Kind kind, const std::function<bool()>& queueOffer);
    int layerKind = VulkanMapLayerNone;
    std::vector<VulkanMapDraw> layerDraws;
    std::vector<VulkanMapComposite> composites;
    bool layerRecorded = false, layerPainted = false, fadeUsed = false;
    uint64_t fadeLayers = 0, fadeComposites = 0, fadeSkipped = 0;
    void recordDraws(VkCommandBuffer command, const std::vector<VulkanMapDraw>& list, VulkanPathPass& pass, uint32_t width,
                     uint32_t height, uint32_t logicalWidth, uint32_t logicalHeight, VkSurfaceTransformFlagBitsKHR transform);
    bool fadeScissor(const VulkanMapComposite& c, uint32_t width, uint32_t height, uint32_t logicalWidth, uint32_t logicalHeight,
                     VkSurfaceTransformFlagBitsKHR transform, VkRect2D& out) const;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable api{};
    VkFormat stencil = VK_FORMAT_UNDEFINED;
    Image depth;
    bool pipelines = false;
    float pitch = 0, bearing = 0;
    uint32_t background = 0xFFF9F5EDu;
    uint64_t uploadBudgetNs = UINT64_MAX;
    std::vector<VulkanMapDraw> draws;
    std::vector<uint64_t> used, watching;
    std::vector<int64_t> events;
    uint64_t completedSerial = 0, frames = 0, drawn = 0, missing = 0, invalid = 0, offered = 0, refused = 0, rejected = 0;
    void destroyImage();
};
}
