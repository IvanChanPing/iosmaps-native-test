// Purpose: host GPU check of Build 2 Step 7b S1b — VulkanMapPass owning the 3D building draw family (the Vulkan map's
// raised buildings, NativeGpuRenderer.drawBuildingPass) in its main pass and in its outgoing fade layer
// (NativeGpuRenderer.drawOutgoingScene, MODE_3D, draws drawBuildingPass inside the layer).
// Invocation: verify_vulkan_map_buildings <real buildings.vmp4 (s73-z15.bin)> <real-flat fixture dir>
//             <real style-58 z15 tree tile (cp-s58-z15.bin)> <DVas model dir>.
// Contract: real llvmpipe Vulkan device. Building meshes come from production building_mesh on a real fetched tile (legacy
// 12-byte and terrain 32-byte layouts) and enter through VulkanMapPass::offerBuildings (same queue admission/publication
// as paths). Checks:
//  1. nothing recorded before publication (bldg_missing counts, image equals the flat-only frame);
//  2. EXACT bytes: the map's frame (flat fill + its buildings) equals the map's flat-only frame followed by the same
//     VulkanBuildingPass drawn directly from a directly uploaded vertex buffer (proves slot/lighting/upload/binding/order
//     wiring, both layouts, 3 cameras, 8 surface orientations, 2 lighting modes);
//  3. a dropped building draw is detected (negative control);
//  4. outgoing fade layer: layer buildings drawn (counter) and the blend without them differs (negative control);
//  5. a retired building mesh keeps its bytes until its last reader's serial is reported, then frees them;
//  6. map/queue records stay under one DiagLog record (480);
//  7. result boundary: a lighting slot still read by an unobserved submit answers VK_NOT_READY with nothing drawn
//     (bldg_deferred), a lighting error (non-finite AO radius) comes back unchanged as VK_ERROR_INITIALIZATION_FAILED.
//  8. Step 7d trees (real Central Park s58 z15 groups + real DVas models, verify_tree_fixture.hpp): mesh/instance admission,
//     kind clashes and partial records rejected; unpublished trees skipped (tree_missing) with an unchanged frame; EXACT
//     bytes map vs the same VulkanTreePass drawn directly (3 height modes x 3 cameras x 8 orientations) with a dropped-group
//     negative control; fade-layer trees (slot 1) visible; retired instances kept until their reader's fence; a list not
//     ordered by `before` rejected. Tree-vs-GLES parity is verify_vulkan_tree's job, not this wiring check.
// GLES (TileGpuRenderer.drawBuildings) differences are printed as GLES_INFO only: the building pass's own GLES parity is
// Codex's open Step 7a work (verify_vulkan_building), not this wiring check.
// Verification: this file IS the check; Android/WSI and the planner (S2/S3) are not covered.
#include "verify_vulkan_path_common.hpp"
#include "vulkan_map.hpp"
#include "vulkan_building.hpp"
#include "bldg142.hpp"
#include "verify_tree_fixture.hpp"
#include <algorithm>
#include <cstdint>
#include <limits>

