#pragma once
// vk_renderer — the fresh Vulkan renderer of iOS Maps Core (slice 1, 2026-12-10). Owns instance/device/swapchain for one
// ANativeWindow and draws a SceneGeometry (stencil-winding fills + extruded lines) fitted to the screen.
// Kept from the old app as KNOWLEDGE (vulkan_clear.cpp / vulkan_flat_data.hpp, proven on emulator and phone): FIFO present,
// UNORM swapchain format, opaque composite alpha, Android pre-rotation (surface transform applied in the vertex shader,
// image extent swapped for 90/270), minImageCount + 1 images. Everything else is new and minimal.
// Threading: every method is called on the core's render thread only.
#include "camera.hpp"
#include "mesh.hpp"
#include "scene.hpp"
#include "label_gpu.hpp"
#include "tile_fade.hpp"
#include "draw_culling.hpp"
#include <android/native_window.h>
#include <volk.h>
#include <chrono>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace iosmaps::core {
class VkRenderer {
public:
    explicit VkRenderer(ANativeWindow* window,FadeTotals& fades);   // render-loop session owns cumulative fade counters
    ~VkRenderer();
    VkRenderer(const VkRenderer&) = delete;
    VkRenderer& operator=(const VkRenderer&) = delete;

    bool init(std::string& error);
    bool recreateSwapchain(std::string& error);
    // Purpose: keep immutable GPU tiles/atlas through Android Surface loss instead of reloading layer by layer.
    // Invocation: core's SurfaceHolder lifecycle, render thread only. Contract: idle before detaching, no retained
    // ANativeWindow ownership; attach checks the existing device/format. Verification: Actions HOME/resume uploads.
    bool detachSurface(std::string& error);
    bool attachSurface(ANativeWindow* window, std::string& error);
    bool hasSurface() const { return swapchain_ != VK_NULL_HANDLE; }
    bool fading() const { return tileFades_.active()||(labels_&&labels_->fading())||layerFades_[0].active()||layerFades_[1].active(); }
    void pauseFades() { clock_.pause(); }
    void setMarkingsVisible(bool visible) { markingsVisible_ = visible; }
    void setCamera(const CameraState& camera) { camera_=camera; }
    enum class Result { Presented, Retry, Recreate, Failed };
    const std::string& describe() const { return description_; }
    void setDensity(float density) { density_ = density > 0 ? density : 1.f; }   // pixels per point (Android dpi / 160)
    // True once after the first presented frame that carries a newly uploaded tile (core logs time since start).
    bool takeJustPresentedScene() { const bool v = justPresentedScene_; justPresentedScene_ = false; return v; }
    float logicalWidth() const { return static_cast<float>(logical_.width); }
    float logicalHeight() const { return static_cast<float>(logical_.height); }

