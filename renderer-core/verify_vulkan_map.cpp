#include "verify_vulkan_path_common.hpp"
#include "vulkan_map.hpp"
#include <algorithm>
#include <cstdlib>

// Real standard-container allocation failures (Codex review 1), same hook as verify_vulkan_resource_queue.cpp: armed only
// on this main thread around one offer(); driver/VMA malloc and other threads are unaffected; disarmed before asserting.
thread_local long failAfter = -1;
void* operator new(std::size_t bytes) {
    if (failAfter >= 0) { if (failAfter-- == 0) throw std::bad_alloc(); }
    if (void* result = std::malloc(bytes ? bytes : 1)) return result;
    throw std::bad_alloc();
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

// Purpose: host GPU check of Build 2 Step 6a VulkanMapPass (the "Vulkan map" ordered flat pass).
// Invocation: verify_vulkan_map <real fixture dir> (step05-checks/real-flat: captured fill + road stroke).
// Contract: real llvmpipe Vulkan device + the unchanged production GLES TileGpuRenderer as the oracle,
// both drawing the SAME ordered list (fill via stencil winding, translucent stroke, opaque striped wide-index
// stroke). Checks: offer answers (queued / busy at the entry cap / rejected malformed), nothing recorded before
// publication, one +id event per published path, exact ordered pixels vs GLES across cameras/clips/offsets
// (only comparePath's source-proven edge-rounding allowance: fill and stroke external edges, colour from the
// GLES side of that edge within one pixel), a dropped draw is detected,
// a retired path stays allocated until its last submit serial is reported complete, finite shutdown.
// Verification: this file IS the check; it says nothing about Android/WSI (that is the emulator CI gate).
namespace {
struct MapScope {
    Target& target;
    VulkanMapPass& map;
    ~MapScope() {
        map.awaitPreparation(5'000'000'000);
        target.api.vkDeviceWaitIdle(target.device);
        if (target.pool) target.api.vkResetCommandPool(target.device, target.pool, 0);
        map.completed(target.submittedSerial);
        if (!map.shutdown(false)) std::cerr << "MAP_SHUTDOWN_DEFERRED\n";
    }
};
uint64_t field(const std::string& text, const std::string& key) {
    auto at = text.find(" " + key + "=");
    require(at != std::string::npos, "stats field missing");
    return std::stoull(text.substr(at + key.size() + 2));
}
struct Item { uint64_t vk, gl; bool stroke; uint32_t argb; float radius; float stripe[4]; };
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        std::string dir = argv[1];
        VulkanFlatGeometry fill{read(dir + "/fill.vertices"), {}, false, false};
        VulkanFlatGeometry stroke16{read(dir + "/stroke.vertices"), read(dir + "/stroke.indices16"), false, true};
        VulkanFlatGeometry stroke32{read(dir + "/stroke.vertices"), read(dir + "/stroke.indices32"), true, true};
        Target target; target.initialize(fill, true);
        GlesTarget gles(fill);
        uint64_t glStroke16 = gles.renderer->add(stroke16.vertices, stroke16.indices, false, true);
        uint64_t glStroke32 = gles.renderer->add(stroke32.vertices, stroke32.indices, true, true);
        VulkanQueueLimits limits; limits.jobs = 3; limits.entries = 4;   // 3 pending jobs: the 4th offer must be "busy"
        VulkanMapBudget budget; budget.cacheBytes = 32ull << 20; budget.maxPaths = 3;   // native cache sits inside the queue
        bool badBudget = false;
        try { VulkanMapPass unused(7, 64ull << 20, limits, VulkanMapBudget{limits.logicalBytes, 3}); }
        catch (const std::invalid_argument&) { badBudget = true; }
        require(badBudget, "cache budget not inside queue limits accepted");
        { VulkanMapPass defaults(7, 64ull << 20); }   // Codex review 2: public default budget + default queue limits are a valid pair
        VulkanMapPass map(7, 64ull << 20, limits, budget);
        MapScope scope{target, map};
        // Field lookups span both DiagLog records (map counters + its queue's record).
        auto allStats = [&map] { return map.stats() + " " + map.queueStats(); };
        check(map.initialize(target.instance, target.physical, target.device), "map_initialize");
        require(map.stencilFormat() == VK_FORMAT_D24_UNORM_S8_UINT, "host stencil choice differs from the target pass");
        check(map.target(target.renderPass, size, size), "map_target");

        require(map.offer(10, 1, fill, false) == 1 && map.offer(10, 2, stroke16, false) == 1 && map.offer(10, 3, stroke32, false) == 1,
                "map offers not queued");
        require(map.offer(10, 1, fill, false) == 1, "queued duplicate not answered");
        // Tile 10 is needed this frame: a full cache must NOT evict it; the 4th job is answered "busy" instead.
        require(map.offer(20, 4, stroke16, false) == 0, "pending-job cap not answered as busy");
        require(map.takeEvicted().empty() && field(allStats(), "over") >= 1, "protected tile evicted under pressure");
        VulkanFlatGeometry bad{{1, 2, 3}, {}, false, false};
        require(map.offer(20, 5, bad, false) == -1, "malformed geometry not rejected");

        const Item items[]{{1, gles.id, false, 0xff276fc0, 0, {0, 0, 0, 0}},
                           {2, glStroke16, true, 0x80ff0000, 1.5f / size, {0, 0, 0, 0}},
                           {3, glStroke32, true, 0xffffffff, 0.75f / size, {8.f, 0, 0, 1.f}}};
        // Both strokes are drawn in every compared frame (ordered and fade); their external edges may prove ties.
        const std::vector<EdgeStroke> edges{{&stroke16, items[1].radius}, {&stroke32, items[2].radius}};
        auto list = [&](const float* clip, float tx, size_t n) {
            std::vector<VulkanMapDraw> draws;
            for (size_t i = 0; i < n; ++i) {
                VulkanMapDraw d; d.id = items[i].vk; d.tx = tx; d.ty = size; d.unit = size; d.radius = items[i].radius;
                for (int k = 0; k < 4; ++k) { d.clip[k] = clip[k]; d.stripe[k] = items[i].stripe[k]; }
                d.colour = items[i].argb; draws.push_back(d);
            }
            return draws;
        };
        // GLES path(): direct = opaque && (stroke || triangles). The fill fixture is a stencil fan (triangles=false).
        auto glList = [&](const float* clip, float tx, size_t n) {
            return [&items, clip, tx, n](TileGpuRenderer& renderer, uint64_t) {
                for (size_t i = 0; i < n; ++i)
                    renderer.draw(items[i].gl, tx, size, size, clip, items[i].radius, items[i].argb, items[i].stripe,
                                  (items[i].argb >> 24) == 255 && items[i].stroke);
            };
        };
        auto record = [&](VkCommandBuffer command) {
            map.encode(command, size, size, size, size, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
        };
        uint64_t lastSerial = 0;
        auto submitted = [&](uint64_t serial) { map.submitted(serial); lastSerial = serial; };

        // Nothing is recorded before publication.
        const float full[4]{0, 0, 1, 1};
        auto flat0 = make_flat_push(size, size, 0, 0, 0, size, size, full, 0, 0xff276fc0);
        map.frame(0, 0, 0xfff9f5ed, list(full, 0, 3));
        auto blank = target.draw(flat0, record, {}, submitted);
        map.completed(target.completedSerial);
        require(field(allStats(), "drawn") == 0 && field(allStats(), "missing") == 3, "unpublished path recorded");
        require(blank == gles.draw(0, 0, 0, full, 0, [](TileGpuRenderer&, uint64_t) {}), "unpublished frame not background");

        std::vector<int64_t> events;
        for (int round = 0; round < 8 && events.size() < 3; ++round) {
            map.pump(); map.awaitPreparation(5'000'000'000);
            auto e = map.takeEvents(); events.insert(events.end(), e.begin(), e.end());
        }
        std::sort(events.begin(), events.end());
        require(events == std::vector<int64_t>({1, 2, 3}), "publication events");
        require(map.failure() == VK_SUCCESS, "map queue failure");
        require(map.offer(10, 1, fill, false) == 1 && map.takeEvents() == std::vector<int64_t>({1}), "published duplicate not answered");

        int cases = 0, failed = 0, negatives = 0, fullCases = 0; size_t partial = 0;
        for (auto angle : {std::array<float, 2>{0, 0}, std::array<float, 2>{0.6f, 0.45f}, std::array<float, 2>{0.9f, -1.2f}})
        for (auto clip : {std::array<float, 4>{0, 0, 1, 1}, std::array<float, 4>{0.25f, 0.25f, 0.75f, 0.75f}})
        for (float tx : {0.f, 16.f}) {
            auto flat = make_flat_push(size, size, angle[0], angle[1], tx, size, size, clip.data(), 0, 0xff276fc0);
            map.frame(angle[0], angle[1], 0xfff9f5ed, list(clip.data(), tx, 3));
            uint64_t before = field(allStats(), "drawn");
            auto actual = target.draw(flat, record, {}, submitted);
            map.completed(target.completedSerial); map.pump();
            require(field(allStats(), "drawn") == before + 3, "published draws not recorded");
            auto expected = gles.draw(angle[0], angle[1], tx, clip.data(), 0, glList(clip.data(), tx, 3));
            auto comparison = comparePath(actual, expected, fill, flat, target.subpixelBits, gles.subpixelBits, edges);
            partial += comparison.partial;
            if (comparison.hard) {
                ++failed;
                std::cout << "MAP_DIFFERENCE camera=" << angle[0] << ',' << angle[1] << " clip=" << clip[0] << " tx=" << tx
                          << " raw=" << comparison.raw << " partial=" << comparison.partial << " hard=" << comparison.hard << '\n';
                for (size_t i = 0, shown = 0; i < actual.size() && shown < 3; i += 4) if (std::memcmp(actual.data() + i, expected.data() + i, 4)) {
                    std::cout << "MAP_PIXEL x=" << (i / 4) % size << " y=" << (i / 4) / size;
                    for (int c = 0; c < 4; ++c) std::cout << " vk" << c << '=' << unsigned(actual[i + c]) << " gl" << c << '=' << unsigned(expected[i + c]);
                    std::cout << '\n'; ++shown;
                }
            }
            require(target.draw(flat, record, {}, submitted) == actual, "map repeated frame differs");
            map.completed(target.completedSerial);
            // Order/coverage negative control: drop the last draw; the full-clip frames must notice.
            map.frame(angle[0], angle[1], 0xfff9f5ed, list(clip.data(), tx, 2));
            auto dropped = target.draw(flat, record, {}, submitted);
            map.completed(target.completedSerial);
            // This negative control needs existence, not a census of every deliberately damaged pixel.
            if (clip[0] == 0) { ++fullCases; if (comparePath(dropped, expected, fill, flat, target.subpixelBits, gles.subpixelBits, edges, true).hard > 0) ++negatives; }
            ++cases;
        }
        require(failed == 0, "map ordered-frame comparison failed; differences printed above");
        require(negatives == fullCases, "dropped draw not detected");

        // Step 6b fades vs GLES (beginLayer, groundTile or begin, draws, endLayer, begin, main draws, composite): a fading
        // tile's layer (its ground cover + the two strokes) blended over its predecessor (the fill) inside the tile clip's
        // projected bounds; and the outgoing scene (opaque layer) blended over the whole screen. Every camera/clip, all 8
        // surface orientations, two alphas; the same frame without its blend must differ (negative control).
        int fadeCases = 0, fadeFailed = 0, fadeNegatives = 0, fadeFullCases = 0;
        uint64_t fadesBefore = field(allStats(), "fades");
        for (auto angle : {std::array<float, 2>{0, 0}, std::array<float, 2>{0.6f, 0.45f}, std::array<float, 2>{0.9f, -1.2f}})
        for (auto clip : {std::array<float, 4>{0, 0, 1, 1}, std::array<float, 4>{0.25f, 0.25f, 0.75f, 0.75f}})
        for (unsigned orientation = 0; orientation < 8; ++orientation)
        for (float alpha : {0.25f, 0.75f})
        for (bool outgoing : {false, true}) {
            const float tx = 16.f;
            auto transform = static_cast<VkSurfaceTransformFlagBitsKHR>(1u << orientation);
            auto flat = make_flat_push(size, size, angle[0], angle[1], tx, size, size, clip.data(), 0, 0xff276fc0);
            std::vector<VulkanMapDraw> layer;
            if (!outgoing) {
                VulkanMapDraw ground; ground.id = 0; ground.tx = tx; ground.ty = size; ground.unit = size; ground.colour = 0xfff9f5ed;
                for (int k = 0; k < 4; ++k) ground.clip[k] = clip[k];
                layer.push_back(ground);
            }
            for (const auto& d : list(clip.data(), tx, 3)) if (d.id != 1) layer.push_back(d);
            VulkanMapComposite blend; blend.alpha = alpha; blend.tx = tx; blend.ty = size; blend.unit = size; blend.full = outgoing;
            for (int k = 0; k < 4; ++k) blend.clip[k] = clip[k];
            auto before = [&](VkCommandBuffer command) { map.encodeLayer(command, size, size, size, size, transform); };
            auto recordFade = [&](VkCommandBuffer command) {
                map.encode(command, size, size, size, size, transform);
                map.composite(command, target.framebuffer, size, size, size, size, transform);
            };
            auto frameWith = [&](bool blended) {
                map.frame(angle[0], angle[1], 0xfff9f5ed, list(clip.data(), tx, 1));
                map.fades(outgoing ? VulkanMapLayerOutgoing : VulkanMapLayerTiles, layer,
                          blended ? std::vector<VulkanMapComposite>{blend} : std::vector<VulkanMapComposite>{});
                auto raw = target.draw(flat, recordFade, before, submitted);
                map.completed(target.completedSerial); map.pump();
                return presentedImage(raw, orientation);
            };
            auto actual = frameWith(true);
            auto glRecord = [&](TileGpuRenderer& renderer, uint64_t) {
                renderer.beginLayer(size, size);
                if (outgoing) renderer.begin(size, size); else renderer.groundTile(tx, size, size, clip.data(), 0xfff9f5ed);
                for (size_t i = 1; i < 3; ++i)
                    renderer.draw(items[i].gl, tx, size, size, clip.data(), items[i].radius, items[i].argb, items[i].stripe,
                                  (items[i].argb >> 24) == 255 && items[i].stroke);
                renderer.endLayer(); glBindFramebuffer(GL_FRAMEBUFFER, gles.framebuffer); renderer.begin(size, size);
                renderer.draw(items[0].gl, tx, size, size, clip.data(), items[0].radius, items[0].argb, items[0].stripe, false);
                if (outgoing) {   // NativeGpuRenderer: pitch/bearing 0 so the blend covers the unrotated screen
                    renderer.setPitch(0); renderer.setBearing(0); const float whole[]{0, 0, 1, 1};
                    renderer.composite(alpha, 0, size, size, whole); renderer.setPitch(angle[0]); renderer.setBearing(angle[1]);
                } else renderer.composite(alpha, tx, size, size, clip.data());
            };
            auto expected = gles.draw(angle[0], angle[1], tx, clip.data(), 0, glRecord);
            auto comparison = comparePath(actual, expected, fill, flat, target.subpixelBits, gles.subpixelBits, edges);
            partial += comparison.partial;
            if (comparison.hard) {
                ++fadeFailed;
                std::cout << "FADE_DIFFERENCE camera=" << angle[0] << ',' << angle[1] << " clip=" << clip[0] << " orientation=" << orientation
                          << " alpha=" << alpha << " outgoing=" << outgoing << " raw=" << comparison.raw << " hard=" << comparison.hard << '\n';
                for (size_t i = 0, shown = 0; i < actual.size() && shown < 3; i += 4) if (std::memcmp(actual.data() + i, expected.data() + i, 4)) {
                    std::cout << "FADE_PIXEL x=" << (i / 4) % size << " y=" << (i / 4) / size;
                    for (int c = 0; c < 4; ++c) std::cout << " vk" << c << '=' << unsigned(actual[i + c]) << " gl" << c << '=' << unsigned(expected[i + c]);
                    std::cout << '\n'; ++shown;
                }
            }
            require(frameWith(true) == actual, "fade repeated frame differs");
            if (clip[0] == 0) {
                ++fadeFullCases;
                if (comparePath(frameWith(false), expected, fill, flat, target.subpixelBits, gles.subpixelBits, edges, true).hard > 0) ++fadeNegatives;
            }
            ++fadeCases;
        }
        require(fadeFailed == 0, "fade frame comparison failed; differences printed above");
        require(fadeNegatives == fadeFullCases, "missing fade blend not detected");
        require(field(allStats(), "fades") >= fadesBefore + static_cast<uint64_t>(fadeCases), "fade blends not recorded");

        // Fence-safe retirement: id 3 was used by the last frame (serial lastSerial); keep its bytes until reported.
        map.frame(0, 0, 0xfff9f5ed, list(full, 0, 3));
        target.draw(flat0, record, {}, submitted);
        uint64_t used = lastSerial;
        size_t strokeBytes = stroke32.vertices.size() + stroke32.indices.size();
        map.retire({3});
        map.pump();
        require(field(allStats(), "retired_bytes") == strokeBytes, "pending GPU reader freed before its fence");
        map.completed(used); map.pump();
        require(field(allStats(), "retired_bytes") == 0, "completed reader not collected");
        // Native residency (Codex F2-F4): pending bits, stale incomplete tile cancelled, LRU complete tile evicted on pressure.
        require((map.pending() & 1) == 1 && map.pending() == 0, "publication pending bit not reported once");
        require(map.offer(30, 6, stroke16, false) == 1 && (map.pending() & 2) == 2, "queued work not reported");
        map.beginFrame(); map.beginFrame();
        require(map.takeEvicted() == std::vector<int64_t>({30}) && field(allStats(), "stale") == 1, "stale incomplete tile not dropped");
        require(map.offer(40, 7, stroke16, false) == 1, "budget probe 7 not queued");
        require(map.takeEvicted().empty(), "evicted while still inside the budget");
        require(map.offer(40, 8, stroke32, false) == 1, "budget probe 8 not queued");
        require(map.takeEvicted() == std::vector<int64_t>({10}) && field(allStats(), "evicted") == 1, "least recently used tile not evicted");
        require(field(allStats(), "retired_bytes") > 0, "evicted published paths freed before their fence");
        map.completed(target.submittedSerial); map.pump();
        require(field(allStats(), "retired_bytes") == 0, "evicted paths not freed after their fence");
        // Codex review 1: an allocation failure at every point of one offer (map records + queue admission) leaves the same
        // records and charges as before (no half-tracked path, no counter drift); the unfaulted retry is then admitted.
        auto snapshot = [&] {
            std::string s = allStats();
            std::vector<uint64_t> v;
            for (const char* key : {"tiles", "paths", "watching", "offered", "refused", "rejected", "resident_kb", "queued",
                                    "logical_bytes", "pending_bytes"}) v.push_back(field(s, key));
            return v;
        };
        size_t faults = 0;
        auto faulted = [&](uint64_t tile, uint64_t id, const VulkanFlatGeometry& geometry) {
            for (long point = 0;; ++point) {
                require(point < 256, "offer allocation points not exhausted");
                auto before = snapshot();
                bool threw = false; int answer = 0;
                failAfter = point;
                try { answer = map.offer(tile, id, geometry, false); } catch (const std::bad_alloc&) { threw = true; }
                failAfter = -1;
                if (!threw) return answer;
                ++faults;
                require(snapshot() == before, "allocation failure left a half-tracked path or drifted a counter");
            }
        };
        require(faulted(40, 9, stroke16) == 1, "existing-tile offer not admitted after its allocation faults");
        size_t existingFaults = faults;
        map.retire({9});
        require(faulted(50, 11, stroke16) == 1 && field(allStats(), "tiles") == 2, "new-tile offer not admitted after its allocation faults");
        map.retire({11});
        require(field(allStats(), "tiles") == 1 && field(allStats(), "paths") == 2, "emptied tile kept or path record left");
        require(existingFaults >= 2 && faults >= existingFaults + 3, "allocation-fault sweep covered too few points");
        // Trim (onTrimMemory = MapLibre TilePyramid::reduceMemoryUse, non-retained tiles only): a protected tile stays; once
        // tile 40 is published and two planning frames old, trim evicts it and reports its key.
        for (int round = 0; round < 8 && field(allStats(), "watching") > 0; ++round) { map.pump(); map.awaitPreparation(5'000'000'000); }
        map.takeEvents();
        require(map.trim() == 0 && map.takeEvicted().empty(), "trim evicted a protected tile");
        map.beginFrame(); map.beginFrame();
        require(map.trim() == 1 && map.takeEvicted() == std::vector<int64_t>({40}) && field(allStats(), "tiles") == 0 &&
                field(allStats(), "paths") == 0 && field(allStats(), "resident_kb") == 0, "trim did not evict the unprotected tile");
        map.completed(target.submittedSerial); map.pump();
        std::string stats = map.stats(), queueStats = map.queueStats();
        std::cout << stats << '\n' << queueStats << '\n';
        require(stats.size() < 480 && queueStats.size() < 480, "map/queue record longer than one DiagLog record");
        require(field(queueStats, "committed_bytes") <= (64ull << 20), "map physical limit exceeded");
        std::cout << "VULKAN_MAP_PASS cases=" << cases << " partial_samples=" << partial << " negative_controls=" << negatives
                  << " offers=queued,busy,rejected events=3 unpublished_skip ordered_pixels repeat retire_fence residency=protect,stale,lru,pending,trim alloc_fault_points=" << faults
                  << " fade_cases=" << fadeCases << " fade_negatives=" << fadeNegatives << " fade=tile,outgoing,orientations8\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
