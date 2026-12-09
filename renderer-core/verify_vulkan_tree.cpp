// "Vulkan trees" host check (Build 2 Step 7d, Claude 2026-12-10).
// Purpose: draw the real Central Park style-58 z15 tree instances with the real DVas library models through VulkanTreePass
// and through the unchanged GLES TileGpuRenderer::drawTrees on the host CPU drivers, and compare every pixel.
// Fixtures (real): argv[1] = Apple style-58 z15 VMP4 tile, decoded by the production tile_trees (NXYP/9 + Z trailer) and
// grouped/packed exactly like NativeMapGeometry.TreeInstances (first-seen (asset, map) order, 28 B native order);
// argv[3] = folder of DVas-<asset hex>.bin models, decoded by the production decode_dvas and meshed like
// native_jni.cpp TreeAssets_buildMesh (LOD 0, non-indexed 28 B vertices); argv[2] = flat fixture dir (Target only).
// OWN CHOICES (labelled): vertex colours = a fixed distinct palette per material index (the DvMt colour decode is Java only;
// both APIs get identical vertex bytes, so the colour source is not under test; distinct R/B so a channel swap shows).
// Untextured only: no host ASTC atlas builder exists yet, so textured parity is NOT covered here (reported as not run).
// Output: per-case raw pixel differences split into coverage (exactly one side background) and shading (both drawn) with
// the max channel delta; PPMs of the first differing cases in argv[4]. Gates (nonzero exit): every case nonblank on both
// APIs, repeat frames exact, GPU byte guards, and each negative control (largest group omitted / R-B swapped colours) must
// differ from GLES by more pixels than the real draw. Pixel parity itself is REPORTED (exact or not), not yet gated.
#define main verify_opaque_flat_entry   // reuse the flat verifier's Target/GlesTarget, not its main (as verify_vulkan_building)
#include "verify_vulkan_flat.cpp"
#undef main
#include "vulkan_tree.hpp"
#include "dvas.hpp"
#include "tile_wire.hpp"
#include "verify_tree_fixture.hpp"   // shared real-tree fixture (also verify_vulkan_map_buildings)
#include <array>
#include <cstdio>
#include <set>
#include <sstream>

namespace {
void savePpm(const std::string& path, const std::vector<uint8_t>& image) {
    std::ofstream out(path, std::ios::binary);
    if (!out) throw std::runtime_error("tree_evidence_output");
    out << "P6\n" << size << ' ' << size << "\n255\n";
    for (size_t p = 0; p < image.size(); p += 4) out.write(reinterpret_cast<const char*>(image.data() + p), 3);
}

struct Difference { size_t pixels = 0, coverage = 0, shading = 0, visibleA = 0, visibleB = 0; int maxDelta = 0; };
Difference compare(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    static const uint8_t background[]{249, 245, 237, 255};
    Difference d;
    for (size_t p = 0; p < a.size(); p += 4) {
        const bool bgA = !std::memcmp(a.data() + p, background, 4), bgB = !std::memcmp(b.data() + p, background, 4);
        d.visibleA += !bgA; d.visibleB += !bgB;
        if (!std::memcmp(a.data() + p, b.data() + p, 4)) continue;
        ++d.pixels;
        if (bgA != bgB) { ++d.coverage; continue; }
        ++d.shading;
        for (int k = 0; k < 4; ++k) d.maxDelta = std::max(d.maxDelta, std::abs(int(a[p + k]) - int(b[p + k])));
    }
    return d;
}

// Host-test-only teardown: settle the isolated device, then free every tree resource before the Target dies.
struct TreeScope {
    Target& target;
    VulkanTreePass pass;
    std::vector<VulkanMemory::Buffer> buffers, copies;
    explicit TreeScope(Target& value) : target(value) {}
    ~TreeScope() {
        target.api.vkDeviceWaitIdle(target.device);
        if (target.pool) target.api.vkResetCommandPool(target.device, target.pool, 0);
        pass.discardRecording(); pass.shutdown(UINT64_MAX);
        for (auto& b : copies) target.pass->memory().destroy(b);
        for (auto& b : buffers) target.pass->memory().destroy(b);
    }
};
}