    // Slice 3a: every tile of every layer has its own GPU geometry (charter rule 3: one vertex buffer per tile).
    struct TileId {
        std::uint8_t layer;   // 0 = base (style 1), 1 = roads (style 20), 2 = flat detail (style 58)
        TileKey key;
        std::uint64_t revision = 0;   // content generation; token-only renewal does not change it
        bool operator<(const TileId& o) const { return revision != o.revision ? revision < o.revision : layer != o.layer ? layer < o.layer : key < o.key; }
        bool operator==(const TileId& o) const { return revision == o.revision && layer == o.layer && key == o.key; }
    };
    // Build-once change (2026-12-10): copies the compact mesh (8-byte vertices, then chunk-local 16-bit indices) into ONE buffer
    // and frees the CPU copy (charter rule 1); `batches` are the mesh styled for `styleZoom`. The tile keeps its small
    // MeshStyle so later zooms are restyled without rebuilding or re-uploading geometry. Logs one "vk upload tile" line.
    bool uploadTile(const TileId& id, std::shared_ptr<TileMesh> mesh, int styleZoom, std::vector<DrawBatch> batches,
                    const char* source, std::string& error);
    bool hasTile(const TileId& id) const { return tiles_.count(id) != 0; }
    bool hasStyle(const TileId& id, int styleZoom) const;   // batches for exactly this style zoom exist
    std::shared_ptr<const MeshStyle> styleOf(const TileId& id) const;
    // Stores batches for another style zoom; ignored (false) when the tile is gone or was replaced by a different mesh.
    bool setStyle(const TileId& id, const MeshStyle* owner, int styleZoom, std::vector<DrawBatch> batches);
    std::size_t tileCount() const { return tiles_.size(); }
    std::size_t layerBytes(std::uint8_t layer) const { return layerBytes_[layer]; }
    // Called AFTER drawTiles: drops least recently drawn tiles while the count exceeds `keep` or a layer exceeds its byte
    // budget. Never a pinned dependency (including empty content), tile drawn this frame or uploaded in the last 2 frames; buffers are destroyed after
    // their fence. Returns what it dropped (core logs it).
    // Owner request 2026-12-14 (memory list item 1, OUR policy, not iOS): besides the count/budget, a tile whose centre is
    // more than kFarHalfScreens view half-sizes from the camera centre, or more than 2 levels from every level that layer
    // currently has pinned,
    // is "far" and dropped even under budget; each layer's byte limit is min(budget, max(4 MB, 3 x bytes drawn in the last
    // 2 frames)); candidates go farthest first. Dropped tiles reload from the built-tile disk cache, not the network.
    struct Evicted { TileId id; std::size_t bytes; bool far = false; };
    std::vector<Evicted> evict(std::size_t keep, const std::size_t budget[kMeshLayers]);
    // Purpose: Android onTrimMemory (memory list item 2). Invocation: render thread, while no frame is being recorded.
    // Contract: waits for the GPU, drops every tile (all=true, TRIM_MEMORY_BACKGROUND) or every tile not pinned by the last
    // view (all=false, TRIM_MEMORY_UI_HIDDEN), and releases the label atlas, glyph cache and label units. Logged by core.
    struct Trimmed { std::size_t tiles = 0, tileBytes = 0, atlasPages = 0, atlasBytes = 0, glyphs = 0; };
    Trimmed trimMemory(bool all);
    // Purpose: protect selected coverage including valid-empty tiles before byte-budget eviction.
    // Invocation: core sets the complete frame dependency set; verification: CI coverage/gesture checks.
    void pin(std::set<TileId> ids) { pinned_ = std::move(ids); }
    struct DrawItem {
        using Identity=TileId;
        TileId id;
        TileKey family,region; // joint selection identity and exact dyadic world clip
        float opacity=1;
        std::uint64_t paintStage=0;
        float transform[4];   // tile -> logical clip (camera.cpp tileTransform)
        bool clip;            // fallback ancestor: draw only inside `rect` (iOS fallback node for one missing tile)
        float rect[4];        // logical pixels x0, y0, x1, y1
    };
    struct FrameStats {
        std::size_t tiles = 0, batches = 0, vertices = 0;
        // Purpose: distinguish renderer wall waits from command-recording cost in the existing auto-uploaded summary.
        // Invocation: drawTiles -> core render summary. Contract: five disjoint steady-clock intervals, not GPU timestamps
        // or thread CPU time; fence, acquire/retirement, record, submit and present. No per-frame log or extra GPU wait.
        // Verification: Actions frame diagnostics and unchanged tour; reported maxima need not belong to one frame.
        std::array<double, 5> wallStages{};
        VkLabels::Stats labels;
        std::size_t footprints=0,solidTriangles=0;
        // Actual colour submissions, not decoded features or stencil masks; reported at the existing summary cadence.
        std::size_t detailSurfaces = 0, detailLanes = 0, detailCrosswalks = 0;
        // Map-pass command counts (labels count their own): issued vs identical repeats skipped.
        std::size_t pushes = 0, scissors = 0, commandsSkipped = 0;
    };
    // Areas tile by tile, then road casing and road fill, each pass stable-sorted by Apple order over all drawn tiles.
    // Each tile draws with its batches for `styleZoom`, or the nearest style zoom it has until the restyle arrives.
    Result drawTiles(const std::vector<DrawItem>& items, int styleZoom, std::uint32_t background, std::string& error,
                     double& cpuMs, FrameStats& stats,bool sceneChanged=true);

private:
    bool createSwapchain(std::string& error);
    void destroySwapchain();
    bool createPipelines(std::string& error);
    std::uint32_t memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const;
    void retire(VkBuffer buffer, VkDeviceMemory memory, std::uint64_t lastFrame);
    void destroyRetired(bool all);
    bool physicalScissor(const float rect[4], VkRect2D& out) const;

