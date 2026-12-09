// Purpose: reuse the existing actual Vulkan/GLES targets, readback and presentation transform.
// Invocation: verify_vulkan_building <real buildings.vmp4> <existing real-flat fixture directory> <output directory>.
// Contract: production building_mesh, both original byte layouts, original material colours from
// verify_davinci, and unchanged GLES drawBuildings are the oracle. Positive images compare every
// RGBA byte with no colour tolerance; deliberate omitted draws must be detected. Output images
// retain failures for investigation, not for modifying expected pixels or inputs.
#define main verify_opaque_flat_entry
#include "verify_vulkan_flat.cpp"
#undef main
#include "vulkan_building.hpp"
#include "bldg142.hpp"

namespace {
struct BuildingScope {
    Target& target;
    VulkanBuildingPass pass;
    VulkanMemory::Buffer vertices[2], copies[2];
    explicit BuildingScope(Target& value) : target(value) {}
    // Purpose: settle the isolated test device before releasing all building resources.
    // Invocation: success or exception. Contract: this wait is host-test-only; production
    // callers use observed serials, not an idle wait. Verification: guarded shutdown below.
    ~BuildingScope() {
        target.api.vkDeviceWaitIdle(target.device);
        if (target.pool) target.api.vkResetCommandPool(target.device,target.pool,0);
        pass.discardRecording(); pass.shutdown(UINT64_MAX);
        for (auto& b : copies) target.pass->memory().destroy(b);
        for (auto& b : vertices) target.pass->memory().destroy(b);
    }
};
void keepImage(const std::string& path, const std::vector<uint8_t>& image) {
    std::ofstream out(path,std::ios::binary);
    if (!out) throw std::runtime_error("building_evidence_output");
    out << "P6\n" << size << ' ' << size << "\n255\n";
    for (size_t p = 0; p < image.size(); p += 4) out.write(reinterpret_cast<const char*>(image.data()+p),3);
    if (!out) throw std::runtime_error("building_evidence_write");
}
}

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    try {
        std::string fixtures = argv[2], output = argv[3];
        VulkanFlatGeometry flatGeometry{read(fixtures+"/fill.vertices"),{},false,false};
        auto tile = read(argv[1]);
        std::vector<uint8_t> bytes[2];
        building_mesh(tile,{},bytes[0],&bytes[1]);
        require(!bytes[0].empty() && !bytes[1].empty(),"real_building_fixture_empty");
        VulkanBuildingMesh meshes[]{VulkanBuildingMesh::describe(bytes[0],false),VulkanBuildingMesh::describe(bytes[1],true)};
        require(meshes[0].count == meshes[1].count,"building_layout_vertex_count");
        std::vector<uint32_t> palette;
        for (uint64_t id : meshes[1].materials) {
            // Actual fetched material colours already asserted by verify_davinci.cpp, not invented test albedos.
            if (id == 1225542048598196492ull) palette.push_back(0xfff7f7f1u);
            else if (id == 1225542048598202226ull) palette.push_back(0xfffff8e8u);
            else throw std::runtime_error("unmapped_real_building_material");
        }
        require(!palette.empty(),"no_real_material_palette");
        // Optional diagnostic uses the native GL clip-depth contract, without changing fixture/camera.
        const bool probeDepth = std::getenv("BUILDING_DEPTH_CLIP_CONTROL") != nullptr;
        VkPhysicalDeviceDepthClipControlFeaturesEXT depthFeature{};
        depthFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT;
        std::vector<const char*> extensions;
        Target target; target.initialize(flatGeometry,true,[&](VkPhysicalDevice physical,VkDeviceCreateInfo& info) {
            if (!probeDepth) return;
            uint32_t count = 0;
            check(vkEnumerateDeviceExtensionProperties(physical,nullptr,&count,nullptr),"depth_extension_count");
            std::vector<VkExtensionProperties> available(count);
            check(vkEnumerateDeviceExtensionProperties(physical,nullptr,&count,available.data()),"depth_extensions");
            bool supported = false;
            for (const auto& extension : available)
                if (!std::strcmp(extension.extensionName,VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) supported = true;
            if (supported) {
                VkPhysicalDeviceFeatures2 features{}; features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                features.pNext = &depthFeature; vkGetPhysicalDeviceFeatures2(physical,&features);
                supported = depthFeature.depthClipControl;
            }
            std::cout << "BUILDING_DEPTH_CLIP_CONTROL " << (supported ? "SUPPORTED" : "UNSUPPORTED") << std::endl;
            require(supported,"depth_clip_control_probe_unsupported");
            for (uint32_t i = 0; i < info.enabledExtensionCount; ++i) extensions.push_back(info.ppEnabledExtensionNames[i]);
            extensions.push_back(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
            info.enabledExtensionCount = static_cast<uint32_t>(extensions.size()); info.ppEnabledExtensionNames = extensions.data();
            depthFeature.pNext = const_cast<void*>(info.pNext); info.pNext = &depthFeature;
        });
        GlesTarget gles(flatGeometry);
        BuildingScope scope(target);
        auto& pass = scope.pass; auto& memory = target.pass->memory();
        check(pass.initialize(target.physical,target.device,memory,probeDepth),"building_initialize");
        require(pass.target(target.renderPass,VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_S8_UINT,0)==VK_ERROR_FORMAT_NOT_SUPPORTED,
                "building_accepted_stencil_without_depth");
        check(pass.target(target.renderPass,VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_D24_UNORM_S8_UINT,0),"building_target");
        uint64_t glIds[2]{};
        VulkanBuildingBinding bindings[2];
        for (int i = 0; i < 2; ++i) {
            check(memory.upload(bytes[i],VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,scope.vertices[i]),"building_vertex_upload");
            check(memory.readback(scope.vertices[i].size,scope.copies[i]),"building_vertex_readback");
            bindings[i] = {scope.vertices[i].buffer,scope.vertices[i].offset,bytes[i].size(),true};
            glIds[i] = gles.renderer->addBuildings(bytes[i],i!=0);
            require(gles.renderer->buildingMaterials(glIds[i])==meshes[i].materials,"building_material_order_changed");
        }
        bool badRejected = false;
        auto malformed = bytes[0]; malformed.pop_back();
        try { VulkanBuildingMesh::describe(malformed,false); } catch (const std::invalid_argument&) { badRejected = true; }
        require(badRejected,"building_bad_stride_accepted");
        DaVinciLighting light;
        require(pass.prepareFrame(2,0,light)==VK_ERROR_INITIALIZATION_FAILED,"building_bad_slot_accepted");
        size_t cases = 0, failures = 0, negatives = 0, fenceGuards = 0, nonblank = 0;
        bool copied = false;
        const float clip[]{0,0,1,1};
        // The reused target width is unsigned: convert before negation to keep the camera over the real tile.
        const float tx = -static_cast<float>(size)/2.f, ty = size+size/2.f, unit = 2.f*size;
        require(tx < 0 && tx > -static_cast<float>(size),"building_test_camera_placement");
        auto flat = make_flat_push(size,size,0,0,0,size,size,clip,0,0xff276fc0);
        // Exercise the real failed-recording owner path before any cube upload is submitted.
        check(pass.prepareFrame(0,0,light),"building_prepare_abandoned");
        struct AbandonedRecording {};
        bool abandoned = false;
        try {
            target.draw(flat,{},[&](VkCommandBuffer command) {
                pass.encodeUploads(command); throw AbandonedRecording{};
            });
        } catch (const AbandonedRecording&) { abandoned = true; pass.discardRecording(); }
        require(abandoned && target.submittedSerial==0,"building_abandoned_submission");
        // Two real tiles share a frame UBO but have different AO radii. Their signed16 XY
        // bounds and bearing0 keep them on separate viewport halves; verify that coverage too.
        auto aoPair = [&](float leftRadius, float rightRadius, bool reverse, int selection, float fallback) {
            DaVinciLighting tileLight; tileLight.flatLook = false; tileLight.aoRadius = fallback;
            uint32_t slot = static_cast<uint32_t>(target.submittedSerial % 2);
            check(pass.prepareFrame(slot,target.completedSerial,tileLight),"building_pair_prepare");
            VulkanBuildingPush pushes[]{
                make_building_push(size,size,.65f,0,64,320,64,.001f,true),
                make_building_push(size,size,.65f,0,384,320,64,.001f,true)};
            pushes[0].aoRadius = leftRadius; pushes[1].aoRadius = rightRadius;
            auto image = target.draw(flat,[&](VkCommandBuffer command) {
                for (int n = 0; n < 2; ++n) {
                    int i = reverse ? 1-n : n;
                    if (selection & (1 << i)) pass.draw(command,slot,size,size,bindings[1],meshes[1],pushes[i],palette);
                }
            },[&](VkCommandBuffer command) { pass.encodeUploads(command); },
              [&](uint64_t serial) { pass.submitted(slot,serial); });
            pass.collect(target.completedSerial); return image;
        };
        auto aoA = aoPair(0,0,false,3,0), aoB = aoPair(.5f,.5f,false,3,0);
        auto aoMixed = aoPair(0,.5f,false,3,0);
        require(aoPair(0,.5f,true,3,0)==aoMixed,"building_per_draw_ao_order");
        require(aoPair(-1,-1,false,3,0)==aoA && aoPair(-1,-1,false,3,.5f)==aoB,"building_ao_fallback_changed");
        auto leftOnly = aoPair(0,0,false,1,0), rightOnly = aoPair(0,0,false,2,0);
        size_t changedLeft = 0, changedRight = 0;
        const uint8_t background[]{249,245,237,255};
        for (size_t p = 0; p < aoMixed.size(); p += 4) {
            bool left = (p/4)%size < size/2;
            require(!std::memcmp((left ? rightOnly : leftOnly).data()+p,background,4),"building_ao_test_tiles_overlap");
            require(!std::memcmp(aoMixed.data()+p,(left ? aoA : aoB).data()+p,4),"building_per_draw_ao_overwritten");
            if (std::memcmp(aoA.data()+p,aoB.data()+p,4)) { if (left) ++changedLeft; else ++changedRight; }
        }
        require(changedLeft && changedRight,"building_ao_controls_no_visible_effect");
        std::cout << "BUILDING_PER_DRAW_AO_PASS left_changed=" << changedLeft << " right_changed=" << changedRight
                  << " mixed_exact reverse_exact inherited_exact" << std::endl;
        // Preserve the original144 cases and their evidence IDs; append24 clamp-branch cases.
        struct Case { int terrain,mode; std::array<float,2> angle; unsigned orientation; float lift; };
        std::vector<Case> matrix;
        for (int terrain = 0; terrain < 2; ++terrain)
        for (int mode = 0; mode < (terrain ? 5 : 1); ++mode)
        for (auto angle : {std::array<float,2>{0,0},std::array<float,2>{.65f,.45f},std::array<float,2>{.9f,-1.2f}})
        for (unsigned orientation = 0; orientation < 8; ++orientation)
            matrix.push_back({terrain,mode,angle,orientation,.001f});
        bool reachesClamp = false;
        for (size_t i = 0; i < bytes[0].size(); i += 12) {
            uint16_t height; std::memcpy(&height,bytes[0].data()+i+4,2);
            reachesClamp = reachesClamp || float(height)*.1f >= .9f;
        }
        require(reachesClamp,"real_fixture_does_not_exercise_height_clamp");
        for (auto angle : {std::array<float,2>{0,0},std::array<float,2>{.65f,.45f},std::array<float,2>{.9f,-1.2f}})
        for (unsigned orientation = 0; orientation < 8; ++orientation)
            matrix.push_back({0,0,angle,orientation,1.f});
        for (const auto& test : matrix) {
            int terrain = test.terrain, mode = test.mode;
            auto angle = test.angle; unsigned orientation = test.orientation; float lift = test.lift;
            light = {};
            if (mode == 2) { light.flatLook = false; light.aoRadius = .01f; }
            if (mode == 3) { light.enabled = false; light.groundRelative = false; }
            if (mode == 4) { light.flatLook = false; light.groundRelative = false; light.aoEnabled = false; }
            const auto& colours = mode == 0 ? std::vector<uint32_t>{} : palette;
            auto push = make_building_push(size,size,angle[0],angle[1],tx,ty,unit,lift,terrain!=0,
                static_cast<VkSurfaceTransformFlagBitsKHR>(1u << orientation));
            auto render = [&](bool draw) {
                uint32_t slot = static_cast<uint32_t>(target.submittedSerial % 2);
                check(pass.prepareFrame(slot,target.completedSerial,light),"building_prepare_frame");
                auto before = [&](VkCommandBuffer command) {
                    pass.encodeUploads(command);
                    if (!copied) for (int i = 0; i < 2; ++i) {
                        VkBufferCopy copy{0,0,scope.vertices[i].size};
                        target.api.vkCmdCopyBuffer(command,scope.vertices[i].buffer,scope.copies[i].buffer,1,&copy);
                    }
                };
                auto record = [&](VkCommandBuffer command) {
                    if (draw) pass.draw(command,slot,size,size,bindings[terrain],meshes[terrain],push,colours);
                };
                auto submitted = [&](uint64_t serial) {
                    pass.submitted(slot,serial);
                    // The device may already be finished, but the owner has not observed that serial yet.
                    require(pass.prepareFrame(slot,serial-1,light)==VK_NOT_READY,"building_reused_unobserved_uniform");
                    require(!pass.releaseTarget(serial-1) && !pass.shutdown(serial-1),"building_freed_unobserved_reader");
                    ++fenceGuards;
                };
                auto raw = target.draw(flat,record,before,submitted);
                if (!copied) {
                    for (int i = 0; i < 2; ++i) { check(memory.invalidate(scope.copies[i]),"building_invalidate"); target.bytes(bytes[i],scope.copies[i]); }
                    copied = true;
                }
                pass.collect(target.completedSerial);
                return presentedImage(raw,orientation);
            };
            auto actual = render(true);
            auto expected = gles.draw(angle[0],angle[1],tx,clip,0,[&](TileGpuRenderer& renderer,uint64_t) {
                renderer.setDaVinciLighting(light); renderer.drawBuildings(glIds[terrain],tx,ty,unit,lift,colours); renderer.endBuildings();
            });
            size_t different = 0, visible = 0;
            for (size_t p = 0; p < actual.size(); p += 4) {
                if (std::memcmp(actual.data()+p,expected.data()+p,4)) ++different;
                if (expected[p]!=249 || expected[p+1]!=245 || expected[p+2]!=237) ++visible;
            }
            if (visible) ++nonblank;
            if (different || !visible) {
                if (different) ++failures;
                std::cout << "BUILDING_DIFFERENCE case=" << cases << " terrain=" << terrain << " mode=" << mode
                          << " pitch=" << angle[0] << " bearing=" << angle[1] << " orientation=" << orientation
                          << " lift=" << lift << " pixels=" << different << " visible=" << visible << std::endl;
                keepImage(output+"/case-"+std::to_string(cases)+"-vulkan.ppm",actual);
                keepImage(output+"/case-"+std::to_string(cases)+"-gles.ppm",expected);
            }
            require(render(true)==actual,"building_repeat_changed");
            if (visible && render(false)!=expected) ++negatives;
            ++cases;
        }
        std::cout << "BUILDING_COUNTS cases=" << cases << " nonblank=" << nonblank << " negatives=" << negatives
                  << " mismatched=" << failures << " discarded_recording=" << abandoned << " clamp_cases=24" << std::endl;
        require(nonblank==cases && negatives==cases,"building_blank_or_omitted_draw_control");
        require(pass.releaseTarget(target.completedSerial),"building_release_target");
        check(pass.target(target.renderPass,VK_SAMPLE_COUNT_1_BIT,VK_FORMAT_D24_UNORM_S8_UINT,target.completedSerial),"building_recreate_target");
        std::cout << "BUILDING_TARGET_RECREATE_PASS" << std::endl;
        require(!failures,"building_pixel_comparison_failed");
        std::cout << "VULKAN_BUILDING_PASS cases=" << cases << " negative_controls=" << negatives << " fence_guards=" << fenceGuards
                  << " legacy_vertices=" << meshes[0].count << " terrain_vertices=" << meshes[1].count
                  << " materials=" << palette.size() << " orientations=8 bytes guards repeat lighting cube material_runs target_recreate\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