namespace {
uint64_t field(const std::string& text, const std::string& key) {
    auto at = text.find(" " + key + "=");
    require(at != std::string::npos, ("stats field missing: " + key).c_str());   // used within this full expression
    return std::stoull(text.substr(at + key.size() + 2));
}
// Host-only settle before releasing the directly driven reference pass and the map (production uses observed serials).
struct Scope {
    Target& target;
    VulkanMapPass& map;
    VulkanBuildingPass& reference;
    VulkanMemory::Buffer (&vertices)[2];
    ~Scope() {
        map.awaitPreparation(5'000'000'000);
        target.api.vkDeviceWaitIdle(target.device);
        if (target.pool) target.api.vkResetCommandPool(target.device, target.pool, 0);
        reference.discardRecording(); reference.shutdown(UINT64_MAX);
        for (auto& b : vertices) target.pass->memory().destroy(b);
        map.discardRecording(); map.completed(target.submittedSerial);
        if (!map.shutdown(false)) std::cerr << "MAP_SHUTDOWN_DEFERRED\n";
    }
};
// Step 7d: the directly driven reference tree pass and its vertex buffers (host-only settle, as Scope; destroyed first).
struct TreeReference {
    Target& target;
    VulkanTreePass pass;
    std::vector<VulkanMemory::Buffer> buffers;
    explicit TreeReference(Target& value) : target(value) {}
    ~TreeReference() {
        target.api.vkDeviceWaitIdle(target.device);
        if (target.pool) target.api.vkResetCommandPool(target.device, target.pool, 0);
        pass.discardRecording(); pass.shutdown(UINT64_MAX);
        for (auto& b : buffers) target.pass->memory().destroy(b);
    }
};
}

int main(int argc, char** argv) {
    if (argc != 5) return 2;
    try {
        std::string dir = argv[2];
        VulkanFlatGeometry fill{read(dir + "/fill.vertices"), {}, false, false};
        auto tile = read(argv[1]);
        std::vector<uint8_t> bytes[2];
        building_mesh(tile, {}, bytes[0], &bytes[1]);
        require(!bytes[0].empty() && !bytes[1].empty(), "real_building_fixture_empty");
        VulkanBuildingMesh meshes[]{VulkanBuildingMesh::describe(bytes[0], false), VulkanBuildingMesh::describe(bytes[1], true)};
        std::vector<uint32_t> palette;
        for (uint64_t id : meshes[1].materials) {   // same fetched material colours verify_vulkan_building uses
            if (id == 1225542048598196492ull) palette.push_back(0xfff7f7f1u);
            else if (id == 1225542048598202226ull) palette.push_back(0xfffff8e8u);
            else throw std::runtime_error("unmapped_real_building_material");
        }
        Target target; target.initialize(fill, true);
        GlesTarget gles(fill);
        VulkanMapPass map(7, 64ull << 20);
        VulkanBuildingPass reference;
        VulkanMemory::Buffer vertices[2];
        Scope scope{target, map, reference, vertices};
        TreeReference treeRef(target);
        auto allStats = [&map] { return map.stats() + " " + map.queueStats(); };
        check(map.initialize(target.instance, target.physical, target.device), "map_initialize");
        check(map.target(target.renderPass, size, size), "map_target");
        require(field(map.stats(), "bldg_targets") == 1, "D24S8 map target without building pipelines");
        auto& memory = target.pass->memory();
        check(reference.initialize(target.physical, target.device, memory), "reference_initialize");
        check(reference.target(target.renderPass, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_D24_UNORM_S8_UINT, 0), "reference_target");
        VulkanBuildingBinding bindings[2];
        uint64_t glIds[2]{};
        for (int i = 0; i < 2; ++i) {
            check(memory.upload(bytes[i], VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, vertices[i]), "reference_vertex_upload");
            bindings[i] = {vertices[i].buffer, vertices[i].offset, bytes[i].size(), true};
            glIds[i] = gles.renderer->addBuildings(bytes[i], i != 0);
        }

        // Admission: fill path id 1, legacy buildings id 2, terrain buildings id 3, all owned by tile 10.
        require(map.offer(10, 1, fill, false) == 1, "fill offer not queued");
        require(map.offerBuildings(10, 2, bytes[0], false) == 1 && map.offerBuildings(10, 3, bytes[1], true) == 1,
                "building offers not queued");
        require(map.offerBuildings(10, 4, {1, 2, 3}, false) == -1, "malformed building mesh not rejected");
        require(map.offerBuildings(10, 1, bytes[0], false) == -1, "path id reused as buildings accepted");
        require(map.offer(10, 2, fill, false) == -1, "building id reused as a path accepted");

        const float full[4]{0, 0, 1, 1};
        // Building camera of verify_vulkan_building: the real tile sits over the viewport centre.
        const float tx = -static_cast<float>(size) / 2.f, ty = size + size / 2.f, unit = 2.f * size, lift = .001f;
        auto fillList = [&](size_t n) {
            std::vector<VulkanMapDraw> draws;
            if (n) { VulkanMapDraw d; d.id = 1; d.tx = 0; d.ty = size; d.unit = size; d.colour = 0xff276fc0;
                     for (int k = 0; k < 4; ++k) d.clip[k] = full[k]; draws.push_back(d); }
            return draws;
        };
        auto building = [&](int terrain, float ao) {
            VulkanMapBuildingDraw d; d.id = terrain ? 3 : 2; d.tx = tx; d.ty = ty; d.unit = unit; d.lift = lift; d.aoRadius = ao;
            d.palette = terrain ? palette : std::vector<uint32_t>{};
            return d;
        };
        auto flat0 = make_flat_push(size, size, 0, 0, 0, size, size, full, 0, 0xff276fc0);
        // One map frame: map.encodeUploads (slot = this submission's parity, like VulkanClearRenderer's two frame slots).
        auto mapFrame = [&](VkSurfaceTransformFlagBitsKHR transform, const std::function<void(VkCommandBuffer, uint32_t)>& extra = {},
                            const std::function<void(VkCommandBuffer, uint32_t)>& extraBefore = {},
                            const std::function<void(uint64_t, uint32_t)>& extraSubmitted = {}) {
            uint32_t slot = static_cast<uint32_t>(target.submittedSerial % 2);
            auto raw = target.draw(flat0,
                [&](VkCommandBuffer command) {
                    map.encode(command, size, size, size, size, transform);
                    if (extra) extra(command, slot);
                },
                [&](VkCommandBuffer command) {
                    check(map.encodeUploads(command, slot), "map_encode_uploads");
                    if (extraBefore) extraBefore(command, slot);
                },
                [&](uint64_t serial) { map.submitted(serial); if (extraSubmitted) extraSubmitted(serial, slot); });
            map.completed(target.completedSerial); map.pump(); reference.collect(target.completedSerial);
            return raw;
        };

        // 1. Before publication: buildings are skipped as missing, the frame equals the frame without them.
        DaVinciLighting light;
        map.frame(0, 0, 0xfff9f5ed, {});
        map.buildings({building(0, -1), building(1, -1)}, {}, light);
        uint64_t missingBefore = field(map.stats(), "bldg_missing");
        auto unpublished = mapFrame(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
        map.frame(0, 0, 0xfff9f5ed, {});
        require(field(map.stats(), "bldg_missing") == missingBefore + 2 && field(map.stats(), "bldg") == 0,
                "unpublished buildings recorded");
        require(unpublished == mapFrame(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR), "unpublished buildings changed the frame");

        std::vector<int64_t> events;
        for (int round = 0; round < 16 && events.size() < 3; ++round) {
            map.pump(); map.awaitPreparation(5'000'000'000);
            auto e = map.takeEvents(); events.insert(events.end(), e.begin(), e.end());
        }
        std::sort(events.begin(), events.end());
        require(events == std::vector<int64_t>({1, 2, 3}), "publication events");
        require(map.failure() == VK_SUCCESS, "map queue failure");

        // 2./3. Exact map-vs-direct matrix + dropped-draw negative control + GLES information.
        size_t cases = 0, failed = 0, negatives = 0, glesDifferent = 0, glesCases = 0;
        uint64_t drawnBefore = field(map.stats(), "bldg");
        for (int terrain = 0; terrain < 2; ++terrain)
        for (int mode = 0; mode < 2; ++mode)
        for (auto angle : {std::array<float, 2>{0, 0}, std::array<float, 2>{.65f, .45f}, std::array<float, 2>{.9f, -1.2f}})
        for (unsigned orientation = 0; orientation < 8; ++orientation) {
            auto transform = static_cast<VkSurfaceTransformFlagBitsKHR>(1u << orientation);
            light = {};
            float ao = -1;
            if (mode == 1) { light.flatLook = false; light.aoRadius = .01f; ao = .02f; }   // per-draw AO overrides the frame's
            auto d = building(terrain, ao);
            map.frame(angle[0], angle[1], 0xfff9f5ed, fillList(1));
            map.buildings({d}, {}, light);
            auto actual = presentedImage(mapFrame(transform), orientation);
            // Reference: the map's flat-only frame, then the same building pass drawn directly in the same render pass.
            map.frame(angle[0], angle[1], 0xfff9f5ed, fillList(1));
            map.buildings({}, {}, light);
            auto push = make_building_push(size, size, angle[0], angle[1], tx, ty, unit, lift, terrain != 0, transform);
            push.aoRadius = ao;
            auto expected = presentedImage(mapFrame(transform,
                [&](VkCommandBuffer command, uint32_t slot) {
                    reference.draw(command, slot, size, size, bindings[terrain], meshes[terrain], push, d.palette);
                },
                [&](VkCommandBuffer command, uint32_t slot) {
                    check(reference.prepareFrame(slot, target.completedSerial, light), "reference_prepare");
                    reference.encodeUploads(command);
                },
                [&](uint64_t serial, uint32_t slot) { reference.submitted(slot, serial); }), orientation);
            size_t different = 0;
            for (size_t p = 0; p < actual.size(); p += 4) if (std::memcmp(actual.data() + p, expected.data() + p, 4)) ++different;
            if (different) {
                ++failed;
                std::cout << "MAP_BUILDING_DIFFERENCE terrain=" << terrain << " mode=" << mode << " camera=" << angle[0] << ','
                          << angle[1] << " orientation=" << orientation << " pixels=" << different << '\n';
            }
            // Negative control: the same frame without the building draw must differ.
            map.frame(angle[0], angle[1], 0xfff9f5ed, fillList(1));
            map.buildings({}, {}, light);
            if (presentedImage(mapFrame(transform), orientation) != actual) ++negatives;
            if (orientation == 0) {   // GLES information (unchanged TileGpuRenderer, identity surface only)
                auto gl = gles.draw(angle[0], angle[1], 0, full, 0, [&](TileGpuRenderer& renderer, uint64_t id) {
                    const float stripe[4]{};
                    renderer.draw(id, 0, size, size, full, 0, 0xff276fc0, stripe, false);
                    // GLES has no per-draw AO radius: a tile's own radius reaches drawBuildings through the frame lighting
                    // (tile_gpu_renderer.hpp uGroundAO = lighting_.aoRadius), so the reference gets the draw's radius here.
                    DaVinciLighting glLight = light;
                    if (ao >= 0) glLight.aoRadius = ao;
                    renderer.setDaVinciLighting(glLight);
                    renderer.drawBuildings(glIds[terrain], tx, ty, unit, lift, d.palette);
                    renderer.endBuildings();
                });
                size_t glDiff = 0;
                for (size_t p = 0; p < actual.size(); p += 4) if (std::memcmp(actual.data() + p, gl.data() + p, 4)) ++glDiff;
                std::cout << "GLES_INFO terrain=" << terrain << " mode=" << mode << " camera=" << angle[0] << ',' << angle[1]
                          << " pixels=" << glDiff << '\n';
                glesDifferent += glDiff; ++glesCases;
            }
            ++cases;
        }
        require(failed == 0, "map buildings differ from the directly drawn building pass; differences printed above");
        require(negatives == cases, "dropped building draw not detected");
        require(field(map.stats(), "bldg") == drawnBefore + cases, "map building draws not counted once per case");

        // 4. Outgoing fade layer (MODE_3D drawOutgoingScene): the old scene's buildings inside the layer, blended at 0.5.
        size_t fadeCases = 0, fadeNegatives = 0;
        uint64_t layerBefore = field(map.stats(), "bldg");
        for (int terrain = 0; terrain < 2; ++terrain)
        for (unsigned orientation : {0u, 1u, 3u}) {
            auto transform = static_cast<VkSurfaceTransformFlagBitsKHR>(1u << orientation);
            light = {};
            VulkanMapComposite blend; blend.alpha = .5f; blend.tx = 0; blend.ty = size; blend.unit = size; blend.full = true;
            for (int k = 0; k < 4; ++k) blend.clip[k] = full[k];
            auto layerFrame = [&](bool withBuildings) {
                map.frame(.65f, .45f, 0xfff9f5ed, fillList(1));
                map.fades(VulkanMapLayerOutgoing, fillList(1), {blend});
                map.buildings({}, withBuildings ? std::vector<VulkanMapBuildingDraw>{building(terrain, -1)}
                                                : std::vector<VulkanMapBuildingDraw>{}, light);
                uint32_t slot = static_cast<uint32_t>(target.submittedSerial % 2);
                auto raw = target.draw(flat0,
                    [&](VkCommandBuffer command) {
                        map.encode(command, size, size, size, size, transform);
                        map.composite(command, target.framebuffer, size, size, size, size, transform);
                    },
                    [&](VkCommandBuffer command) {
                        check(map.encodeUploads(command, slot), "layer_encode_uploads");
                        map.encodeLayer(command, size, size, size, size, transform);
                    },
                    [&](uint64_t serial) { map.submitted(serial); });
                map.completed(target.completedSerial); map.pump();
                return presentedImage(raw, orientation);
            };
            auto with = layerFrame(true);
            require(layerFrame(true) == with, "layer building frame not repeatable");
            if (layerFrame(false) != with) ++fadeNegatives;
            ++fadeCases;
        }
        require(fadeNegatives == fadeCases, "layer buildings had no visible effect");
        require(field(map.stats(), "bldg") == layerBefore + 2 * fadeCases, "layer building draws not counted");

        // 5. Fence-safe retirement of a building mesh: id 3 was read by the last frame; keep its bytes until reported.
        map.frame(0, 0, 0xfff9f5ed, {});
        map.buildings({building(1, -1)}, {}, DaVinciLighting{});
        uint64_t lastSerial = 0;
        {
            uint32_t slot = static_cast<uint32_t>(target.submittedSerial % 2);
            target.draw(flat0, [&](VkCommandBuffer c) { map.encode(c, size, size, size, size, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR); },
                        [&](VkCommandBuffer c) { check(map.encodeUploads(c, slot), "retire_encode_uploads"); },
                        [&](uint64_t serial) { map.submitted(serial); lastSerial = serial; });
        }
        map.retire({3});
        map.pump();
        require(field(allStats(), "retired_bytes") == bytes[1].size(), "building bytes freed before their reader's fence");
        map.completed(lastSerial); map.pump();
        require(field(allStats(), "retired_bytes") == 0, "completed building reader not collected");
        map.frame(0, 0, 0xfff9f5ed, {});
        map.buildings({building(1, -1)}, {}, DaVinciLighting{});
        uint64_t missing = field(map.stats(), "bldg_missing");
        mapFrame(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
        require(field(map.stats(), "bldg_missing") == missing + 1, "retired building mesh still drawn");

        // 8. Step 7d trees: real groups through the map's tree family vs the same VulkanTreePass drawn directly.
        size_t treeGroups = 0, treeInstances = 0, treeCases = 0, treeNegatives = 0, treeFadeCases = 0, treeFadeNegatives = 0;
        {
            const auto fixture = iosmaps_tree_fixture::loadFixture(argv[3], argv[4], VulkanTreePass::meshStride);
            const size_t n = fixture.draws.size();
            require(n >= 2 && fixture.missingModels == 0, "tree_fixture_incomplete");
            treeGroups = n; treeInstances = fixture.drawnInstances;
            require(field(map.stats(), "tree_targets") == 1, "D24S8 map target without tree pipelines");
            const auto& firstInstances = fixture.groups[fixture.draws[0].group].instances;
            // Admission: shared meshes under tile 20 (the planner's TREE_MESH_TILE role), instances under tile 21.
            for (size_t i = 0; i < n; ++i) {
                require(map.offerTreeMesh(20, 100 + i, fixture.draws[i].mesh, {}) == 1, "tree mesh offer not queued");
                require(map.offerTreeInstances(21, 200 + i, fixture.groups[fixture.draws[i].group].instances) == 1,
                        "tree instances offer not queued");
            }
            require(map.offerTreeMesh(20, 100, fixture.draws[0].mesh, {}) == 1, "queued tree mesh re-offer not answered queued");
            require(map.offerTreeInstances(21, 100, firstInstances) == -1, "tree mesh id reused as instances accepted");
            require(map.offerTreeMesh(20, 200, fixture.draws[0].mesh, {}) == -1, "tree instances id reused as a mesh accepted");
            require(map.offerTreeMesh(20, 1, fixture.draws[0].mesh, {}) == -1, "path id reused as a tree mesh accepted");
            require(map.offerBuildings(10, 100, bytes[0], false) == -1, "tree id reused as buildings accepted");
            require(map.offerTreeMesh(20, 300, std::vector<uint8_t>(VulkanTreePass::meshStride * 3 - 1, 0), {}) == -1,
                    "partial tree triangle accepted");
            require(map.offerTreeInstances(21, 301, std::vector<uint8_t>(VulkanTreePass::instanceStride + 1, 0)) == -1,
                    "partial tree instance accepted");
            auto treeList = [&](int mode, float lift, size_t skip) {
                std::vector<VulkanMapTreeDraw> list;
                for (size_t i = 0; i < n; ++i) {
                    if (i == skip) continue;
                    VulkanMapTreeDraw t; t.mesh = 100 + i; t.instances = 200 + i; t.tx = tx; t.ty = ty; t.unit = unit;
                    t.lift = lift; t.heightMode = mode;   // ambient/sun = the planner's tree light .62/.38 (defaults)
                    list.push_back(t);
                }
                return list;
            };

            // Before publication: every tree draw is skipped as missing and the frame equals the frame without trees.
            map.frame(0, 0, 0xfff9f5ed, fillList(1));
            map.trees(treeList(0, 1, SIZE_MAX), {});
            const uint64_t treeMissingBefore = field(map.stats(), "tree_missing"), treeDrawnBefore = field(map.stats(), "tree");
            auto unpublishedTrees = mapFrame(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
            require(field(map.stats(), "tree_missing") == treeMissingBefore + n && field(map.stats(), "tree") == treeDrawnBefore,
                    "unpublished trees recorded");
            map.frame(0, 0, 0xfff9f5ed, fillList(1));
            require(unpublishedTrees == mapFrame(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR), "unpublished trees changed the frame");
            std::vector<int64_t> treeEvents, wanted;
            for (int round = 0; round < 64 && treeEvents.size() < 2 * n; ++round) {
                map.pump(); map.awaitPreparation(5'000'000'000);
                auto e = map.takeEvents(); treeEvents.insert(treeEvents.end(), e.begin(), e.end());
            }
            for (size_t i = 0; i < n; ++i) { wanted.push_back(static_cast<int64_t>(100 + i)); wanted.push_back(static_cast<int64_t>(200 + i)); }
            std::sort(treeEvents.begin(), treeEvents.end()); std::sort(wanted.begin(), wanted.end());
            require(treeEvents == wanted, "tree publication events");
            require(map.failure() == VK_SUCCESS, "map queue failure after trees");

            // Reference: the same real bytes uploaded directly, drawn by a separate VulkanTreePass in the same render pass.
            check(treeRef.pass.initialize(target.physical, target.device, memory, false), "tree_reference_initialize");
            check(treeRef.pass.target(0, target.renderPass, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_D24_UNORM_S8_UINT, 0),
                  "tree_reference_target");
            std::vector<VulkanTreeBinding> refMesh(n), refInstances(n);
            treeRef.buffers.resize(2 * n);
            for (size_t i = 0; i < n; ++i) {
                const auto& mesh = fixture.draws[i].mesh; const auto& instances = fixture.groups[fixture.draws[i].group].instances;
                check(memory.upload(mesh, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, treeRef.buffers[2 * i]), "tree_reference_mesh_upload");
                check(memory.upload(instances, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, treeRef.buffers[2 * i + 1]),
                      "tree_reference_instances_upload");
                refMesh[i] = {treeRef.buffers[2 * i].buffer, treeRef.buffers[2 * i].offset, mesh.size()};
                refInstances[i] = {treeRef.buffers[2 * i + 1].buffer, treeRef.buffers[2 * i + 1].offset, instances.size()};
            }

            // Exact map-vs-direct matrix: 3 height modes x 3 cameras x 8 orientations, plus a dropped-group negative control.
            size_t treeFailed = 0;
            uint64_t treeDrawsExpected = field(map.stats(), "tree");
            for (int mode = 0; mode < 3; ++mode)
            for (auto angle : {std::array<float, 2>{0, 0}, std::array<float, 2>{.65f, .45f}, std::array<float, 2>{.9f, -1.2f}})
            for (unsigned orientation = 0; orientation < 8; ++orientation) {
                auto transform = static_cast<VkSurfaceTransformFlagBitsKHR>(1u << orientation);
                const float lift = unit / build_map_camera(size, size, angle[0], angle[1]).distance;   // drawTileTrees
                map.frame(angle[0], angle[1], 0xfff9f5ed, fillList(1));
                map.trees(treeList(mode, lift, SIZE_MAX), {});
                auto actual = presentedImage(mapFrame(transform), orientation);
                map.frame(angle[0], angle[1], 0xfff9f5ed, fillList(1));
                const auto push = make_tree_push(size, size, angle[0], angle[1], tx, ty, unit, lift, mode, .62f, .38f, transform);
                auto expected = presentedImage(mapFrame(transform,
                    [&](VkCommandBuffer command, uint32_t) {
                        for (size_t i = 0; i < n; ++i) treeRef.pass.draw(command, 0, size, size, refMesh[i], refInstances[i], 0, push);
                    },
                    [&](VkCommandBuffer command, uint32_t) { treeRef.pass.encodeUploads(command); },
                    [&](uint64_t serial, uint32_t) { treeRef.pass.submitted(serial); }), orientation);
                treeRef.pass.collect(target.completedSerial);
                if (actual != expected) {
                    size_t different = 0;
                    for (size_t p = 0; p < actual.size(); p += 4) if (std::memcmp(actual.data() + p, expected.data() + p, 4)) ++different;
                    ++treeFailed;
                    std::cout << "MAP_TREE_DIFFERENCE mode=" << mode << " camera=" << angle[0] << ',' << angle[1]
                              << " orientation=" << orientation << " pixels=" << different << '\n';
                }
                map.frame(angle[0], angle[1], 0xfff9f5ed, fillList(1));
                map.trees(treeList(mode, lift, fixture.largest), {});
                if (presentedImage(mapFrame(transform), orientation) != actual) ++treeNegatives;
                treeDrawsExpected += 2 * n - 1;
                ++treeCases;
            }
            require(treeFailed == 0, "map trees differ from the directly drawn tree pass; differences printed above");
            require(treeNegatives == treeCases, "dropped tree group not detected");
            require(field(map.stats(), "tree") == treeDrawsExpected, "map tree draws not counted once per drawn group");

            // Outgoing fade layer (drawOutgoingScene MODE_3D -> drawBuildingPass -> drawTileTrees): tree pipeline slot 1.
            const uint64_t layerTreesBefore = field(map.stats(), "tree");
            const float layerLift = unit / build_map_camera(size, size, .65f, .45f).distance;
            for (unsigned orientation : {0u, 1u, 3u}) {
                auto transform = static_cast<VkSurfaceTransformFlagBitsKHR>(1u << orientation);
                VulkanMapComposite blend; blend.alpha = .5f; blend.tx = 0; blend.ty = size; blend.unit = size; blend.full = true;
                for (int k = 0; k < 4; ++k) blend.clip[k] = full[k];
                auto layerFrame = [&](bool withTrees) {
                    map.frame(.65f, .45f, 0xfff9f5ed, fillList(1));
                    map.fades(VulkanMapLayerOutgoing, fillList(1), {blend});
                    map.trees({}, withTrees ? treeList(1, layerLift, SIZE_MAX) : std::vector<VulkanMapTreeDraw>{});
                    uint32_t slot = static_cast<uint32_t>(target.submittedSerial % 2);
                    auto raw = target.draw(flat0,
                        [&](VkCommandBuffer command) {
                            map.encode(command, size, size, size, size, transform);
                            map.composite(command, target.framebuffer, size, size, size, size, transform);
                        },
                        [&](VkCommandBuffer command) {
                            check(map.encodeUploads(command, slot), "tree_layer_encode_uploads");
                            map.encodeLayer(command, size, size, size, size, transform);
                        },
                        [&](uint64_t serial) { map.submitted(serial); });
                    map.completed(target.completedSerial); map.pump();
                    return presentedImage(raw, orientation);
                };
                auto with = layerFrame(true);
                require(layerFrame(true) == with, "layer tree frame not repeatable");
                if (layerFrame(false) != with) ++treeFadeNegatives;
                ++treeFadeCases;
            }
            require(treeFadeNegatives == treeFadeCases, "layer trees had no visible effect");
            require(field(map.stats(), "tree") == layerTreesBefore + 2 * n * treeFadeCases, "layer tree draws not counted");

            // Fence-safe retirement: the largest group's instances were read by the last frame; kept until that serial.
            const uint64_t retiredTree = 200 + fixture.largest;
            const size_t retiredTreeBytes = fixture.groups[fixture.draws[fixture.largest].group].instances.size();
            map.frame(0, 0, 0xfff9f5ed, {});
            map.trees(treeList(0, 1, SIZE_MAX), {});
            uint64_t treeSerial = 0;
            {
                uint32_t slot = static_cast<uint32_t>(target.submittedSerial % 2);
                target.draw(flat0, [&](VkCommandBuffer c) { map.encode(c, size, size, size, size, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR); },
                            [&](VkCommandBuffer c) { check(map.encodeUploads(c, slot), "tree_retire_encode_uploads"); },
                            [&](uint64_t serial) { map.submitted(serial); treeSerial = serial; });
            }
            map.retire({retiredTree});
            map.pump();
            require(field(allStats(), "retired_bytes") == retiredTreeBytes, "tree instances freed before their reader's fence");
            map.completed(treeSerial); map.pump();
            require(field(allStats(), "retired_bytes") == 0, "completed tree reader not collected");
            map.frame(0, 0, 0xfff9f5ed, {});
            map.trees(treeList(0, 1, SIZE_MAX), {});
            const uint64_t missingTrees = field(map.stats(), "tree_missing"), drawnTrees = field(map.stats(), "tree");
            mapFrame(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
            require(field(map.stats(), "tree_missing") == missingTrees + 1 && field(map.stats(), "tree") == drawnTrees + n - 1,
                    "retired tree instances still drawn");

            // A list not ordered by `before` is a caller error (record3d walks it once), main and layer alike.
            auto unordered = treeList(0, 1, SIZE_MAX);
            unordered[0].before = 1;
            bool mainRejected = false, layerRejected = false;
            try { map.trees(unordered, {}); } catch (const std::invalid_argument&) { mainRejected = true; }
            try { map.trees({}, unordered); } catch (const std::invalid_argument&) { layerRejected = true; }
            require(mainRejected && layerRejected, "unordered tree list accepted");
            map.frame(0, 0, 0xfff9f5ed, {});
        }

        // 7. Result boundary (Codex review 2026-12-10): the slot just submitted (not yet reported complete) must not be
        //    rewritten -> VK_NOT_READY, counted, no building drawn; a lighting error is returned unchanged.
        {
            map.frame(0, 0, 0xfff9f5ed, {});
            map.buildings({building(0, -1)}, {}, DaVinciLighting{});
            const uint32_t busy = static_cast<uint32_t>(target.submittedSerial % 2);
            target.draw(flat0, [&](VkCommandBuffer c) { map.encode(c, size, size, size, size, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR); },
                        [&](VkCommandBuffer c) { check(map.encodeUploads(c, busy), "busy_slot_upload"); },
                        [&](uint64_t serial) { map.submitted(serial); });
            const uint64_t deferred = field(map.stats(), "bldg_deferred"), drawn = field(map.stats(), "bldg");
            VkResult busyResult = VK_SUCCESS;
            target.draw(flat0, [](VkCommandBuffer) {}, [&](VkCommandBuffer c) { busyResult = map.encodeUploads(c, busy); });
            map.discardRecording();
            require(busyResult == VK_NOT_READY && field(map.stats(), "bldg_deferred") == deferred + 1 &&
                    field(map.stats(), "bldg") == drawn, "unobserved building slot not put off");
            map.completed(target.completedSerial); map.pump();
            DaVinciLighting bad; bad.aoRadius = std::numeric_limits<float>::quiet_NaN();
            map.frame(0, 0, 0xfff9f5ed, {});
            map.buildings({building(0, -1)}, {}, bad);
            VkResult badResult = VK_SUCCESS;
            target.draw(flat0, [](VkCommandBuffer) {}, [&](VkCommandBuffer c) { badResult = map.encodeUploads(c, busy); });
            map.discardRecording(); map.completed(target.completedSerial);
            require(badResult == VK_ERROR_INITIALIZATION_FAILED, "building lighting error not returned unchanged");
        }
        // 6. One DiagLog record each.
        std::string stats = map.stats(), queueStats = map.queueStats();
        std::cout << stats << '\n' << queueStats << '\n';
        require(stats.size() < 480 && queueStats.size() < 480, "map/queue record longer than one DiagLog record");
        std::cout << "VULKAN_MAP_BUILDINGS_PASS cases=" << cases << " negatives=" << negatives << " fade_cases=" << fadeCases
                  << " fade_negatives=" << fadeNegatives << " layouts=legacy12,terrain32 orientations=8 lighting=flat,ao"
                  << " unpublished_skip retire_fence result_boundary=not_ready,error records<480 gles_info_cases=" << glesCases
                  << " gles_info_pixels=" << glesDifferent << " tree_groups=" << treeGroups << " tree_instances=" << treeInstances
                  << " tree_cases=" << treeCases << " tree_negatives=" << treeNegatives << " tree_fade_cases=" << treeFadeCases
                  << " tree_fade_negatives=" << treeFadeNegatives << " tree_admission tree_unpublished tree_retire tree_order\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