    ANativeWindow* window_;
    CameraState camera_;
    // Purpose: one acquired-frame clock and reusable draw scratch for both fade owners.
    // Invocation: render thread only. Contract: source geometry remains immutable; alpha-only frames
    // change pushes, not retained buffers. Session counters outlive this device. Actions verifies receipts.
    FrameClock clock_;FadeTotals& fades_;FadeTotals loggedFades_;
    TileFades<DrawItem> tileFades_;
    std::vector<DrawItem> paintItems_;
    // Owner-designed 0.5 s fades of [0] flat detail streets (layer 2) and [1] buildings (layer 3); the last drawn items of a
    // layer are kept so a fade-out can keep drawing them (re-placed for the current camera) after core stops sending them.
    std::array<LayerFade,2> layerFades_{};
    std::array<std::vector<DrawItem>,2> layerRetained_;
    std::array<bool,2> layerFadeWasActive_{};
    std::array<std::size_t,6> commandCounts_{}; // per-second: map pushes, scissors, skipped; label binds, pushes, skipped
    std::vector<VkLabels::Tile> textTiles_;
    struct Live;
    std::vector<Live> live_;
    std::vector<std::pair<const Live*,const DrawBatch*>> run_;
    std::vector<std::size_t> buildingSelection_; // render-owned scratch; grid order is restored before submission
    std::vector<TileId> solidDrawn_;
    CameraState layoutCamera_;
    bool labelRetry_=true,fadeWasActive_=false;
    bool markingsVisible_ = true; // render-owned display option; skips only style58 lane/crosswalk passes
    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    std::uint32_t queueFamily_ = 0;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkFormat colorFormat_ = VK_FORMAT_UNDEFINED, stencilFormat_ = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR colorSpace_ = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkSurfaceTransformFlagBitsKHR transform_ = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    VkExtent2D extent_{}, logical_{};
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    std::vector<VkImage> images_;
    std::vector<VkImageView> views_;
    std::vector<VkFramebuffer> framebuffers_;
    std::vector<VkSemaphore> rendered_;
    VkImage stencilImage_ = VK_NULL_HANDLE;
    VkDeviceMemory stencilMemory_ = VK_NULL_HANDLE;
    VkImageView stencilView_ = VK_NULL_HANDLE;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline stencilPipe_ = VK_NULL_HANDLE, coverPipe_ = VK_NULL_HANDLE, linePipe_ = VK_NULL_HANDLE,
               lineMaskPipe_ = VK_NULL_HANDLE,solidPipe_ = VK_NULL_HANDLE,fadeSurfacePipe_ = VK_NULL_HANDLE;
    std::unique_ptr<VkLabels> labels_;
    struct Frame { VkCommandPool pool = VK_NULL_HANDLE; VkCommandBuffer cmd = VK_NULL_HANDLE; VkSemaphore acquired = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; };
    Frame frames_[2];
    std::uint32_t frame_ = 0;
    struct GpuTile {
        VkBuffer buffer = VK_NULL_HANDLE;           // vertices at 0, indices at indexOffset
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize allocBytes = 0, indexOffset = 0;
        VkIndexType indexType = VK_INDEX_TYPE_UINT16;
        float quant[4] = {1, 1, 0, 0};              // mesh quantisation, folded into the tile transform per draw
        std::shared_ptr<const MeshStyle> style;     // per-feature table for restyling (small)
        std::vector<MeshChunk> chunks;             // immutable UInt16 index domains, shared by every style
        std::vector<MeshChunk> solidChunks;
        VkDeviceSize solidVertexOffset=0,solidIndexOffset=0;
        std::size_t solidIndexCount=0;
        float heightScale=1;
        std::map<int, std::shared_ptr<const PreparedBatches>> styled; // exact zoom; identical draws share bounds/index, at most4 keys
        std::size_t vertexCount = 0, indexCount = 0;
        std::uint64_t lastFrame = 0;                // frame number that last drew it (set at upload: protected 2 frames)
    };
    std::map<TileId, GpuTile> tiles_;
    std::set<TileId> pinned_;
    std::size_t layerBytes_[kMeshLayers] = {};      // independent base, roads and detail allocation budgets
    struct Retired { VkBuffer buffer; VkDeviceMemory memory; std::uint64_t lastFrame; };
    std::vector<Retired> retired_;
    std::uint64_t frameNumber_ = 0;       // frames submitted so far; frame N's fence is waited before frame N+2 records
    bool newTileSincePresent_ = false;
    bool retainedPresentation_ = false; // report actual reused resources only after their first new-surface presentation
    std::chrono::steady_clock::time_point lastPresentLog_{};
    bool justPresentedScene_ = false;
    // Purpose: locate in-app recording stalls without an external phone connection.
    // Invocation: every successfully presented drawTiles call, including fade-only frames.
    // Contract: render-thread-owned, constant storage; one auto-uploaded report per second of drawing.
    // Parts belong to the same worst record interval: setup, label preparation, map, label draw/end.
    // Verification: source parsing and interval-order checks; phone timing awaits an authorized build.
    std::array<double, 4> worstRecordParts_{};
    std::array<std::size_t, 2> worstBuildingWork_{}; // candidate/total batch counts from the same worst-record frame
    double worstRecordMs_ = 0;
    std::size_t recordSamples_ = 0;
    bool worstRecordLayout_ = false;
    std::chrono::steady_clock::time_point lastRecordReport_{};
    float density_ = 1.f;
    std::string description_;
};
}  // namespace iosmaps::core