int main(int argc, char** argv) {
    if (argc != 5) { std::cerr << "usage: verify_vulkan_tree style58-tile flat-fixture-dir dvas-dir output-dir\n"; return 2; }
    try {
        const std::string output = argv[4];
        VulkanFlatGeometry flatGeometry{read(std::string(argv[2]) + "/fill.vertices"), {}, false, false};
        auto fixture = iosmaps_tree_fixture::loadFixture(argv[1], argv[3], VulkanTreePass::meshStride);
        auto& groups = fixture.groups; auto& draws = fixture.draws;
        const size_t total = fixture.total, missingModels = fixture.missingModels, unbound = fixture.unbound;
        const size_t drawnInstances = fixture.drawnInstances;
        const float clampReach = fixture.clampReach;
        std::cout << "TREE_FIXTURE instances=" << total << " groups=" << groups.size() << " drawn_groups=" << draws.size()
                  << " drawn_instances=" << drawnInstances << " missing_models=" << missingModels << " unbound=" << unbound << '\n';
        require(!draws.empty(), "no_drawable_real_tree_group");
        require(clampReach >= .9f, "real_fixture_does_not_reach_legacy_clamp");
        const size_t largest = fixture.largest;

        bool astcDevice = false;
        // Diagnostic probe (as verify_vulkan_building BUILDING_DEPTH_CLIP_CONTROL): GL's [-1,1] depth via
        // VK_EXT_depth_clip_control negativeOneToOne instead of the shader (z+w)/2 remap, to test whether colour differences
        // are depth-winner flips between near-equal triangles. Default runs keep the production shader remap.
        const bool probeDepth = std::getenv("TREE_DEPTH_CLIP_CONTROL") != nullptr;
        VkPhysicalDeviceDepthClipControlFeaturesEXT depthFeature{};
        depthFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT;
        std::vector<const char*> extensions;
        Target target;
        target.initialize(flatGeometry, true, [&](VkPhysicalDevice physical, VkDeviceCreateInfo& info) {
            VkPhysicalDeviceFeatures features{}; vkGetPhysicalDeviceFeatures(physical, &features);
            astcDevice = features.textureCompressionASTC_LDR;   // reported only; this check is untextured
            if (!probeDepth) return;
            uint32_t count = 0;
            check(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr), "depth_extension_count");
            std::vector<VkExtensionProperties> available(count);
            check(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, available.data()), "depth_extensions");
            bool supported = false;
            for (const auto& extension : available)
                if (!std::strcmp(extension.extensionName, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) supported = true;
            if (supported) {
                VkPhysicalDeviceFeatures2 query{}; query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                query.pNext = &depthFeature; vkGetPhysicalDeviceFeatures2(physical, &query);
                supported = depthFeature.depthClipControl;
            }
            std::cout << "TREE_DEPTH_CLIP_CONTROL " << (supported ? "SUPPORTED" : "UNSUPPORTED") << std::endl;
            require(supported, "depth_clip_control_probe_unsupported");
            for (uint32_t i = 0; i < info.enabledExtensionCount; ++i) extensions.push_back(info.ppEnabledExtensionNames[i]);
            extensions.push_back(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
            info.enabledExtensionCount = static_cast<uint32_t>(extensions.size()); info.ppEnabledExtensionNames = extensions.data();
            depthFeature.pNext = const_cast<void*>(info.pNext); info.pNext = &depthFeature;
        });
        GlesTarget gles(flatGeometry);
        const char* glVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        TreeScope scope(target);
        auto& pass = scope.pass; auto& memory = target.pass->memory();
        check(pass.initialize(target.physical, target.device, memory, false, probeDepth), "tree_initialize");
        require(pass.target(0, target.renderPass, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_S8_UINT, 0) == VK_ERROR_FORMAT_NOT_SUPPORTED,
                "tree_accepted_stencil_without_depth");
        check(pass.target(0, target.renderPass, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_D24_UNORM_S8_UINT, 0), "tree_target");
        // Two slots (map: swapchain pass + fade layer pass); a third is refused; re-targeting slot 1 keeps slot 0.
        require(pass.target(VulkanTreePass::slots, target.renderPass, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_D24_UNORM_S8_UINT, 0)
                == VK_ERROR_INITIALIZATION_FAILED, "tree_slot_out_of_range_accepted");
        check(pass.target(1, target.renderPass, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_D24_UNORM_S8_UINT, 0), "tree_target_slot1");
        require(pass.targeted(0) && pass.targeted(1), "tree_retarget_dropped_other_slot");
        require(!pass.astc() && pass.texture(std::vector<uint8_t>(32, 0)) == 0, "tree_texture_without_astc");
        bool badPush = false;
        try { make_tree_push(size, size, 0, 0, 0, 0, 1, 1, 3, .62f, .38f); } catch (const std::invalid_argument&) { badPush = true; }
        require(badPush, "tree_bad_height_mode_accepted");

        // Upload: per draw mesh, swapped-colour mesh, instances (guarded ranges, read back after the first frame).
        std::vector<std::vector<uint8_t>*> sources;
        for (auto& d : draws) { sources.push_back(&d.mesh); sources.push_back(&d.swapped); sources.push_back(&groups[d.group].instances); }
        scope.buffers.resize(sources.size()); scope.copies.resize(sources.size());
        std::vector<VulkanTreeBinding> bind(sources.size());
        for (size_t i = 0; i < sources.size(); ++i) {
            check(memory.upload(*sources[i], VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, scope.buffers[i]), "tree_vertex_upload");
            check(memory.readback(scope.buffers[i].size, scope.copies[i]), "tree_vertex_readback");
            bind[i] = {scope.buffers[i].buffer, scope.buffers[i].offset, sources[i]->size()};
        }
        std::vector<uint64_t> glMesh, glInstances;
        for (auto& d : draws) {
            glMesh.push_back(gles.renderer->addTreeMesh(d.mesh, {}));
            glInstances.push_back(gles.renderer->addTreeInstances(groups[d.group].instances, true));
        }
        bool badBytes = false;
        try {
            VulkanTreeBinding cut = bind[0]; cut.bytes -= 4;
            pass.draw(target.command, 0, size, size, cut, bind[2], 0, make_tree_push(size, size, 0, 0, 0, 0, 1, 1, 0, .62f, .38f));
        } catch (const std::invalid_argument&) { badBytes = true; }
        require(badBytes, "tree_partial_vertex_accepted");

        const float clip[]{0, 0, 1, 1};
        const float tx = -static_cast<float>(size) / 2.f, ty = size + size / 2.f, unit = 2.f * size;
        auto flat = make_flat_push(size, size, 0, 0, 0, size, size, clip, 0, 0xff276fc0);
        // Abandoned recording: the white stand-in's copy is re-recorded, and a draw before any upload is refused.
        struct Abandoned {};
        bool abandoned = false;
        try { target.draw(flat, {}, [&](VkCommandBuffer command) { pass.encodeUploads(command); throw Abandoned{}; }); }
        catch (const Abandoned&) { abandoned = true; pass.discardRecording(); }
        require(abandoned && target.submittedSerial == 0, "tree_abandoned_submission");
        bool refused = false;
        try {
            target.draw(flat, [&](VkCommandBuffer command) {
                pass.draw(command, 0, size, size, bind[0], bind[2], 0, make_tree_push(size, size, 0, 0, tx, ty, unit, 1, 0, .62f, .38f));
            });
        } catch (const std::logic_error&) { refused = true; }
        require(refused && target.submittedSerial == 0, "tree_drew_before_upload");

        bool copied = false;
        size_t fenceGuards = 0;
        auto render = [&](const VulkanTreePush& push, unsigned orientation, int variant) {
            auto raw = target.draw(flat, [&](VkCommandBuffer command) {
                for (size_t i = 0; i < draws.size(); ++i) {
                    if (variant == 1 && i == largest) continue;
                    pass.draw(command, 0, size, size, bind[i * 3 + (variant == 2 ? 1 : 0)], bind[i * 3 + 2], 0, push);
                }
            }, [&](VkCommandBuffer command) {
                pass.encodeUploads(command);
                if (!copied) for (size_t i = 0; i < sources.size(); ++i) {
                    VkBufferCopy copy{0, 0, scope.buffers[i].size};
                    target.api.vkCmdCopyBuffer(command, scope.buffers[i].buffer, scope.copies[i].buffer, 1, &copy);
                }
            }, [&](uint64_t serial) {
                pass.submitted(serial);
                require(!pass.releaseTarget(serial - 1) && !pass.shutdown(serial - 1), "tree_freed_unobserved_reader");
                ++fenceGuards;
            });
            if (!copied) {
                for (size_t i = 0; i < sources.size(); ++i) {
                    check(memory.invalidate(scope.copies[i]), "tree_invalidate"); target.bytes(*sources[i], scope.copies[i]);
                }
                copied = true;
            }
            pass.collect(target.completedSerial);
            return presentedImage(raw, orientation);
        };

        struct Case { int mode; std::array<float, 2> angle; unsigned orientation; bool clampLift; };
        std::vector<Case> matrix;
        const std::array<float, 2> angles[]{{0, 0}, {.65f, .45f}, {.9f, -1.2f}};
        for (int mode = 0; mode < 3; ++mode) for (auto angle : angles) for (unsigned o = 0; o < 8; ++o) matrix.push_back({mode, angle, o, false});
        for (auto angle : angles) for (unsigned o = 0; o < 8; ++o) matrix.push_back({0, angle, o, true});
        size_t cases = 0, nonblank = 0, exact = 0, rawPixels = 0, coveragePixels = 0, shadingPixels = 0, saved = 0;
        size_t negatives = 0, colourNegatives = 0;
        int maxDelta = 0;
        std::set<size_t> only;   // diagnostic: TREE_CASES=17,80 runs only those matrix indices (ids stay the full-run ids)
        if (const char* list = std::getenv("TREE_CASES")) {
            std::stringstream in(list); std::string item;
            while (std::getline(in, item, ',')) if (!item.empty()) only.insert(std::stoul(item));
        }
        for (const auto& test : matrix) {
            const size_t index = static_cast<size_t>(&test - matrix.data());
            if (!only.empty() && !only.count(index)) continue;
            const float lift = test.clampLift ? 40.f : unit / build_map_camera(size, size, test.angle[0], test.angle[1]).distance;
            auto push = make_tree_push(size, size, test.angle[0], test.angle[1], tx, ty, unit, lift, test.mode, .62f, .38f,
                                       static_cast<VkSurfaceTransformFlagBitsKHR>(1u << test.orientation));
            auto actual = render(push, test.orientation, 0);
            auto expected = gles.draw(test.angle[0], test.angle[1], tx, clip, 0, [&](TileGpuRenderer& renderer, uint64_t) {
                DaVinciLighting light; light.groundRelative = test.mode == 1;
                renderer.setDaVinciLighting(light);
                for (size_t i = 0; i < draws.size(); ++i)
                    renderer.drawTrees(glMesh[i], glInstances[i], tx, ty, unit, lift, false, test.mode != 0, .62f, .38f);
                renderer.endBuildings();
            });
            const auto d = compare(actual, expected);
            if (d.visibleA && d.visibleB) ++nonblank;
            if (!d.pixels) ++exact;
            rawPixels += d.pixels; coveragePixels += d.coverage; shadingPixels += d.shading; maxDelta = std::max(maxDelta, d.maxDelta);
            if (d.pixels) {
                std::cout << "TREE_DIFFERENCE case=" << index << " mode=" << test.mode << " pitch=" << test.angle[0]
                          << " bearing=" << test.angle[1] << " orientation=" << test.orientation << " lift=" << lift
                          << " pixels=" << d.pixels << " coverage=" << d.coverage << " shading=" << d.shading
                          << " max_delta=" << d.maxDelta << " visible_vk=" << d.visibleA << " visible_gl=" << d.visibleB << '\n';
                if (saved < 8) {
                    savePpm(output + "/tree-case-" + std::to_string(index) + "-vulkan.ppm", actual);
                    savePpm(output + "/tree-case-" + std::to_string(index) + "-gles.ppm", expected);
                    ++saved;
                }
            }
            require(render(push, test.orientation, 0) == actual, "tree_repeat_changed");
            if (compare(render(push, test.orientation, 1), expected).pixels > d.pixels) ++negatives;
            if (compare(render(push, test.orientation, 2), expected).pixels > d.pixels) ++colourNegatives;
            ++cases;
        }
        require(!pass.releaseTarget(target.completedSerial - 1), "tree_released_unobserved_pipeline");
        require(pass.releaseTarget(target.completedSerial) && !pass.targeted(0) && !pass.targeted(1), "tree_release_target");
        check(pass.target(0, target.renderPass, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_D24_UNORM_S8_UINT, target.completedSerial), "tree_recreate_target");
        std::cout << "TREE_COUNTS cases=" << cases << " nonblank=" << nonblank << " exact=" << exact << " raw_pixels=" << rawPixels
                  << " coverage_pixels=" << coveragePixels << " shading_pixels=" << shadingPixels << " max_delta=" << maxDelta
                  << " omitted_group_negatives=" << negatives << " colour_negatives=" << colourNegatives << " fence_guards=" << fenceGuards
                  << " astc_vk_feature=" << astcDevice << " gl_version=\"" << (glVersion ? glVersion : "?") << "\" textured=NOT_RUN\n";
        require(nonblank == cases, "tree_blank_case");
        require(negatives == cases && colourNegatives == cases, "tree_negative_control_not_detected");
        std::cout << "VULKAN_TREE_CHECK cases=" << cases << " groups=" << draws.size() << " instances=" << drawnInstances
                  << " modes=legacy,ground,absolute clamp_cases=24 orientations=8 repeat bytes guards abandoned_rerecord"
                  << " pixel_parity=" << (exact == cases ? "EXACT" : "DIFFERS(reported, not gated)") << '\n';
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
