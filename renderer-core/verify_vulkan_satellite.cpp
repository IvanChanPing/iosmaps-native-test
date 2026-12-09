#include "verify_vulkan_path_common.hpp"
#include "vulkan_satellite.hpp"
#include "vulkan_map.hpp"
#include <cstdlib>

// Purpose: host GPU check of Build 2 Step 9 VulkanSatellitePass (Satellite mode on the Vulkan map, 2026-12-10).
// Invocation: verify_vulkan_satellite <real fixture dir> (step05-checks/real-flat; its fill only builds the shared
// Target/GLES oracle and is never drawn here); the image is a synthetic 5-bit-exact 256x256 texture.
// Contract: real llvmpipe Vulkan vs the unchanged GLES program strings of SatelliteTiles (GlesGpu.ensureProgram), same
// RGB5_A1 upload + glGenerateMipmap + LINEAR_MIPMAP_LINEAR/LINEAR/CLAMP, same camera (TileGpuRenderer::cameraPx after
// begin). Cases: 3 cameras x 8 surface orientations x {exact tile magnified, ancestor crop, minified (mip levels)}, for
// both Vulkan formats (R5G5B5A1 when the device supports it, forced RGBA8). Each Vulkan format is compared with the GLES
// branch that uploads the same bytes: R5G5B5A1 vs GLES RGB5_A1, RGBA8 vs the GLES RGBA8 fallback (SatelliteTiles upload).
// Tolerance: 1/255 per channel, no pixel-count budget. Measured 2026-12-10: flat camera exact; pitched cameras max 1 on
// up to 81 px. Basis (read 2026-12-10): llvmpipe rounds every linear-filter lerp back to 8 bits (mesa-dev 2019-April
// 217896, R. Scheidegger), and the Khronos GLES3 texture-filtering conformance test accepts linear results within
// colorBits-2 bits (es3fTextureFilteringTests.cpp, computeFixedPointThreshold ~2^-6 = ~4/255 for RGBA8). 1/255 is my
// choice, tighter than that bound. Also: a missing id is skipped, a removed texture survives until its last submit is
// reported complete, uploads recorded into a never-submitted command buffer are recorded again. VulkanMapPass wiring
// (2026-12-10): satUpload -> encodeUploads before the pass -> encode draws the quads with the map's pitch/bearing (vs GLES),
// frame() clears the quad list, satRemove frees after the fence. Not covered: Vulkan RGBA8 (device lacks R5G5B5A1) vs GLES RGB5_A1 (driver accepted it) differs by
// up to 7/255 in minified tiles (measured), because GLES rounds each mip level to 5 bits.
// Verification: this file IS the check; Android/WSI behaviour is the CI/phone gate.
namespace {
constexpr uint32_t tex = 256;
struct Pixels { std::vector<uint8_t> rgb5551, rgba8; };
Pixels pattern() {
    Pixels p; p.rgb5551.resize(tex * tex * 2); p.rgba8.resize(tex * tex * 4);
    for (uint32_t y = 0; y < tex; ++y) for (uint32_t x = 0; x < tex; ++x) {
        uint32_t r = (x * 31) / (tex - 1), g = (y * 31) / (tex - 1), b = ((x / 16 + y / 16) & 1) ? 31 : 4;
        uint16_t v = static_cast<uint16_t>(r << 11 | g << 6 | b << 1 | 1);
        std::memcpy(p.rgb5551.data() + (y * tex + x) * 2, &v, 2);
        auto e = [](uint32_t c5) { return static_cast<uint8_t>((c5 * 255 + 15) / 31); };
        uint8_t* o = p.rgba8.data() + (y * tex + x) * 4; o[0] = e(r); o[1] = e(g); o[2] = e(b); o[3] = 255;
    }
    return p;
}
struct GlSat {
    GLuint program = 0, vao = 0, texture = 0; GLint camera = -1, tile = -1, uv = -1;
    GlSat(const Pixels& p, bool rgba8) {
        auto compile = [](GLenum type, const char* src) {
            GLuint s = glCreateShader(type); glShaderSource(s, 1, &src, nullptr); glCompileShader(s);
            GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok); require(ok, "GLES sat shader compile"); return s;
        };
        // Exact strings of SatelliteTiles.GlesGpu.ensureProgram.
        GLuint vs = compile(GL_VERTEX_SHADER, "#version 300 es\nuniform mat4 camera; uniform vec4 tile; uniform vec4 uv; out highp vec2 tex;\n"
            "void main(){ vec2 p=vec2(float(gl_VertexID&1),float(gl_VertexID>>1));"
            "tex=uv.xy+p*uv.zw; gl_Position=camera*vec4(tile.xy+vec2(p.x,-p.y)*tile.z,0.,1.);}");
        GLuint fs = compile(GL_FRAGMENT_SHADER, "#version 300 es\nprecision highp float; in vec2 tex; uniform sampler2D image; out vec4 colour;"
            "void main(){colour=vec4(texture(image,tex).rgb,1.);}");
        program = glCreateProgram(); glAttachShader(program, vs); glAttachShader(program, fs); glLinkProgram(program);
        GLint linked = 0; glGetProgramiv(program, GL_LINK_STATUS, &linked); require(linked, "GLES sat link");
        glDeleteShader(vs); glDeleteShader(fs);
        camera = glGetUniformLocation(program, "camera"); tile = glGetUniformLocation(program, "tile"); uv = glGetUniformLocation(program, "uv");
        glUseProgram(program); glUniform1i(glGetUniformLocation(program, "image"), 0);
        glGenVertexArrays(1, &vao);
        glGenTextures(1, &texture); glBindTexture(GL_TEXTURE_2D, texture); glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (rgba8) glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tex, tex, 0, GL_RGBA, GL_UNSIGNED_BYTE, p.rgba8.data());
        else glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB5_A1, tex, tex, 0, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, p.rgb5551.data());
        glGenerateMipmap(GL_TEXTURE_2D);
        require(glGetError() == GL_NO_ERROR, "GLES sat texture");
    }
    ~GlSat() { glDeleteTextures(1, &texture); glDeleteVertexArrays(1, &vao); glDeleteProgram(program); }
    void quad(TileGpuRenderer& renderer, const VulkanSatelliteDraw& d) {
        glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST); glDisable(GL_SCISSOR_TEST);
        glUseProgram(program); glBindVertexArray(vao);
        glUniformMatrix4fv(camera, 1, GL_FALSE, renderer.cameraPx()); glActiveTexture(GL_TEXTURE0);
        glUniform4f(tile, d.x, d.y, d.span, 0); glUniform4f(uv, d.u, d.v, d.du, d.dv);
        glBindTexture(GL_TEXTURE_2D, texture); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindVertexArray(0);
    }
};
struct Diff { size_t over = 0; int max = 0; };
Diff compare(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int tolerance) {
    require(a.size() == b.size(), "image sizes");
    Diff d;
    for (size_t i = 0; i < a.size(); i += 4) {
        int m = 0; for (int c = 0; c < 4; ++c) m = std::max(m, std::abs(int(a[i + c]) - int(b[i + c])));
        d.max = std::max(d.max, m); if (m > tolerance) ++d.over;
    }
    return d;
}
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        Pixels pixels = pattern();
        VulkanFlatGeometry fill{read(std::string(argv[1]) + "/fill.vertices"), {}, false, false};   // Target needs one; never drawn
        Target target; target.initialize(fill, true);   // colour + D24S8, like the production swapchain pass
        GlesTarget gles(fill);
        const VulkanSatelliteDraw shapes[] = {
            {1, -200, 200, 400, 0, 0, 1, 1},            // exact tile, magnified (256 texels over 400 px)
            {1, -200, 200, 400, 0.5f, 0.25f, 0.25f, 0.25f},   // nearest-ancestor crop (factor 4)
            {1, -50, 50, 100, 0, 0, 1, 1},              // minified: samples the generated mip levels
        };
        int cases = 0, failed = 0, uncaught = 0; size_t formats = 0; std::string formatNames;
        for (bool allowPacked : {true, false}) {
            VulkanSatellitePass sat;
            check(sat.initialize(target.physical, target.device, target.pass->memory(), allowPacked), "sat_initialize");
            const bool packed = sat.packedFormat() != VK_FORMAT_UNDEFINED;
            if (allowPacked && !packed) { sat.shutdown(); formatNames += "rgb5551_unsupported "; continue; }
            formatNames += packed ? "rgb5551 " : "rgba8 "; ++formats;
            check(sat.target(target.renderPass), "sat_target");
            uint64_t bytes = sat.upload(1, tex, tex, pixels.rgb5551.data(), pixels.rgb5551.size(), pixels.rgba8.data(), pixels.rgba8.size());
            uint64_t expect = 0; for (uint32_t s = tex; ; s /= 2) { expect += uint64_t(s) * s * (packed ? 2 : 4); if (s == 1) break; }
            require(bytes == expect, "full mip-chain byte accounting");
            bool duplicateThrown = false;
            try { sat.upload(1, tex, tex, pixels.rgb5551.data(), pixels.rgb5551.size(), pixels.rgba8.data(), pixels.rgba8.size()); }
            catch (const std::invalid_argument&) { duplicateThrown = true; }
            require(duplicateThrown, "duplicate id accepted");
            // Abandoned recording: record the upload into a command buffer that is never submitted; the first real frame
            // must record it again (otherwise it would sample a never-written image and fail the comparison below).
            check(target.api.vkResetCommandPool(target.device, target.pool, 0), "abandoned_reset");
            VkCommandBufferBeginInfo abandoned{}; abandoned.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            check(target.api.vkBeginCommandBuffer(target.command, &abandoned), "abandoned_begin");
            sat.encodeUploads(target.command);
            check(target.api.vkEndCommandBuffer(target.command), "abandoned_end");
            GlSat glsat(pixels, !packed);   // the GLES branch that uploads the same bytes
            const int tolerance = 1;
            uint64_t lastSatUse = 0;
            for (auto angle : {std::array<float, 2>{0, 0}, std::array<float, 2>{0.6f, 0.45f}, std::array<float, 2>{0.9f, -1.2f}})
            for (unsigned orientation = 0; orientation < 8; ++orientation)
            for (const auto& shape : shapes) {
                auto transform = static_cast<VkSurfaceTransformFlagBitsKHR>(1u << orientation);
                const float full[4]{0, 0, 1, 1};
                auto flat = make_flat_push(size, size, angle[0], angle[1], 0, size, size, full, 0, 0xff276fc0);
                sat.frame({shape, VulkanSatelliteDraw{99, 0, 0, 10, 0, 0, 1, 1}});   // id 99 never uploaded: skipped
                auto before = [&](VkCommandBuffer command) { sat.encodeUploads(command); };
                auto record = [&](VkCommandBuffer command) {
                    sat.draw(command, size, size, size, size, transform, angle[0], angle[1]);
                };
                auto submitted = [&](uint64_t serial) { sat.submitted(serial); };
                auto raw = target.draw(flat, record, before, submitted);
                lastSatUse = target.submittedSerial;   // this frame drew id 1
                sat.collect(target.completedSerial);
                auto actual = presentedImage(raw, orientation);
                auto expected = gles.draw(angle[0], angle[1], 0, full, 0, [&](TileGpuRenderer& renderer, uint64_t) { glsat.quad(renderer, shape); });
                Diff d = compare(actual, expected, tolerance);
                if (d.over) {
                    ++failed;
                    std::cout << "SAT_DIFFERENCE format=" << (packed ? "rgb5551" : "rgba8") << " camera=" << angle[0] << ',' << angle[1]
                              << " orientation=" << orientation << " span=" << shape.span << " u=" << shape.u << " over=" << d.over << " max=" << d.max << '\n';
                }
                sat.frame({});   // negative control: the same frame without its quad must fail the comparison
                auto dropped = presentedImage(target.draw(flat, record, before, submitted), orientation);
                sat.collect(target.completedSerial);
                if (compare(dropped, expected, tolerance).over == 0) ++uncaught;
                ++cases;
            }
            require(sat.stats().find(" missing=0") == std::string::npos, "missing texture not counted");
            // Fence-safe removal (per-resource last-use serial, the wgpu-core ResourceInfo::submission_index model): the last
            // frame that drew id 1 was lastSatUse (the dropped-quad frame after it did not). A completion report one serial
            // short of it must keep the image; the report that covers it frees it.
            sat.remove(1);
            require(sat.stats().find(" retired=1") != std::string::npos, "removed texture not retired");
            sat.collect(lastSatUse - 1);
            require(sat.stats().find(" retired=1") != std::string::npos, "texture freed before its last submit completed");
            sat.collect(lastSatUse);
            require(sat.stats().find(" retired=0") != std::string::npos, "completed texture not freed");
            target.api.vkDeviceWaitIdle(target.device);
            if (target.pool) target.api.vkResetCommandPool(target.device, target.pool, 0);
            std::cout << sat.stats() << '\n';
            sat.shutdown();
        }
        require(formats >= 1, "no satellite format exercised");
        // VulkanMapPass wiring: the same pass owned by the map, on the map's allocator and the map's frame camera.
        int mapCases = 0;
        {
            VulkanMapPass map(7, 64ull << 20);
            struct Scope {
                Target& target; VulkanMapPass& map;
                ~Scope() {
                    target.api.vkDeviceWaitIdle(target.device);
                    if (target.pool) target.api.vkResetCommandPool(target.device, target.pool, 0);
                    map.completed(target.submittedSerial);
                    if (!map.shutdown(false)) std::cerr << "MAP_SHUTDOWN_DEFERRED\n";
                }
            } scope{target, map};
            check(map.initialize(target.instance, target.physical, target.device), "map_initialize");
            require(map.stencilFormat() == VK_FORMAT_D24_UNORM_S8_UINT, "host stencil choice differs from the target pass");
            check(map.target(target.renderPass, size, size), "map_target");
            map.satUpload(5, tex, tex, pixels.rgb5551.data(), pixels.rgb5551.size(), pixels.rgba8.data(), pixels.rgba8.size());
            GlSat glsat(pixels, map.satelliteStats().find("format=rgba8") != std::string::npos);
            const float full[4]{0, 0, 1, 1};
            auto before = [&](VkCommandBuffer command) { check(map.encodeUploads(command), "map_encode_uploads"); };
            auto record = [&](VkCommandBuffer command) { map.encode(command, size, size, size, size, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR); };
            auto submitted = [&](uint64_t serial) { map.submitted(serial); };
            auto frame = [&](float pitch, float bearing, bool quad, const VulkanSatelliteDraw& shape) {
                map.frame(pitch, bearing, 0xff515151, {});
                if (quad) map.satFrame({shape});
                auto raw = target.draw(make_flat_push(size, size, pitch, bearing, 0, size, size, full, 0, 0xff276fc0), record, before, submitted);
                map.completed(target.completedSerial); map.pump();
                return raw;
            };
            for (auto angle : {std::array<float, 2>{0, 0}, std::array<float, 2>{0.6f, 0.45f}, std::array<float, 2>{0.9f, -1.2f}}) {
                VulkanSatelliteDraw shape{5, -200, 200, 400, 0, 0, 1, 1};
                auto actual = frame(angle[0], angle[1], true, shape);
                auto expected = gles.draw(angle[0], angle[1], 0, full, 0, [&](TileGpuRenderer& renderer, uint64_t) { glsat.quad(renderer, shape); });
                Diff d = compare(actual, expected, 1);
                if (d.over) { ++failed; std::cout << "MAP_SAT_DIFFERENCE camera=" << angle[0] << ',' << angle[1] << " over=" << d.over << " max=" << d.max << '\n'; }
                // The next frame without satFrame draws no quad (frame() cleared the list): plain background.
                auto cleared = frame(angle[0], angle[1], false, shape);
                require(cleared == gles.draw(angle[0], angle[1], 0, full, 0, [](TileGpuRenderer&, uint64_t) {}), "map kept last frame's satellite quads");
                ++mapCases;
            }
            require(failed == 0, "map satellite comparison failed; differences printed above");
            map.satRemove(5);
            frame(0, 0, false, VulkanSatelliteDraw{});   // pump() after this frame's fence collects the removed texture
            require(map.satelliteStats().find("textures=0 retired=0") != std::string::npos, "map did not free the removed satellite texture");
            std::cout << map.satelliteStats() << '\n';
        }
        require(failed == 0, "satellite image comparison failed; differences printed above");
        require(uncaught == 0, "dropped satellite quad not detected");
        std::cout << "VULKAN_SATELLITE_PASS cases=" << cases << " formats=" << formatNames
                  << "tolerance=1/255(own_choice,CTS_bound~4/255) cameras=3 orientations=8 shapes=exact,ancestor_crop,minified negative=dropped_quad missing_skip fence_retire abandoned_rerecord map_cases=" << mapCases << " map_clears_quads map_frees\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL " << error.what() << '\n'; return 1; }
}
