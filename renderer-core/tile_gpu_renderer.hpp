#pragma once

#include "retained_gpu_buffer.hpp"
#include "flyover_scene.hpp"
#include "live_flyover.hpp"
#include "davinci_lighting.hpp"
#include "tmesh.hpp"
#include "native_tile.hpp"
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>

namespace iosmaps {

// Purpose: draw retained linear tile paths through GLES without replaying Canvas.
// Invocation: NativeGpuRenderer JNI calls on its GLSurfaceView render thread.
// Contract: tile coordinates/styles are supplied by the existing Java owners.
// Fill uses nonzero stencil winding; strokes union rectangles/analytic round disks.
// Clip, camera, width, colour and crosswalk mapping are uniforms, never vertex edits.
// This is an Android submission adapter, not a claim of Apple's shader parity.
// Verification: same owner is exercised by host EGL real-tile rendering tests;
// Android UI/seams/frame pacing remain subject to APK/Redroid acceptance.
class TileGpuRenderer {
public:
    TileGpuRenderer() : cover_(GL_ARRAY_BUFFER) {
        GLint stencil = 0;
        glGetIntegerv(GL_STENCIL_BITS, &stencil);
        if (stencil < 8) throw std::runtime_error("Tile renderer requires an eight-bit stencil buffer");
        const char* vertex = R"(#version 300 es
layout(location=0) in vec2 aPosition;
layout(location=1) in vec2 aOffset;
layout(location=2) in float aDisk;
uniform vec4 uTransform;
uniform float uRadius;
uniform mat4 uMVP;   // map camera (Claude 2026-12-01 pitch); at pitch 0 it reproduces the flat mapping exactly
out highp vec2 vTile;
out highp vec2 vOffset;
out highp float vDisk;
void main() {
    vTile = aPosition + aOffset * uRadius;
    vOffset = aOffset; vDisk = aDisk;
    gl_Position = uMVP * vec4(vTile * uTransform.xy + uTransform.zw, 0.0, 1.0);
})";
        const char* fragment = R"(#version 300 es
precision highp float;
in vec2 vTile;
in vec2 vOffset;
in float vDisk;
uniform vec4 uClip;
uniform vec4 uColour;
uniform vec4 uStripe;
uniform int uCover;
out vec4 colour;
void main() {
    if (vTile.x < uClip.x || vTile.y < uClip.y || vTile.x >= uClip.z || vTile.y >= uClip.w) discard;
    if (vDisk > 0.5 && dot(vOffset, vOffset) > 1.0) discard;
    if (uCover != 0 && uStripe.w != 0.0 && fract(dot(vTile, uStripe.xy) + uStripe.z) >= 0.5) discard;
    colour = uColour;
})";
        GLuint vs = shader(GL_VERTEX_SHADER, vertex);
        GLuint fs = 0;
        try {
            fs = shader(GL_FRAGMENT_SHADER, fragment);
            program_ = glCreateProgram();
            glAttachShader(program_, vs); glAttachShader(program_, fs); glLinkProgram(program_);
            GLint linked = 0; glGetProgramiv(program_, GL_LINK_STATUS, &linked);
            if (!linked) {
                std::array<char, 4096> log{}; glGetProgramInfoLog(program_, log.size(), nullptr, log.data());
                throw std::runtime_error(std::string("Tile program link: ") + log.data());
            }
            glDeleteShader(vs); vs = 0; glDeleteShader(fs); fs = 0;
            transform_ = location("uTransform"); radius_ = location("uRadius"); clip_ = location("uClip");
            colour_ = location("uColour"); stripe_ = location("uStripe"); coverMode_ = location("uCover");
            mvpLoc_ = location("uMVP");
            const float quad[] = {0,0, 1,0, 0,1, 1,1};
            std::vector<std::uint8_t> bytes(4 * kStride, 0);
            for (int v = 0; v < 4; ++v) std::memcpy(bytes.data() + v * kStride, quad + 2 * v, 2 * sizeof(float));
            cover_.replace(std::move(bytes)); cover_.upload();
            glGenVertexArrays(1, &vao_); check("Tile renderer initialization");
        } catch (...) {
            if (vs) glDeleteShader(vs);
            if (fs) glDeleteShader(fs);
            if (program_) glDeleteProgram(program_);
            cover_.release();
            throw;
        }
    }
    TileGpuRenderer(const TileGpuRenderer&) = delete;
    TileGpuRenderer& operator=(const TileGpuRenderer&) = delete;

    // Purpose: retain one prepared path, uploading only on its first draw.
    // Invocation: renderer sees a new TilePath identity; native copies immutable bytes.
    // Contract: unique monotonically increasing IDs; stride/count checked before insert.
    // Verification: host driver rendering/reuse; JNI conversion checked source-side.
    // Legacy 5-float (20-byte) vertices, kept for the host verifiers: converted to the compact layout, not indexed.
    std::uint64_t add(std::vector<std::uint8_t> bytes, bool stroke) {
        if (bytes.size() % (5 * sizeof(float)) != 0) throw std::invalid_argument("Invalid retained tile vertex stride/count");
        const std::size_t n = bytes.size() / (5 * sizeof(float));
        std::vector<std::uint8_t> packed(n * kStride, 0);
        for (std::size_t i = 0; i < n; ++i) {
            float v[5]; std::memcpy(v, bytes.data() + i * 5 * sizeof(float), sizeof(v));
            std::uint8_t* out = packed.data() + i * kStride;
            std::memcpy(out, v, 2 * sizeof(float));
            out[8] = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::lround(std::max(-1.f, std::min(1.f, v[2])) * 127)));
            out[9] = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::lround(std::max(-1.f, std::min(1.f, v[3])) * 127)));
            out[10] = v[4] > 0.5f ? 1 : 0;
        }
        return add(std::move(packed), {}, false, stroke);
    }

    // Compact layout (Claude 2026-12-01, MapLibre-style: its LineLayoutVertex is 8 bytes + a triangle index buffer):
    // 12-byte vertex = float x, float y, int8 offset x/y (normalized), uint8 disk flag, pad. Strokes come indexed
    // (4 shared corners per quad instead of 6 copies) with 16- or 32-bit indices; fills are plain triangle lists.
    std::uint64_t add(std::vector<std::uint8_t> vertices, std::vector<std::uint8_t> indices, bool wideIndices, bool stroke) {
        if (vertices.size() % kStride != 0) throw std::invalid_argument("Invalid compact tile vertex stride");
        const std::size_t indexSize = wideIndices ? 4 : 2;
        if (indices.size() % indexSize != 0) throw std::invalid_argument("Invalid tile index stride");
        const std::size_t count = indices.empty() ? vertices.size() / kStride : indices.size() / indexSize;
        if (count > static_cast<std::size_t>(std::numeric_limits<GLsizei>::max())) throw std::invalid_argument("Tile too large");
        auto item = std::make_unique<Item>(stroke);
        item->count = static_cast<GLsizei>(count);
        item->pooled = true;   // shared path buffers (poolUpload): bytes wait here until the first upload
        item->pendingVertices = std::move(vertices);
        if (!indices.empty()) {
            item->indexed = true;
            item->indexType = wideIndices ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
            item->pendingIndices = std::move(indices);
        }
        const auto id = ++next_;
        items_.emplace(id, std::move(item)); return id;
    }

    // Purpose: evict only resources no longer retained by the Java tile LRU/scene.
    // Invocation: render thread after all draws for the current scene.
    // Contract: driver handles prior in-flight references; no forced glFinish/wait.
    // Verification: host eviction tests and caller lifetime review.
    // Claude 2026-12-01: transfer an item now instead of on its first draw. Before, add() only copied bytes and
    // glBufferData ran inside draw(), so pieces first drawn at a later zoom uploaded during "resident" frames.
    std::size_t uploadNow(std::uint64_t id) {
        auto it = items_.find(id);
        if (it == items_.end()) throw std::invalid_argument("Missing retained tile resource");
        std::size_t sent;
        if (it->second->pooled) sent = poolUpload(*it->second);
        else {
            sent = it->second->buffer.upload();
            if (it->second->indexed) sent += it->second->indices.upload();
        }
        uploadedBytes += sent; return sent;
    }
    void remove(std::uint64_t id) {
        auto it = items_.find(id);
        if (it == items_.end()) throw std::invalid_argument("Unknown tile resource");
        if (it->second->vao) glDeleteVertexArrays(1, &it->second->vao);
        if (it->second->pooled) poolFree(*it->second);
        dropTreeTexture(*it->second);
        if (it->second->groundTex) glDeleteTextures(1, &it->second->groundTex);
        dropPaintTexture(*it->second);
        it->second->buffer.release(); it->second->indices.release(); items_.erase(it);
    }

    // Purpose: start an on-demand frame without changing any tile vertex buffer.
    // Invocation: GLSurfaceView onDrawFrame, once per latest immutable scene.
    // Contract: clear opaque land and stencil; expose actual upload bytes for host checks.
    // Verification: shifted real-data framebuffer comparison in host acceptance.
    void begin(int width, int height) {
        if (width <= 0 || height <= 0) throw std::invalid_argument("Invalid tile viewport");
        width_ = width; height_ = height; uploadedBytes = 0; directDraws = 0; stencilDraws = 0; buildingDraws = 0;
        glViewport(0, 0, width, height); glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE); glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glStencilMask(0xff); glClearStencil(0); glClearColor(249.f/255, 245.f/255, 237.f/255, 1);
        glDepthMask(GL_TRUE); glClearDepthf(1.f);   // depth is used only by the 3D buildings pass
        glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glEnable(GL_STENCIL_TEST); glUseProgram(program_); glBindVertexArray(vao_);
        buildCamera(width, height);
        glUniformMatrix4fv(mvpLoc_, 1, GL_FALSE, mvpNdc_);
        stencilOn_ = true; maskOn_ = true; coverShadow_ = -1;
        // Also surfaces any GL error left by the previous frame's draws (they no longer glGetError per draw).
        check("Begin tile frame");
    }

    // Purpose: apply frame uniforms and draw one retained path in existing layer order.
    // Invocation: water, road casing/fill, surface, lane, crosswalk, then points.
    // Contract: parameters are source-local XY-up clips and screen-space bottom-left
    // origin with Y-down pixels. Radius is tile-space; stripe is affine phase plus flag.
    // Stencil coverage unions strokes before blending, avoiding dark overlapping joins.
    // Verification: host real-data pan/reuse tests; Android pixel parity remains pending.
    // Direct mode (Claude 2026-12-01, perf): for an OPAQUE stroke or a plain triangle mesh the stencil
    // union adds nothing visible — every covered sample gets the same opaque colour either way — so the
    // geometry is drawn straight to colour with no full-screen stencil clear and no tile-sized cover quad.
    // Stripe/clip/disk discards still apply (uCover=1 enables the stripe test in the geometry pass).
    // Only difference vs stencil mode: a triangle mesh whose overlapping triangles have opposite winding
    // is filled instead of cancelled. Translucent colours and polygon fans (water) keep the stencil path.
    void draw(std::uint64_t id, float tx, float ty, float unit, const float* clip,
              float radius, std::uint32_t argb, const float* stripe, bool direct = false) {
        auto it = items_.find(id);
        if (it == items_.end()) throw std::invalid_argument("Missing retained tile resource");
        Item& item = *it->second;
        if (item.count == 0 || (argb >> 24) == 0) return;
        if (item.pooled) uploadedBytes += poolUpload(item);
        else {
            uploadedBytes += item.buffer.upload();
            if (item.indexed) uploadedBytes += item.indices.upload();
        }
        glUniform4f(transform_, 2 * unit / width_, 2 * unit / height_, 2 * tx / width_ - 1, 1 - 2 * ty / height_);
        glUniform4fv(clip_, 1, clip); glUniform1f(radius_, radius);
        glUniform4f(colour_, ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f,
                    (argb & 255) / 255.f, (argb >> 24) / 255.f);
        // Per-draw CPU cost (Claude 2026-12-01; build-12 log: resident frames up to 21 ms with ~230 draws):
        // no glGetError per draw (begin() checks once per frame) and stencil enable / colour mask / cover mode
        // are shadowed so unchanged state is not re-sent (vendor guidance: NVIDIA GLES tips, Samsung GL guide).
        if (direct && (argb >> 24) == 255) {
            glUniform4fv(stripe_, 1, stripe); setCover(1);
            setStencil(false); setMask(true);
            geometry(item);
            directDraws++;
            return;
        }
        stencilDraws++;
        glUniform4fv(stripe_, 1, stripe); setCover(0); setStencil(true);
        // Scissored clear (Claude 2026-12-01 perf): only this draw's clip rectangle on screen (+2 px for MSAA edge
        // samples) can hold stencil from it, so clear that, not the whole framebuffer, before each stencil draw.
        // Screen mapping is the vertex shader's: x = tx + tileX*unit, y-from-bottom = height - ty + tileY*unit.
        {
            float x0 = tx + clip[0] * unit, x1 = tx + clip[2] * unit;
            float y0 = height_ - ty + clip[1] * unit, y1 = height_ - ty + clip[3] * unit;
            // Pitched camera (Claude 2026-12-01): the clip rectangle is a quad on screen; use its projected bounds,
            // or the whole screen if any corner is behind the camera. Pitch 0 keeps the exact flat rectangle above.
            if ((pitch_ != 0.f || bearing_ != 0.f) && !projectedBounds(tx, ty, unit, clip, x0, y0, x1, y1)) {
                x0 = 0; y0 = 0; x1 = static_cast<float>(width_); y1 = static_cast<float>(height_);
            }
            const int sx = std::max(0, static_cast<int>(std::floor(std::min(x0, x1))) - 2);
            const int sy = std::max(0, static_cast<int>(std::floor(std::min(y0, y1))) - 2);
            const int ex = std::min(width_, static_cast<int>(std::ceil(std::max(x0, x1))) + 2);
            const int ey = std::min(height_, static_cast<int>(std::ceil(std::max(y0, y1))) + 2);
            glStencilMask(0xff);
            if (ex <= sx || ey <= sy) return;      // clip is entirely off screen: nothing of this draw is visible
            glEnable(GL_SCISSOR_TEST); glScissor(sx, sy, ex - sx, ey - sy);
            glClear(GL_STENCIL_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
        }
        setMask(false);
        glStencilFunc(GL_ALWAYS, 1, 0xff);
        if (item.stroke) glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        else {
            glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR_WRAP);
            glStencilOpSeparate(GL_BACK, GL_KEEP, GL_KEEP, GL_DECR_WRAP);
        }
        geometry(item);
        setMask(true);
        glStencilFunc(GL_NOTEQUAL, 0, 0xff); glStencilOp(GL_ZERO, GL_ZERO, GL_ZERO);
        setCover(1); glUniform1f(radius_, 0);
        drawCover();
    }

    // 3D buildings (Claude 2026-12-01). Apple style-73 building meshes from bldg142.cpp: opaque triangles drawn after
    // every 2D layer of every tile, with depth test, so walls/roofs of neighbouring tiles occlude each other right.
    // Camera = Apple-like perspective at pitch 0 (the map stays top-down; a point h metres up is pushed away from the
    // screen centre by D/(D - h_px)). D (camera distance) comes from NativeGpuRenderer.BUILDING_FOV_DEG - our value,
    // NOT read from VectorKit. Not clipped to the tile: Apple stores each border building whole in every tile it
    // touches, so neighbours draw identical copies that the depth test (GL_LESS) collapses.
    // Purpose: reuse building shading/retention with absolute source heights.
    // Invocation: JNI upload, terrain=true for 32-byte source-Z/material vertices.
    // Contract: legacy stride/shader arithmetic unchanged when false; absolute
    // heights use tile units like detailed ground, including negative values.
    // Verification: host GLES and legacy-byte comparison; device UI separate.
    std::uint64_t addBuildings(std::vector<std::uint8_t> vertices, bool terrain = false) {
        const auto stride = terrain ? 32U : kBuildingStride;
        if (vertices.size() % stride != 0) throw std::invalid_argument("Invalid building vertex stride");
        ensureBuildingProgram();
        auto item = std::make_unique<Item>(false);
        item->building = true;
        item->absolute = terrain;
        item->count = static_cast<GLsizei>(vertices.size() / stride);
        if (terrain) {
            for (std::size_t p = 0; p < vertices.size(); p += stride) {
                std::uint64_t material; std::memcpy(&material, vertices.data() + p + 20, 8);
                auto found = std::find(item->materials.begin(), item->materials.end(), material);
                const auto index = static_cast<unsigned>(found - item->materials.begin());
                if (found == item->materials.end()) item->materials.push_back(material);
                if (item->batches.empty() || item->batches.back()[2] != index)
                    item->batches.push_back({static_cast<unsigned>(p / stride), 0, index});
                ++item->batches.back()[1];
            }
        }
        item->buffer.replace(std::move(vertices));
        const auto id = ++next_;
        items_.emplace(id, std::move(item)); return id;
    }
    // lift = screen-pixels-per-metre / camera distance in pixels (k = height * lift, clamped to 0.9).
    const std::vector<std::uint64_t>& buildingMaterials(std::uint64_t id) const { return items_.at(id)->materials; }
    void setDaVinciLighting(const DaVinciLighting& value) { lighting_ = value; }
    // Purpose: resolve native albedo per retained material run without re-uploading
    // geometry. Contract: zero/missing palette entries keep the exact old colour.
    // Invocation: 3D JNI draw only. Verification: host material and GLES probes.
    void drawBuildings(std::uint64_t id, float tx, float ty, float unit, float lift,
                       const std::vector<std::uint32_t>& palette = {}) {
        auto it = items_.find(id);
        if (it == items_.end() || !it->second->building) throw std::invalid_argument("Missing building resource");
        Item& item = *it->second;
        if (item.count == 0) return;
        uploadedBytes += item.buffer.upload();
        if (!buildingsOn_) {
            markBuildingStencil(); setMask(true);
            glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
            glUseProgram(buildingProgram_); buildingsOn_ = true;
            glUniformMatrix4fv(buildingMVP_, 1, GL_FALSE, mvpNdc_);
            glUniform1f(buildingDist_, distance_);
        } else resumeBuildingProgram();
        glUniform4f(buildingTransform_, 2 * unit / width_, 2 * unit / height_, 2 * tx / width_ - 1, 1 - 2 * ty / height_);
        glUniform1f(buildingLift_, item.absolute ? unit / distance_ : lift / 10.f);
        glUniform1i(buildingAbsolute_, item.absolute ? 1 : 0);
        // Ground-relative 3D (Claude 2026-12-05): height above the building's own base, from the vertex's
        // decimetre field, so buildings stand on the flat map instead of floating at their sea-level height.
        glUniform1i(uniform(buildingProgram_, "uGroundRelative"),
                    item.absolute && lighting_.groundRelative ? 1 : 0);
        glUniform2f(uniform(buildingProgram_, "uRelLift"), lift / 10.f,
                    unit > 0 ? (lift / 10.f) / (unit / distance_) : 0.f);
        applyDaVinciLighting(buildingProgram_);
        glUniform3f(uniform(buildingProgram_, "uFlatLook"), lighting_.flatLook ? 1.f : 0.f,
                    lighting_.flatAmbient, lighting_.flatSun);
        glUniform4f(buildingAlbedo_, 0, 0, 0, 0);
        if (item.absolute && !palette.empty()) {
            geometry(item, false);
            for (const auto& batch : item.batches) {
                const auto c = batch[2] < palette.size() ? palette[batch[2]] : 0;
                glUniform4f(buildingAlbedo_, ((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f,
                            (c & 255) / 255.f, c ? 1.f : 0.f);
                glDrawArrays(GL_TRIANGLES, batch[0], batch[1]);
            }
        } else geometry(item);
        buildingDraws++;
    }
    // Purpose: retain detailed XYZ and per-face normals at float precision.
    // Invocation: JNI addDetailed, within the Java tile upload budget.
    // Contract: input six floats (XYZ, expansion XY, disk); output nine floats with
    // a face normal. Lanes reuse TilePath topology; width is a uniform, Z is never
    // quantized into the building format. Degenerate triangles have a zero normal.
    // Verification: actual captured meshes through the host EGL owner.
    std::uint64_t addDetailed(std::vector<std::uint8_t> vertices) {
        if (vertices.size() % 72 != 0) throw std::invalid_argument("Detailed triangle stride");
        ensureSurfaceProgram();
        std::vector<std::uint8_t> packed(vertices.size() / 24 * 36);
        for (std::size_t t = 0; t < vertices.size() / 72; ++t) {
            float v[3][6]; std::memcpy(v, vertices.data() + t * 72, sizeof(v));
            for (const auto& p : v) for (float f : p)
                if (!std::isfinite(f)) throw std::invalid_argument("Nonfinite detailed vertex");
            float a[3], b[3];
            for (int k = 0; k < 3; ++k) {
                a[k] = v[1][k] - v[0][k]; b[k] = v[2][k] - v[0][k];
                if (k < 2) { a[k] += v[1][k + 3] - v[0][k + 3]; b[k] += v[2][k + 3] - v[0][k + 3]; }
            }
            float n[3] = {a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]};
            const float length = std::sqrt(n[0]*n[0]+n[1]*n[1]+n[2]*n[2]);
            if (length > 0) for (float& f : n) f /= length;
            for (int k = 0; k < 3; ++k) {
                auto* dst = packed.data() + (t * 3 + k) * 36;
                std::memcpy(dst, v[k], 24); std::memcpy(dst + 24, n, 12);
            }
        }
        auto item = std::make_unique<Item>(false);
        item->surface = true; item->count = static_cast<GLsizei>(packed.size() / 36);
        item->pooled = true; item->pendingVertices = std::move(packed);   // shared surface pool (poolUpload)
        const auto id = ++next_; items_.emplace(id, std::move(item)); return id;
    }

    // Purpose: project source surfaces with the common camera, clipping by source tile.
    // Invocation: 3D surface pass before buildings, after flat map tiles.
    // Contract: same scene depth, no lift cap or Z bias. LEQUAL retains ordered paint
    // on equal-depth source faces. This is the port render state, not recovered iOS
    // global pass policy. Each call restores the flat program/depth state.
    // Visual: stylesheet albedo with linear-light, face-steepness darkening and
    // source crosswalk stripes; underside and bevel triangles are not culled.
    // Purpose: iOS ground material raster as a GL_R8 stack-index texture (Claude 2026-12-07).
    // Invocation: JNI addGround with the decoded style-58 tag-155 chapter, inside the Java upload budget.
    // Contract: decode_material_raster (tmesh.cpp) on the GL thread; NEAREST + clamp, row 0 = north so the surface shader
    // samples (x, 1 - y) like DaVinci::ground_base_vertex; texture unit 2 (0 = tree atlas, 1 = ambient cube).
    // The index image is not kept in native memory after upload; context loss re-uploads from Java's chapter bytes.
    // Verification: decoder == mraster.py on 13 real tiles; GL upload/draw UNVERIFIED on device.
    std::uint64_t addGround(const std::vector<std::uint8_t>& chapter) {
        const auto raster = decode_material_raster(chapter.data(), chapter.size());
        ensureSurfaceProgram();
        auto item = std::make_unique<Item>(false);
        item->ground = true; item->groundWidth = raster.width; item->groundHeight = raster.height;
        glGenTextures(1, &item->groundTex);
        glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, item->groundTex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, raster.width, raster.height, 0, GL_RED, GL_UNSIGNED_BYTE, raster.pixels.data());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glActiveTexture(GL_TEXTURE0);
        uploadedBytes += raster.pixels.size();
        check("Upload ground raster");
        const auto id = ++next_; items_.emplace(id, std::move(item)); return id;
    }

    // Purpose: reuse the detailed camera/buffer owner for prepared RGBA road glyphs.
    // Invocation: JNI addPaint in the existing GL upload budget. Contract: worker
    // provides XYZ/UV/-1 vertices and straight-alpha RGBA; item owns/deletes texture.
    // Verification: host GLES shader, alpha and resource-reuse tests.
    std::uint64_t addPaint(std::vector<std::uint8_t> vertices, const std::vector<std::uint8_t>& rgba, int w, int h) {
        if (w < 1 || h < 1 || w > 1024 || h > 1024 || rgba.size() != std::size_t(w)*h*4)
            throw std::invalid_argument("Paint texture dimensions");
        const auto id = addDetailed(std::move(vertices));
        Item& item = *items_.at(id);
        // One texture per paint material (Claude 2026-12-09). TreeAssets.PaintMaterial holds ONE rgba glyph per material,
        // but every paint piece used to make its own texture: glGenTextures waits for the host on the GitHub emulator
        // (goldfish gl2_enc.cpp readback), so 284 paint pieces ate the 4 ms upload budget in run 48247460984 and the
        // view's tiles never finished. Same reference-counted sharing as sharedTreeTextures_, keyed by FNV-1a of the
        // bytes + size. Immutable storage (glTexStorage2D, ES 3.0 core) then glTexSubImage2D: Samsung's GL guide notes
        // drivers can copy immutable textures to the GPU right away instead of at first draw. No per-upload glGetError:
        // begin() checks once per frame (the error check is a host round trip too).
        std::uint64_t key = 1469598103934665603ull;
        for (auto b : rgba) key = (key ^ b) * 1099511628211ull;
        key = ((key ^ std::uint64_t(w)) * 1099511628211ull ^ std::uint64_t(h)) * 1099511628211ull;
        if (auto found = sharedPaintTextures_.find(key); found != sharedPaintTextures_.end()) {
            item.paintTex = found->second.first; item.paintKey = key; ++found->second.second;
            return id;
        }
        glGenTextures(1, &item.paintTex); glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, item.paintTex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        item.paintKey = key; sharedPaintTextures_[key] = {item.paintTex, 1};
        uploadedBytes += rgba.size(); return id;
    }
    void drawDetailed(std::uint64_t id, float tx, float ty, float unit, const float* clip,
                      float radius, std::uint32_t argb, const float* stripe, const float* steep,
                      std::uint64_t groundId = 0, const float* groundColours = nullptr, int groundCount = 0,
                      const float* groundCell = nullptr) {
        auto it = items_.find(id);
        if (it == items_.end() || !it->second->surface) throw std::invalid_argument("Missing detailed resource");
        Item& item = *it->second;
        Item* ground = nullptr;
        if (groundId) {
            auto g = items_.find(groundId);
            if (g == items_.end() || !g->second->ground || !g->second->groundTex) throw std::invalid_argument("Missing ground raster");
            if (groundCount < 1 || groundCount > kGroundColours || !groundColours) throw std::invalid_argument("Ground colour count");
            ground = g->second.get();
        }
        uploadedBytes += item.pooled ? poolUpload(item) : item.buffer.upload();
        setStencil(false); setMask(true); glDisable(GL_SCISSOR_TEST); glDisable(GL_CULL_FACE);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glDepthMask(GL_TRUE);
        glUseProgram(surfaceProgram_);
        // Paint uses source UVs and the same depth as its road. Bias toward the
        // viewer while retaining depth testing against buildings; no depth writes
        // from transparent glyph margins. Restore all modified depth state below.
        glUniform1i(uniform(surfaceProgram_, "uPaint"), item.paintTex ? 1 : 0);
        if (item.paintTex) {
            glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, item.paintTex);
            glUniform1i(uniform(surfaceProgram_, "uPaintTexture"), 0);
            glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(-1.f, -1.f); glDepthMask(GL_FALSE);
        }
        applyDaVinciLighting(surfaceProgram_);
        // Same iPhone-measured flat look as buildings (davinci_lighting.hpp): the DaVinci sum lights flat ground x1.46,
        // which clipped the ground raster colours (cemetery green) to white on the phone (Claude 2026-12-07).
        glUniform3f(uniform(surfaceProgram_, "uFlatLook"), lighting_.flatLook ? 1.f : 0.f,
                    lighting_.flatAmbient, lighting_.flatSun);
        glUniformMatrix4fv(surfaceMVP_, 1, GL_FALSE, mvpNdc_);
        glUniform4f(surfaceTransform_, 2*unit/width_, 2*unit/height_, 2*tx/width_-1, 1-2*ty/height_);
        glUniform1f(surfaceUnit_, unit); glUniform1f(surfaceRadius_, radius);
        glUniform4fv(surfaceClip_, 1, clip); glUniform4fv(surfaceStripe_, 1, stripe);
        glUniform3fv(surfaceSteep_, 1, steep);
        glUniform4f(surfaceColour_, ((argb>>16)&255)/255.f, ((argb>>8)&255)/255.f, (argb&255)/255.f, (argb>>24)/255.f);
        glUniform1i(surfaceGround_, ground ? 1 : 0);
        if (ground) {
            glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, ground->groundTex); glActiveTexture(GL_TEXTURE0);
            glUniform1i(surfaceGroundCount_, groundCount);
            glUniform4fv(surfaceGroundColours_, groundCount, groundColours);
            // span, col, row of an ancestor raster (GroundRaster.inAncestor); (1,0,0) = this tile's own raster.
            if (groundCell) glUniform3fv(surfaceGroundCell_, 1, groundCell); else glUniform3f(surfaceGroundCell_, 1.f, 0.f, 0.f);
        }
        geometry(item);
        if (item.paintTex) { glDisable(GL_POLYGON_OFFSET_FILL); glDepthMask(GL_TRUE); }
        glDisable(GL_DEPTH_TEST); glUseProgram(program_);
        // No glGetError per detailed/paint draw (Claude 2026-12-09): a host round trip on the emulator for every paint
        // piece. GL errors from these draws surface at the next begin() frame check.
    }
    void endBuildings() {
        if (!buildingsOn_) return;
        if (treeVao_) glBindVertexArray(0);
        glDisable(GL_DEPTH_TEST); glUseProgram(program_); buildingsOn_ = false; treesOn_ = false;
        glStencilMask(0xff); glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);   // bit 0x80 stays set for the nav route pass
        check("Draw buildings");
    }
    // iOS 3D trees (Claude 2026-12-04). Library models (dvas.cpp) drawn instanced in the building pass with the same
    // camera/height convention as drawBuildings, so trees and buildings share one depth buffer. Mesh vertex = 20 bytes:
    // f32 x, y, z (model units, z up, ~0..1), snorm8 normal x, y, z + textured flag (127 = sample the atlas), unorm8
    // r, g, b + pad, f32 u, v in the mesh's ASTC 8x8 atlas (TreeAssets.atlas: the parts' DvMt texture 0 stacked
    // vertically, UV row 0 = data row 0, checked on the host with the statue). Instance = 24 bytes:
    // f32 x, y (tile units, y up), yaw (radians), sx, sy, sz (tile units). Height on screen = z * sz * unit px, i.e. the
    // same Mercator tile scale as x/y, so a tree keeps its proportions at every zoom (pass lift = unit / camera distance).
    // Lighting is OURS (fixed light, ambient + Lambert), not read from VectorKit.
    std::uint64_t addTreeMesh(std::vector<std::uint8_t> vertices, std::vector<std::uint8_t> astc) {
        if (vertices.empty() || vertices.size() % kTreeStride != 0) throw std::invalid_argument("Invalid tree vertex stride");
        ensureTreeProgram();
        auto item = std::make_unique<Item>(false);
        item->tree = true; item->count = static_cast<GLsizei>(vertices.size() / kTreeStride);
        item->astc = std::move(astc);
        item->buffer.replace(std::move(vertices));
        const auto id = ++next_; items_.emplace(id, std::move(item)); return id;
    }
    // Purpose: retain the source model base Z without rebuilding on live toggles.
    // Invocation: JNI uses elevated=true, legacy host callers retain 24-byte input.
    // Contract: optional seventh float is tile-local absolute Z; same LRU ownership.
    // Verification: host shader and source transform checks.
    std::uint64_t addTreeInstances(std::vector<std::uint8_t> instances, bool elevated = false) {
        const auto stride = elevated ? 28U : kTreeInstanceStride;
        if (instances.empty() || instances.size() % stride != 0) throw std::invalid_argument("Invalid tree instance stride");
        auto item = std::make_unique<Item>(false);
        item->absolute = elevated;
        item->treeInstances = true; item->count = static_cast<GLsizei>(instances.size() / stride);
        item->buffer.replace(std::move(instances));
        const auto id = ++next_; items_.emplace(id, std::move(item)); return id;
    }
    // ambient/sun: model light (trees 0.62/0.38; landmarks brighter, iPhone-measured 2026-12-05, live keys in NativeGpuRenderer).
    void drawTrees(std::uint64_t mesh, std::uint64_t instances, float tx, float ty, float unit, float lift, bool textured, bool terrain = false,
                   float ambient = 0.62f, float sun = 0.38f) {
        auto m = items_.find(mesh), in = items_.find(instances);
        if (m == items_.end() || !m->second->tree || in == items_.end() || !in->second->treeInstances)
            throw std::invalid_argument("Missing tree resource");
        Item& mi = *m->second; Item& ii = *in->second;
        uploadedBytes += mi.buffer.upload(); uploadedBytes += ii.buffer.upload();
        if (!buildingsOn_) {
            markBuildingStencil(); setMask(true);
            glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE); buildingsOn_ = true;
        }
        if (!treesOn_) {
            glUseProgram(treeProgram_); treesOn_ = true;
            glUniformMatrix4fv(treeMVP_, 1, GL_FALSE, mvpNdc_);
            glUniform1f(treeDist_, distance_);
        }
        glUniform4f(treeTransform_, 2 * unit / width_, 2 * unit / height_, 2 * tx / width_ - 1, 1 - 2 * ty / height_);
        glUniform1f(treeLift_, lift);
        glUniform2f(uniform(treeProgram_, "uModelLight"), ambient, sun);
        glUniform1i(treeTerrain_, terrain && ii.absolute ? (lighting_.groundRelative ? 1 : 2) : 0);
        const bool sample = textured && treeTexture(mi);
        glUniform1f(treeUseTex_, sample ? 1.f : 0.f);
        if (sample) { glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, mi.tex); }
        if (treeVao_ == 0) glGenVertexArrays(1, &treeVao_);
        glBindVertexArray(treeVao_);
        glBindBuffer(GL_ARRAY_BUFFER, mi.buffer.name());
        glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, kTreeStride, nullptr);
        glVertexAttribPointer(1, 4, GL_BYTE, GL_TRUE, kTreeStride, reinterpret_cast<void*>(12));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, kTreeStride, reinterpret_cast<void*>(16));
        glEnableVertexAttribArray(5);
        glVertexAttribPointer(5, 2, GL_FLOAT, GL_FALSE, kTreeStride, reinterpret_cast<void*>(20));
        glVertexAttribDivisor(0, 0); glVertexAttribDivisor(1, 0); glVertexAttribDivisor(2, 0); glVertexAttribDivisor(5, 0);
        glBindBuffer(GL_ARRAY_BUFFER, ii.buffer.name());
        glEnableVertexAttribArray(3); glEnableVertexAttribArray(4);
        const auto stride = ii.absolute ? 28U : kTreeInstanceStride;
        glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, stride, nullptr);
        glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(8));
        if (ii.absolute) {
            glEnableVertexAttribArray(6);
            glVertexAttribPointer(6, 1, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(24));
            glVertexAttribDivisor(6, 1);
        } else { glDisableVertexAttribArray(6); glVertexAttrib1f(6, 0); }
        glVertexAttribDivisor(3, 1); glVertexAttribDivisor(4, 1);
        glDrawArraysInstanced(GL_TRIANGLES, 0, mi.count, ii.count);
        treeDraws++;
        glBindVertexArray(0);
    }
    // Purpose: restore the building program after a tree draw so following drawBuildings calls keep working.
    // Invocation: drawBuildings when the last draw in the pass was a tree.
    void resumeBuildingProgram() {
        if (!treesOn_) return;
        glUseProgram(buildingProgram_); treesOn_ = false;
        glUniformMatrix4fv(buildingMVP_, 1, GL_FALSE, mvpNdc_); glUniform1f(buildingDist_, distance_);
    }
    std::size_t treeDraws = 0;
    std::size_t buildingDraws = 0;

    // Map camera pitch (Claude 2026-12-01; user: "allow it to be tilted but do not always have tilt"). Radians, 0 = flat
    // top-down (the default, identical to the renderer before pitch existed). Takes effect at the next begin().
    // Camera = perspective(FOV) * translate(0,0,-distance) * rotateX(-pitch) about the screen-centre ground point, in
    // "flat pixel" world space: origin screen centre, x right, y up, z towards the viewer, 1 unit = 1 flat screen px.
    // distance = (height/2)/tan(FOV/2) - the same camera NativeGpuRenderer.BUILDING_FOV_DEG uses for building lift.
    static constexpr float kFovDeg = 30.f;
    void setPitch(float radians) { pitch_ = std::isfinite(radians) ? std::max(0.f, std::min(1.2f, radians)) : 0.f; }
    // Camera bearing (Claude 5zer 2026-12-02; user: "the ability to spin the camera with fingers"). Radians; the map
    // turns about the screen-centre ground point: view = translate(0,0,-D) * rotateX(-pitch) * rotateZ(bearing).
    void setBearing(float radians) { bearing_ = std::isfinite(radians) ? radians : 0.f; }
    float pitch() const { return pitch_; }
    const float* cameraPx() const { return mvp_; }   // flat-pixel world -> clip (for the Flyover layer)
    float cameraDistance() const { return distance_; }

    // Authentic iOS Flyover (Claude 2026-12-01; user: a 3D button that shows the photo buildings ON TOP OF the map,
    // tilted with it). One prebaked scene (flyover_scene.hpp) owned here so context loss releases it with the rest.
    // drawFlyover runs after every tile's 2D layers, in the same frame and with the same camera (mvp_ = flat px ->
    // clip), so the photo mesh stays glued to the iOS streets at any pan/zoom/pitch. tx/ty = scene origin in flat px
    // from screen centre (y up), ppm = screen px per ground metre, ground = scene "up" value drawn at map level.
    void loadFlyover(const std::vector<std::uint8_t>& mesh, const std::vector<std::uint8_t>& splats, std::vector<FlyoverAtlas> atlases) {
        if (flyover_) { flyover_->release(true); flyover_.reset(); }
        flyover_ = std::make_unique<FlyoverScene>(mesh, splats, std::move(atlases));
        glUseProgram(program_); glBindVertexArray(vao_);
    }
    bool hasFlyover() const { return flyover_ != nullptr; }
    void drawFlyover(float tx, float ty, float ppm, float ground) {
        if (!flyover_) return;
        setStencil(false); setMask(true);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
        flyover_->draw(mvp_, tx, ty, ppm, ground);
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(program_); glBindVertexArray(vao_);
        check("Draw flyover");
    }

    // LIVE iOS Flyover (Claude 5zer 2026-12-02; "Flyover" mode button): streamed tiles owned by live_ (live_flyover.hpp),
    // drawn after the 2D tiles with the same camera; see LiveFlyover::draw for the params layout. Restores the 2D state.
    std::uint64_t addLive(std::vector<LiveFlyoverPart> parts, const std::vector<std::uint8_t>& splats, int splatVerts,
                          const std::vector<float>& groups) {
        const auto id = live_.add(std::move(parts), splats, splatVerts, groups);
        glUseProgram(program_); glBindVertexArray(vao_);
        return id;
    }
    void removeLive(std::uint64_t id) { live_.remove(id); }
    std::size_t liveBytes(std::uint64_t id) const { return live_.bytes(id); }
    int liveSorts() const { return live_.lastSorts; }
    int drawLive(const std::uint64_t* ids, const float* params, int n, float sortRel, double sortBudgetMs) {
        setStencil(false); setMask(true);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDepthMask(GL_TRUE);
        // Eye in flat px: rotateZ(-bearing) of (0, -D sin p, D cos p) (see buildCamera).
        const float ey = -distance_ * std::sin(pitch_), cb = std::cos(bearing_), sb = std::sin(bearing_);
        const float eye[3] = {sb * ey, cb * ey, distance_ * std::cos(pitch_)};
        const int pending = live_.draw(mvp_, eye, ids, params, n, sortRel, sortBudgetMs);
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(program_); glBindVertexArray(vao_);
        check("Draw live flyover");
        return pending;
    }

    // Tile cross-fade layer (restored 2026-12-01 from docs/parked/TILE_CROSSFADE_PARKED.md; used only when
    // NativeGpuRenderer.TILE_FADE is true — default off).
    // Flash fix (2026-12-04, screen recording: cream wedges over the map for single frames while turned 19-36 deg):
    // the layer used to be cleared to opaque land and blended back over an UNROTATED screen rectangle, so the cleared
    // land around a rotated fading tile washed over its neighbours. Now the layer starts transparent, each fading
    // tile first paints its own ground through its rotated outline (groundTile), and composite() blends back only
    // pixels a tile painted (layer alpha), scissored to the tile's projected bounds.
    void beginLayer(int width, int height) {
        ensureLayer(width, height);
        glBindFramebuffer(GL_FRAMEBUFFER, layerFbo_);
        begin(width, height);
        glClearColor(0.f, 0.f, 0.f, 0.f); glClear(GL_COLOR_BUFFER_BIT);
    }
    void endLayer() { glBindFramebuffer(GL_FRAMEBUFFER, 0); }
    // Opaque ground for one tile, exactly its clip area through the map camera (the shared unit quad + uClip discard).
    void groundTile(float tx, float ty, float unit, const float* clip, std::uint32_t argb) {
        glUniform4f(transform_, 2 * unit / width_, 2 * unit / height_, 2 * tx / width_ - 1, 1 - 2 * ty / height_);
        glUniform4fv(clip_, 1, clip); glUniform1f(radius_, 0);
        glUniform4f(colour_, ((argb >> 16) & 255) / 255.f, ((argb >> 8) & 255) / 255.f,
                    (argb & 255) / 255.f, (argb >> 24) / 255.f);
        const float noStripe[] = {0, 0, 0, 0};
        glUniform4fv(stripe_, 1, noStripe); setCover(1);
        setStencil(false); setMask(true);
        drawCover();
    }
    void composite(float alpha, float tx, float ty, float unit, const float* clip) {
        if (layerTex_ == 0) return;
        float x0 = tx + clip[0] * unit, x1 = tx + clip[2] * unit;
        float y0 = height_ - ty + clip[1] * unit, y1 = height_ - ty + clip[3] * unit;
        if ((pitch_ != 0.f || bearing_ != 0.f) && !projectedBounds(tx, ty, unit, clip, x0, y0, x1, y1)) {
            x0 = 0; y0 = 0; x1 = static_cast<float>(width_); y1 = static_cast<float>(height_);
        }
        const int sx = std::max(0, static_cast<int>(std::floor(std::min(x0, x1))) - 1);
        const int sy = std::max(0, static_cast<int>(std::floor(std::min(y0, y1))) - 1);
        const int ex = std::min(width_, static_cast<int>(std::ceil(std::max(x0, x1))) + 1);
        const int ey = std::min(height_, static_cast<int>(std::ceil(std::max(y0, y1))) + 1);
        if (ex <= sx || ey <= sy) return;
        const int x = sx, y = sy, w = ex - sx, h = ey - sy;
        glDisable(GL_STENCIL_TEST); glEnable(GL_SCISSOR_TEST); glScissor(x, y, w, h);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(compositeProgram_);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, layerTex_);
        glUniform1i(compositeLayer_, 0); glUniform1f(compositeAlpha_, alpha);
        drawCover();
        glDisable(GL_SCISSOR_TEST); glEnable(GL_STENCIL_TEST); glUseProgram(program_); stencilOn_ = true;
        check("Composite fading tile");
    }

    // Purpose: distinguish live-context deletion from confirmed context loss.
    // Invocation: GL-thread eviction/teardown, or after GLSurfaceView has joined on detach.
    // Contract: false makes no GL calls and must follow actual old-context destruction.
    // Verification: context recreation uses the previously host-tested buffer owner.
    void release(bool current) {
        for (auto* pools : {&vertexPools_, &indexPools_, &surfacePools_}) {
            if (current) for (auto& pool : *pools) if (pool.name) glDeleteBuffers(1, &pool.name);
            pools->clear();
        }
        if (current) for (auto& entry : sharedPaintTextures_) glDeleteTextures(1, &entry.second.first);
        sharedPaintTextures_.clear();
        uniformCache_.clear();   // programs are deleted below; a new program may reuse a name with other locations
        if (current && coverVao_) glDeleteVertexArrays(1, &coverVao_);
        coverVao_ = coverVaoBuffer_ = 0;
        for (auto& pair : items_) {
            if (current && pair.second->vao) glDeleteVertexArrays(1, &pair.second->vao);
            pair.second->vao = 0;
            pair.second->tex = 0;   // tree atlases are owned by sharedTreeTextures_ (deleted below)
            if (current && pair.second->groundTex) glDeleteTextures(1, &pair.second->groundTex);
            pair.second->groundTex = 0;
            pair.second->paintTex = 0;   // paint textures are owned by sharedPaintTextures_ (deleted below)
            if (current) { pair.second->buffer.release(); pair.second->indices.release(); }
            else { pair.second->buffer.contextLost(); pair.second->indices.contextLost(); }
        }
        items_.clear();
        if (current) { releaseLayer(); if (compositeProgram_) glDeleteProgram(compositeProgram_); }
        layerFbo_ = layerTex_ = layerDepth_ = compositeProgram_ = 0; layerWidth_ = layerHeight_ = 0;
        if (flyover_) { flyover_->release(current); flyover_.reset(); }
        live_.release(current);
        if (current && buildingProgram_) glDeleteProgram(buildingProgram_);
        buildingProgram_ = 0; buildingsOn_ = false;
        if (current && surfaceProgram_) glDeleteProgram(surfaceProgram_);
        surfaceProgram_ = 0;
        if (current && ambientCube_) glDeleteTextures(1, &ambientCube_);
        ambientCube_ = 0;
        if (current && treeProgram_) glDeleteProgram(treeProgram_);
        if (current && treeVao_) glDeleteVertexArrays(1, &treeVao_);
        treeProgram_ = 0; treeVao_ = 0; treesOn_ = false; astcSupport_ = 0;
        if (current) for (auto& entry : sharedTreeTextures_) glDeleteTextures(1, &entry.second.first);
        sharedTreeTextures_.clear();
        if (current) { cover_.release(); glDeleteVertexArrays(1, &vao_); glDeleteProgram(program_); }
        else cover_.contextLost();
        vao_ = program_ = 0;
    }
    std::size_t uploadedBytes = 0;
    std::size_t directDraws = 0, stencilDraws = 0;   // per frame, reset in begin (perf trace)

private:
    DaVinciLighting lighting_;
    GLuint ambientCube_ = 0;
    // Purpose: share the six actual 8x8 sky20Grey faces between both 3D programs.
    // Invocation: GL draw, once per context for upload, then uniforms only.
    // Contract: texture unit1; linear filtering, clamp edges, native face order.
    // Lifetime: release with context; MAP program and vertex bytes untouched.
    // Verification: six manifest SHA-1 matches and host GLES rendering.
    void applyDaVinciLighting(GLuint program) {
        if (!ambientCube_) {
            glGenTextures(1, &ambientCube_);
            glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_CUBE_MAP, ambientCube_);
            for (int face = 0; face < 6; ++face)
                glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, GL_RGBA8, 8, 8, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, sky20Grey + face * 256);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        }
        const float az = lighting_.azimuth * 0.017453292519943295f;
        const float alt = lighting_.altitude * 0.017453292519943295f;
        glUniform3f(uniform(program, "uLightDirection"), std::sin(az)*std::cos(alt),
                    std::cos(az)*std::cos(alt), std::sin(alt));
        glUniform3fv(uniform(program, "uLightColour"),1,lighting_.direct.data());
        glUniform3fv(uniform(program, "uAmbientColour"),1,lighting_.ambient.data());
        glUniform2f(uniform(program, "uSunRotation"),std::cos(az),std::sin(az));
        glUniform2f(uniform(program, "uGroundAO"),lighting_.aoRadius,
                    lighting_.aoEnabled ? lighting_.aoIntensity : 0.f);
        glUniform1i(uniform(program, "uLightingEnabled"),lighting_.enabled ? 1 : 0);
        glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_CUBE_MAP,ambientCube_);
        glUniform1i(uniform(program, "uAmbientCube"),1);
        glActiveTexture(GL_TEXTURE0);
    }
    float pitch_ = 0.f, bearing_ = 0.f, distance_ = 1.f, mvp_[16] = {}, mvpNdc_[16] = {};
    std::unique_ptr<FlyoverScene> flyover_;
    LiveFlyover live_;
    GLint mvpLoc_ = -1;
    // Builds mvp_ (flat px -> clip) and mvpNdc_ = mvp_ * scale(w/2, h/2, 1) (flat NDC + px height -> clip).
    void buildCamera(int width, int height) {
        const float half = 0.5f * kFovDeg * 3.14159265f / 180.f, t = 1.f / std::tan(half);
        distance_ = (height * 0.5f) / std::tan(half);
        const float aspect = static_cast<float>(width) / height, n = distance_ * 0.02f, f = distance_ * 12.f;
        float P[16] = {}; P[0] = t / aspect; P[5] = t; P[10] = (f + n) / (n - f); P[11] = -1.f; P[14] = 2.f * f * n / (n - f);
        const float c = std::cos(pitch_), s = std::sin(pitch_);
        // view = translate(0,0,-D) * rotateX(-pitch): y' = y c + z s, z' = -y s + z c - D
        float T[16] = {1,0,0,0, 0,c,-s,0, 0,s,c,0, 0,0,-distance_,1};
        const float cb = std::cos(bearing_), sb = std::sin(bearing_);
        const float Rz[16] = {cb,sb,0,0, -sb,cb,0,0, 0,0,1,0, 0,0,0,1};   // rotateZ(bearing), column-major
        float V[16]; multiply(T, Rz, V);
        multiply(P, V, mvp_);
        float S[16] = {width * 0.5f,0,0,0, 0,height * 0.5f,0,0, 0,0,1,0, 0,0,0,1};
        multiply(mvp_, S, mvpNdc_);
    }
    static void multiply(const float* a, const float* b, float* o) {   // column-major o = a * b
        for (int col = 0; col < 4; ++col) for (int row = 0; row < 4; ++row) {
            float sum = 0; for (int k = 0; k < 4; ++k) sum += a[k * 4 + row] * b[col * 4 + k];
            o[col * 4 + row] = sum;
        }
    }
    // Screen-space (bottom-left origin) bounds of a tile clip rectangle under the pitched camera; false if any corner
    // is at/behind the camera plane.
    bool projectedBounds(float tx, float ty, float unit, const float* clip, float& x0, float& y0, float& x1, float& y1) const {
        float mnx = 1e30f, mny = 1e30f, mxx = -1e30f, mxy = -1e30f;
        for (int i = 0; i < 4; ++i) {
            const float u = (i & 1) ? clip[2] : clip[0], v = (i & 2) ? clip[3] : clip[1];
            const float nx = u * 2 * unit / width_ + 2 * tx / width_ - 1, ny = v * 2 * unit / height_ + 1 - 2 * ty / height_;
            const float cx = mvpNdc_[0] * nx + mvpNdc_[4] * ny + mvpNdc_[12];
            const float cy = mvpNdc_[1] * nx + mvpNdc_[5] * ny + mvpNdc_[13];
            const float cw = mvpNdc_[3] * nx + mvpNdc_[7] * ny + mvpNdc_[15];
            if (cw <= 1e-4f) return false;
            const float sx = (cx / cw * 0.5f + 0.5f) * width_, sy = (cy / cw * 0.5f + 0.5f) * height_;
            mnx = std::min(mnx, sx); mxx = std::max(mxx, sx); mny = std::min(mny, sy); mxy = std::max(mxy, sy);
        }
        x0 = mnx; y0 = mny; x1 = mxx; y1 = mxy; return true;
    }
    static constexpr std::size_t kStride = 12;
    struct Item {
        explicit Item(bool value) : buffer(GL_ARRAY_BUFFER), indices(GL_ELEMENT_ARRAY_BUFFER), stroke(value) {}
        RetainedGpuBuffer buffer; RetainedGpuBuffer indices; bool stroke; bool indexed = false;
        bool building = false;   // 12-byte building vertices (bldg142.hpp), drawn only by drawBuildings
        bool absolute = false;   // optional source-Z building/instance layout
        bool surface = false;    // float XYZ/expansion/face normal, drawDetailed only
        GLuint paintTex = 0;     // source glyph texture, owned by this surface item
        // iOS ground material raster (Claude 2026-12-07): GL_R8 stack-index image of one style-58 tile, row 0 = north.
        bool ground = false; GLuint groundTex = 0; int groundWidth = 0, groundHeight = 0;
        std::vector<std::uint64_t> materials;
        std::vector<std::array<unsigned, 3>> batches; // first vertex, count, material palette index
        bool tree = false, treeInstances = false;   // iOS tree mesh (28 B/vertex) / instances (24 B), drawTrees only
        std::vector<std::uint8_t> astc; GLuint tex = 0;   // tree mesh atlas (.astc file) and its lazily made texture
        std::uint64_t texKey = 0;                          // FNV-1a of the atlas bytes: key into sharedTreeTextures_
        GLenum indexType = 0; GLsizei count = 0;
        GLuint vao = 0, vaoBuffer = 0, vaoIndices = 0;   // per-mesh vertex array (perf, 2026-12-01)
        // Shared path buffers (poolUpload): 2D map paths live at an offset inside a big shared buffer instead of
        // owning two GL buffers each. Pending bytes are freed once copied; release() drops every item on context loss.
        bool pooled = false;
        std::uint64_t paintKey = 0;   // key into sharedPaintTextures_ (paintTex is shared, reference-counted)
        std::vector<std::uint8_t> pendingVertices, pendingIndices;
        int vertexPool = -1, indexPool = -1;
        std::size_t vertexOffset = 0, indexOffset = 0;
    };
    // Shared path buffers (Claude 2026-12-09). Why: the GitHub emulator (goldfish GLES, swiftshader_indirect) answers
    // glGenBuffers and glBufferData (glBufferDataSyncAEMU) with a host round trip each, but queues glBufferSubData
    // without waiting (goldfish GL2Encoder.cpp s_glBufferData/s_glBufferSubData, gl2_enc.cpp readback). With two GL
    // buffers per path (~279 paths per tile) one path took 42.6 ms, the 4 ms upload budget let one path through per frame
    // and the view's tiles never finished (Perfetto run 48232838703). Khronos wiki: "putting smaller objects in one large
    // buffer is a good idea"; Imagination: "Do not create a VBO for every mesh".
    // How: paths are written with glBufferSubData into fresh, never-reused space of a kPoolBytes buffer (a bigger path
    // gets its own). Space is never rewritten, so no write can touch data queued draws still read (implicit-sync stall,
    // Mesa "Buffer mapping patterns"); a buffer is deleted when its last path is removed (GL keeps it alive for queued
    // draws). Vertex attributes start at the path's offset, so indices stay path-local (ES 3.0 has no base-vertex draws).
    // Verification: host A/B render of real captured meshes vs the per-path buffers; emulator Perfetto re-run pending.
    struct Pool { GLuint name = 0; std::size_t size = 0, used = 0; int live = 0; };
    static constexpr std::size_t kPoolBytes = std::size_t(4) << 20;
    // vertexPools_: 12-byte map path vertices; surfacePools_: 36-byte detailed/paint vertices (one pool set per vertex
    // layout, as Bevy's mesh allocator / the Khronos wiki advise); indexPools_: 16/32-bit indices.
    std::vector<Pool> vertexPools_, indexPools_, surfacePools_;   // slots stay put (an item keeps its index); deleted = name 0
    // align: vertex pieces start on a multiple of 4 vertices (4 * stride) and the gap is zero-filled. Arm forum reports
    // (anecdotal, not Arm-official) of Mali vertex over-fetch past a draw's end into the next suballocation; 4-vertex
    // alignment + clean padding was the community fix. Index pieces: 4 bytes.
    std::size_t poolPut(std::vector<Pool>& pools, GLenum target, const std::vector<std::uint8_t>& bytes,
                        int& pool, std::size_t& offset, std::size_t align) {
        static const std::uint8_t zeros[256] = {};
        const std::size_t size = bytes.size();
        Pool* last = pools.empty() || pools.back().name == 0 ? nullptr : &pools.back();
        std::size_t at = last ? (last->used + align - 1) / align * align : 0;
        if (!last || at + size > last->size) {
            if (last && last->live == 0) poolDelete(*last);   // retired with nothing left in it
            Pool fresh; fresh.size = std::max(kPoolBytes, size);
            glGenBuffers(1, &fresh.name); glBindBuffer(target, fresh.name);
            glBufferData(target, static_cast<GLsizeiptr>(fresh.size), nullptr, GL_STATIC_DRAW);
            check("Tile path pool allocation");
            pools.push_back(fresh); last = &pools.back(); at = 0;
        } else {
            glBindBuffer(target, last->name);
            if (at > last->used) glBufferSubData(target, static_cast<GLintptr>(last->used),
                                                 static_cast<GLsizeiptr>(at - last->used), zeros);
        }
        if (size) glBufferSubData(target, static_cast<GLintptr>(at), static_cast<GLsizeiptr>(size), bytes.data());
        last->used = at + size; last->live++;
        pool = static_cast<int>(pools.size() - 1); offset = at;
        return size;
    }
    static void poolDelete(Pool& pool) { glDeleteBuffers(1, &pool.name); pool.name = 0; pool.size = pool.used = 0; }
    std::size_t poolUpload(Item& item) {
        if (item.vertexPool >= 0) return 0;
        // Index-buffer binds are vertex-array state: bind the renderer's own array first so no mesh VAO is changed.
        glBindVertexArray(vao_);
        std::size_t sent = poolPut(item.surface ? surfacePools_ : vertexPools_, GL_ARRAY_BUFFER, item.pendingVertices,
                                   item.vertexPool, item.vertexOffset, item.surface ? 4 * 36 : 4 * kStride);
        if (item.indexed) sent += poolPut(indexPools_, GL_ELEMENT_ARRAY_BUFFER, item.pendingIndices, item.indexPool, item.indexOffset, 4);
        std::vector<std::uint8_t>().swap(item.pendingVertices); std::vector<std::uint8_t>().swap(item.pendingIndices);
        return sent;
    }
    void poolFree(Item& item) {
        auto drop = [](std::vector<Pool>& pools, int index) {
            if (index < 0) return;
            Pool& pool = pools[static_cast<std::size_t>(index)];
            if (--pool.live == 0 && static_cast<std::size_t>(index) + 1 != pools.size()) poolDelete(pool);   // the newest stays open
        };
        drop(item.surface ? surfacePools_ : vertexPools_, item.vertexPool); drop(indexPools_, item.indexPool);
        item.vertexPool = item.indexPool = -1;
    }
    // Per-mesh VAO (Claude 2026-12-01, perf): the vertex layout (3 attribute enables + 3 attribute pointers + 2 buffer
    // binds) used to be re-specified on EVERY draw (~170 draws/frame). Now it is recorded once per mesh and each draw
    // binds one VAO. Rebuilt if the retained buffer name changes (context recreation). Every raw bind() must run with
    // the VAO it is meant to modify bound, hence drawCover() for the shared quad.
    void geometry(Item& item, bool draw = true) {
        const GLuint buffer = item.pooled ? (item.surface ? surfacePools_ : vertexPools_)[static_cast<std::size_t>(item.vertexPool)].name
                                          : item.buffer.name();
        const GLuint indices = !item.indexed ? 0
                : item.pooled ? indexPools_[static_cast<std::size_t>(item.indexPool)].name : item.indices.name();
        if (item.vao == 0 || item.vaoBuffer != buffer || item.vaoIndices != indices) {
            if (item.vao == 0) glGenVertexArrays(1, &item.vao);
            glBindVertexArray(item.vao);
            if (item.surface) bindSurface(buffer, item.pooled ? item.vertexOffset : 0); else if (item.building) bindBuilding(buffer, item.absolute);
            else bind(buffer, item.pooled ? item.vertexOffset : 0);
            if (item.indexed) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices);
            item.vaoBuffer = buffer; item.vaoIndices = indices;
        } else glBindVertexArray(item.vao);
        if (!draw) return;
        if (item.indexed) glDrawElements(GL_TRIANGLES, item.count, item.indexType,
                                         reinterpret_cast<const void*>(item.pooled ? item.indexOffset : 0));
        else glDrawArrays(GL_TRIANGLES, 0, item.count);
    }
    void drawCover() {
        const GLuint buffer = cover_.name();
        if (coverVao_ == 0 || coverVaoBuffer_ != buffer) {
            if (coverVao_ == 0) glGenVertexArrays(1, &coverVao_);
            glBindVertexArray(coverVao_);
            bind(buffer);
            coverVaoBuffer_ = buffer;
        } else glBindVertexArray(coverVao_);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    GLuint coverVao_ = 0, coverVaoBuffer_ = 0;
    static constexpr std::size_t kBuildingStride = 12;
    GLuint buildingProgram_ = 0; GLint buildingTransform_ = -1, buildingLift_ = -1, buildingMVP_ = -1, buildingDist_ = -1;
    GLint buildingAbsolute_ = -1;
    GLint buildingAlbedo_ = -1;
    bool buildingsOn_ = false;
    static constexpr std::size_t kTreeStride = 28, kTreeInstanceStride = 24;
    GLuint treeProgram_ = 0, treeVao_ = 0; GLint treeTransform_ = -1, treeLift_ = -1, treeMVP_ = -1, treeDist_ = -1, treeUseTex_ = -1;
    GLint treeTerrain_ = -1;
    bool treesOn_ = false;
    // Purpose: upload a tree mesh's ASTC 8x8 atlas once (lazily, GL thread). Contract: file = 16-byte .astc header
    // (magic 13 AB A1 5C, block 8x8x1, 24-bit LE w/h/d) + blocks; false (draw untextured colour) if the GPU lacks ASTC
    // LDR, the header is invalid, or the upload fails - the bytes are then dropped so it is not retried every frame.
    // One GL texture per distinct atlas (2026-12-04): the 3 LOD meshes of a model share the same atlas bytes, so they
    // share one upload (was up to 3 copies). Reference-counted; released with the last mesh or on context release.
    std::unordered_map<std::uint64_t, std::pair<GLuint, int>> sharedTreeTextures_;
    // Paint glyph textures shared per material (addPaint); same reference counting as the tree atlases.
    std::unordered_map<std::uint64_t, std::pair<GLuint, int>> sharedPaintTextures_;
    void dropPaintTexture(Item& item) {
        if (!item.paintTex) return;
        auto it = sharedPaintTextures_.find(item.paintKey);
        if (it != sharedPaintTextures_.end() && --it->second.second <= 0) { glDeleteTextures(1, &it->second.first); sharedPaintTextures_.erase(it); }
        item.paintTex = 0; item.paintKey = 0;
    }
    // Uniform locations cached per program (Claude 2026-12-09). glGetUniformLocation is a host round trip on the
    // GitHub emulator (goldfish GL2Encoder::s_glGetUniformLocation has no client cache) and ran ~11 times per
    // detailed/paint draw. Explicit layout(location) for uniforms needs ES 3.1, so the lookup is cached here instead;
    // locations are fixed after link (ES 3.0 spec 2.12.6). Cleared in release() with the programs.
    std::unordered_map<std::string, GLint> uniformCache_;
    GLint uniform(GLuint program, const char* name) {
        std::string key = std::to_string(program); key += ':'; key += name;
        auto it = uniformCache_.find(key);
        if (it != uniformCache_.end()) return it->second;
        const GLint location = glGetUniformLocation(program, name);
        uniformCache_.emplace(std::move(key), location);
        return location;
    }
    void dropTreeTexture(Item& item) {
        if (!item.tex) return;
        auto it = sharedTreeTextures_.find(item.texKey);
        if (it != sharedTreeTextures_.end() && --it->second.second <= 0) { glDeleteTextures(1, &it->second.first); sharedTreeTextures_.erase(it); }
        item.tex = 0; item.texKey = 0;
    }
    bool treeTexture(Item& item) {
        if (item.tex) return true;
        if (item.astc.size() < 16) return false;
        std::uint64_t key = 1469598103934665603ull;
        for (auto b : item.astc) key = (key ^ b) * 1099511628211ull;
        if (auto found = sharedTreeTextures_.find(key); found != sharedTreeTextures_.end()) {
            item.tex = found->second.first; item.texKey = key; ++found->second.second;
            item.astc.clear(); item.astc.shrink_to_fit();
            return true;
        }
        if (astcSupport_ == 0) {
            const char* ext = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
            const char* ver = reinterpret_cast<const char*>(glGetString(GL_VERSION));
            const bool es32 = ver && (std::strstr(ver, "OpenGL ES 3.2") != nullptr);
            astcSupport_ = (es32 || (ext && std::strstr(ext, "GL_KHR_texture_compression_astc_ldr"))) ? 1 : -1;
        }
        const auto* h = item.astc.data();
        const auto le24 = [h](int o) { return int(h[o]) | (int(h[o + 1]) << 8) | (int(h[o + 2]) << 16); };
        const int w = le24(7), ht = le24(10);
        const bool valid = h[0] == 0x13 && h[1] == 0xAB && h[2] == 0xA1 && h[3] == 0x5C && h[4] == 8 && h[5] == 8 && h[6] == 1
            && w > 0 && ht > 0 && item.astc.size() == 16 + std::size_t((w + 7) / 8) * std::size_t((ht + 7) / 8) * 16;
        if (astcSupport_ < 0 || !valid) { item.astc.clear(); item.astc.shrink_to_fit(); return false; }
        while (glGetError() != GL_NO_ERROR) {}
        glGenTextures(1, &item.tex);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, item.tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, 0x93B7 /* GL_COMPRESSED_RGBA_ASTC_8x8_KHR */, w, ht, 0,
                               static_cast<GLsizei>(item.astc.size() - 16), item.astc.data() + 16);
        if (glGetError() != GL_NO_ERROR) { glDeleteTextures(1, &item.tex); item.tex = 0; item.astc.clear(); item.astc.shrink_to_fit(); return false; }
        uploadedBytes += item.astc.size() - 16;
        item.texKey = key; sharedTreeTextures_[key] = {item.tex, 1};
        item.astc.clear(); item.astc.shrink_to_fit();   // uploaded; the CPU copy is no longer needed
        return true;
    }
    int astcSupport_ = 0;   // 0 unknown, 1 yes, -1 no
    void ensureTreeProgram() {
        if (treeProgram_) return;
        const char* vertex = R"(#version 300 es
layout(location=0) in vec3 aPos;      // model units, z up
layout(location=1) in vec4 aNormal;   // snorm8
layout(location=2) in vec4 aColour;   // unorm8 rgb
layout(location=3) in vec2 iXY;       // tile units, y up
layout(location=4) in vec4 iYawScale; // yaw radians, sx, sy, sz (tile units)
layout(location=5) in vec2 aUV;       // atlas uv (TreeAssets.atlas)
layout(location=6) in float iZ;       // source absolute base, tile units
uniform int uTerrain;
uniform vec2 uModelLight;   // ambient, sun (was fixed 0.62 / 0.38)
uniform vec4 uTransform;
uniform float uLift;   // tile-unit height -> k (= unit px / camera distance)
uniform mat4 uMVP;
uniform float uDist;
out vec3 vColour;
out vec2 vUV;
out float vTex;
void main() {
    float c = cos(iYawScale.x), s = sin(iYawScale.x);
    vec2 q = aPos.xy * iYawScale.yz;
    vec2 tile = iXY + vec2(c * q.x - s * q.y, s * q.x + c * q.y);
    vec2 ndc = tile * uTransform.xy + uTransform.zw;
    float base = uTerrain == 2 ? iZ : 0.0;   // 1 = stand on the flat map, 2 = absolute source base
    float k = uTerrain != 0 ? (base + aPos.z * iYawScale.w) * uLift : min(aPos.z * iYawScale.w * uLift, 0.9);
    vec3 n = normalize(vec3(c * aNormal.x - s * aNormal.y, s * aNormal.x + c * aNormal.y, aNormal.z));
    float light = uModelLight.x + uModelLight.y * max(dot(n, normalize(vec3(-0.35, 0.45, 0.82))), 0.0);   // ours
    vColour = aColour.rgb * light;
    vUV = aUV; vTex = aNormal.w;
    gl_Position = uMVP * vec4(ndc, k * uDist, 1.0);
})";
        const char* fragment = R"(#version 300 es
precision mediump float;
in vec3 vColour;
in vec2 vUV;
in float vTex;
uniform sampler2D uTex;
uniform float uUseTex;
out vec4 colour;
void main() {
    // Textured parts: DvMt texture 0 x material colour x our light (vColour = colour x light). Tree textures are pure
    // grey (saturation 0, 43/43), so the material colour is what makes them green; landmarks get white (TreeAssets).
    colour = (vTex * uUseTex > 0.5) ? vec4(texture(uTex, vUV).rgb * vColour, 1.0) : vec4(vColour, 1.0);
})";
        GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = 0;
        try { fs = shader(GL_FRAGMENT_SHADER, fragment); } catch (...) { glDeleteShader(vs); throw; }
        treeProgram_ = glCreateProgram();
        glAttachShader(treeProgram_, vs); glAttachShader(treeProgram_, fs); glLinkProgram(treeProgram_);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint linked = 0; glGetProgramiv(treeProgram_, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<char, 4096> log{}; glGetProgramInfoLog(treeProgram_, log.size(), nullptr, log.data());
            glDeleteProgram(treeProgram_); treeProgram_ = 0;
            throw std::runtime_error(std::string("Tree program link: ") + log.data());
        }
        treeTransform_ = glGetUniformLocation(treeProgram_, "uTransform");
        treeLift_ = glGetUniformLocation(treeProgram_, "uLift");
        treeMVP_ = glGetUniformLocation(treeProgram_, "uMVP");
        treeDist_ = glGetUniformLocation(treeProgram_, "uDist");
        treeUseTex_ = glGetUniformLocation(treeProgram_, "uUseTex");
        treeTerrain_ = glGetUniformLocation(treeProgram_, "uTerrain");
        glUseProgram(treeProgram_); glUniform1i(glGetUniformLocation(treeProgram_, "uTex"), 0);
        if (treeUseTex_ < 0 || treeTransform_ < 0 || treeLift_ < 0 || treeMVP_ < 0 || treeDist_ < 0) throw std::runtime_error("Missing tree uniform");
    }
    GLuint surfaceProgram_ = 0;
    GLint surfaceMVP_ = -1, surfaceTransform_ = -1, surfaceUnit_ = -1, surfaceRadius_ = -1;
    GLint surfaceClip_ = -1, surfaceColour_ = -1, surfaceStripe_ = -1, surfaceSteep_ = -1;
    GLint surfaceGround_ = -1, surfaceGroundCount_ = -1, surfaceGroundColours_ = -1, surfaceGroundCell_ = -1;
    static constexpr int kGroundColours = 64;   // per-tile material stacks seen on real tiles: <= 40
    // Purpose: dedicated float surface shader; buildings keep their existing format.
    // Contract: shared native diffuse/ambient/AO model; optional steepness keys are
    // retained but default off because the native scene disables stylized shading.
    // Invocation: first detailed upload; lifecycle follows the native GL owner.
    // Verification: host GLES compilation and real mesh readback.
    void ensureSurfaceProgram() {
        if (surfaceProgram_) return;
        const char* vertex = R"(#version 300 es
layout(location=0) in vec3 aPosition;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec3 aExpansion;
uniform mat4 uMVP;
uniform vec4 uTransform;
uniform float uUnit, uRadius;
out highp vec2 vTile;
out highp vec3 vExpansion;
flat out highp vec3 vNormal;
void main() {
    vTile = aPosition.xy + (aExpansion.z < -0.5 ? vec2(0.0) : aExpansion.xy * uRadius);
    vExpansion = aExpansion; vNormal = aNormal;
    // Paint radius is otherwise unused; negative selects the flat ground plane
    // when the same retained glyph mesh survives a 3D -> Map mode change.
    float z = aExpansion.z < -0.5 && uRadius < 0.0 ? 0.0 : aPosition.z;
    gl_Position = uMVP * vec4(vTile * uTransform.xy + uTransform.zw, z * uUnit, 1.0);
})";
        const std::string fragment = std::string(R"(#version 300 es
precision highp float;
in vec2 vTile;
in vec3 vExpansion;
flat in vec3 vNormal;
uniform vec4 uClip, uColour, uStripe;
uniform int uPaint;
uniform sampler2D uPaintTexture;
uniform vec3 uSteep;
// iOS ground material raster (DaVinci::ground_fragment land-cover branch, FC10): stack index = rint(r * 255) of
// styleIndexTexture at textureCoord = (x, 1 - y); albedo = that stack's blended colour (styleTexture row), alpha 1;
// an index past the table is magenta, as on iOS.
uniform int uGround, uGroundCount;
uniform highp sampler2D uGroundIndex;
uniform vec4 uGroundColours[64];
uniform vec3 uGroundCell;   // span, col, row: this tile's cell in a (possibly ancestor) raster, rows from the north
uniform vec3 uFlatLook;     // on, ambient, sun: iPhone-measured flat look shared with buildings (davinci_lighting.hpp)
out vec4 colour;
)" ) + daVinciShader + R"(
void main() {
    if (vTile.x < uClip.x || vTile.y < uClip.y || vTile.x >= uClip.z || vTile.y >= uClip.w) discard;
    if (uPaint == 1) {
        vec2 uv = vExpansion.xy;
        if (any(lessThan(uv,vec2(0.0))) || any(greaterThan(uv,vec2(1.0)))) discard;
        float alpha = texture(uPaintTexture,uv).a * uColour.a;
        if (alpha <= 0.0) discard;
        colour = vec4(uColour.rgb,alpha); return;
    }
    if (vExpansion.z > 0.5 && dot(vExpansion.xy,vExpansion.xy) > 1.0) discard;
    if (uStripe.w > 0.5 && fract(dot(vTile,uStripe.xy)+uStripe.z) >= 0.5) discard;
    float light = 1.0;
    if (uSteep.z > uSteep.y) {
        float s = clamp(1.0-vNormal.z,0.0,1.0);
        float t = clamp((s-uSteep.y)/(uSteep.z-uSteep.y),0.0,1.0);
        light *= 1.0-uSteep.x*t;
    }
    vec4 albedo = uColour;
    if (uGround == 1) {
        vec2 cell = (uGroundCell.yz + vec2(vTile.x, 1.0 - vTile.y)) / uGroundCell.x;
        // Smooth edges (Claude 2026-12-07, user: "jagged, possible to do with triangles?"): iOS reads one texel
        // (ground_fragment: rint(sample.r*255)) but only shows the raster at z14-15; we magnify it (ancestor raster
        // at z16+), so one-texel steps show. Read the 4 texels around the point, give each stack its bilinear
        // weight, keep the heaviest stack and blend it with the runner-up across a ~1 screen-pixel band, so stack
        // borders follow the bilinear contour (marching-squares-like curve) instead of texel squares.
        ivec2 size = textureSize(uGroundIndex, 0);
        vec2 p = cell * vec2(size) - 0.5;
        ivec2 i0 = ivec2(floor(p));
        vec2 f = p - floor(p);
        int idx[4]; float wt[4];
        for (int t = 0; t < 4; t++) {
            ivec2 q = clamp(i0 + ivec2(t & 1, t >> 1), ivec2(0), size - 1);
            idx[t] = int(floor(texelFetch(uGroundIndex, q, 0).r * 255.0 + 0.5));
            wt[t] = ((t & 1) == 1 ? f.x : 1.0 - f.x) * ((t >> 1) == 1 ? f.y : 1.0 - f.y);
        }
        int best = idx[0], second = -1; float wBest = -1.0, wSecond = -1.0;
        for (int t = 0; t < 4; t++) {
            float w = 0.0;
            for (int u = 0; u < 4; u++) if (idx[u] == idx[t]) w += wt[u];
            if (idx[t] == best && w <= wBest) continue;
            if (w > wBest) { if (idx[t] != best) { second = best; wSecond = wBest; } best = idx[t]; wBest = w; }
            else if (idx[t] != best && idx[t] != second && w > wSecond) { second = idx[t]; wSecond = w; }
        }
        vec3 cBest = best < uGroundCount ? uGroundColours[best].rgb : vec3(1.0, 0.0, 1.0);
        if (second >= 0 && wSecond >= 0.0) {
            vec3 cSecond = second < uGroundCount ? uGroundColours[second].rgb : vec3(1.0, 0.0, 1.0);
            float d = wBest - wSecond;
            float t = clamp(0.5 + d / (2.0 * max(fwidth(d), 1e-4)), 0.0, 1.0);
            cBest = mix(cSecond, cBest, t);
        }
        albedo = vec4(cBest, 1.0);
    }
    vec3 n = dot(vNormal,vNormal) > 0.0 ? normalize(vNormal) : vec3(0.0,0.0,1.0);
    // Ground/roads: normalised so flat ground shows exactly its colour (matches the flat map layers drawn next to it,
    // user 2026-12-07 "the green doesn't match"); slopes and kerbs keep the relative sun shading of the flat look.
    vec3 lit = uFlatLook.x > 0.5 && uLightingEnabled != 0
        ? vec3((uFlatLook.y + uFlatLook.z * clamp(dot(uLightDirection,n),0.0,1.0))
               / max(uFlatLook.y + uFlatLook.z * clamp(uLightDirection.z,0.0,1.0), 1e-3))
        : daVinciLight(vNormal,0.0);
    colour = vec4(albedo.rgb * lit * light,albedo.a);
})";
        GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = 0;
        try { fs = shader(GL_FRAGMENT_SHADER, fragment.c_str()); } catch (...) { glDeleteShader(vs); throw; }
        surfaceProgram_ = glCreateProgram();
        glAttachShader(surfaceProgram_, vs); glAttachShader(surfaceProgram_, fs); glLinkProgram(surfaceProgram_);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint linked = 0; glGetProgramiv(surfaceProgram_, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<char,4096> log{}; glGetProgramInfoLog(surfaceProgram_, log.size(), nullptr, log.data());
            glDeleteProgram(surfaceProgram_); surfaceProgram_ = 0;
            throw std::runtime_error(std::string("Detailed surface program: ")+log.data());
        }
        surfaceMVP_ = glGetUniformLocation(surfaceProgram_, "uMVP");
        surfaceTransform_ = glGetUniformLocation(surfaceProgram_, "uTransform");
        surfaceUnit_ = glGetUniformLocation(surfaceProgram_, "uUnit");
        surfaceRadius_ = glGetUniformLocation(surfaceProgram_, "uRadius");
        surfaceClip_ = glGetUniformLocation(surfaceProgram_, "uClip");
        surfaceColour_ = glGetUniformLocation(surfaceProgram_, "uColour");
        surfaceStripe_ = glGetUniformLocation(surfaceProgram_, "uStripe");
        surfaceSteep_ = glGetUniformLocation(surfaceProgram_, "uSteep");
        surfaceGround_ = glGetUniformLocation(surfaceProgram_, "uGround");
        surfaceGroundCount_ = glGetUniformLocation(surfaceProgram_, "uGroundCount");
        surfaceGroundColours_ = glGetUniformLocation(surfaceProgram_, "uGroundColours");
        surfaceGroundCell_ = glGetUniformLocation(surfaceProgram_, "uGroundCell");
        glUseProgram(surfaceProgram_);
        glUniform1i(glGetUniformLocation(surfaceProgram_, "uGroundIndex"), 2);
        glUseProgram(program_);
        if (surfaceGround_ < 0) throw std::runtime_error("Missing ground uniform");
    }
    // base = byte offset of the piece inside a shared surface pool (ES 3.0 has no base-vertex draw).
    static void bindSurface(GLuint name, std::size_t base = 0) {
        glBindBuffer(GL_ARRAY_BUFFER, name);
        glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 36, reinterpret_cast<void*>(base));
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 36, reinterpret_cast<void*>(base + 24));
        glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, 36, reinterpret_cast<void*>(base + 12));
    }
    void ensureBuildingProgram() {
        if (buildingProgram_) return;
        const char* vertex = R"(#version 300 es
layout(location=0) in vec2 aPosition;   // int16, tile units * 16384, y up
layout(location=1) in float aHeight;    // uint16 decimetres
layout(location=2) in vec4 aColour;     // unorm8 rgb + pad
layout(location=3) in vec3 aNormal;
layout(location=4) in float aBase;
layout(location=5) in float aRel;       // uint16 decimetres above the part's lowest ring vertex (3D layout too)
uniform int uAbsolute; // aHeight is float tile-local absolute Z when enabled
uniform int uGroundRelative;  // 3D only: use aRel on the flat map instead of absolute Z
uniform vec2 uRelLift;        // k per decimetre, tile units per decimetre
uniform vec4 uTransform;
uniform float uLift;
uniform mat4 uMVP;    // map camera (Claude 2026-12-01 pitch)
uniform float uDist;  // camera distance in px; height px = k * uDist (k = old lift, still clamped to 0.9)
out vec3 vColour;
out highp vec3 vNormal;
out highp float vGroundDistance;
void main() {
    vec2 ndc = (aPosition / 16384.0) * uTransform.xy + uTransform.zw;
    float k = uAbsolute != 0 ? aHeight * uLift : min(aHeight * uLift, 0.9);
    vColour = aColour.rgb;
    vNormal = aNormal; vGroundDistance = aHeight-aBase;
    if (uGroundRelative != 0) {
        if (aColour.a > 0.5) { gl_Position = vec4(0.0, 0.0, 2.0, 1.0); return; }   // part MAP drops: clipped away
        k = aRel * uRelLift.x; vGroundDistance = aRel * uRelLift.y;
    }
    gl_Position = uMVP * vec4(ndc, k * uDist, 1.0);   // pitch 0: = (ndc, ., 1-k) like the old pitch-0 lift
})";
        const std::string fragment = std::string(R"(#version 300 es
precision highp float;
in vec3 vColour;
in vec3 vNormal;
in float vGroundDistance;
uniform vec4 uAlbedo;
out vec4 colour;
)" ) + daVinciShader + R"(
uniform vec3 uFlatLook;   // on, ambient, sun (iPhone-measured plain-building look; davinci_lighting.hpp)
void main() {
    vec3 n = dot(vNormal,vNormal) > 0.0 ? normalize(vNormal) : vec3(0.0,0.0,1.0);
    vec3 lit = uFlatLook.x > 0.5 && uLightingEnabled != 0
        ? vec3(uFlatLook.y + uFlatLook.z * clamp(dot(uLightDirection,n),0.0,1.0))
        : daVinciLight(vNormal,vGroundDistance);
    colour = vec4(uAlbedo.a > 0.5 ? uAlbedo.rgb * lit : vColour, 1.0);
})";
        GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = 0;
        try { fs = shader(GL_FRAGMENT_SHADER, fragment.c_str()); } catch (...) { glDeleteShader(vs); throw; }
        buildingProgram_ = glCreateProgram();
        glAttachShader(buildingProgram_, vs); glAttachShader(buildingProgram_, fs); glLinkProgram(buildingProgram_);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint linked = 0; glGetProgramiv(buildingProgram_, GL_LINK_STATUS, &linked);
        if (!linked) {
            std::array<char, 4096> log{}; glGetProgramInfoLog(buildingProgram_, log.size(), nullptr, log.data());
            glDeleteProgram(buildingProgram_); buildingProgram_ = 0;
            throw std::runtime_error(std::string("Building program link: ") + log.data());
        }
        buildingTransform_ = glGetUniformLocation(buildingProgram_, "uTransform");
        buildingLift_ = glGetUniformLocation(buildingProgram_, "uLift");
        buildingMVP_ = glGetUniformLocation(buildingProgram_, "uMVP");
        buildingDist_ = glGetUniformLocation(buildingProgram_, "uDist");
        buildingAbsolute_ = glGetUniformLocation(buildingProgram_, "uAbsolute");
        buildingAlbedo_ = glGetUniformLocation(buildingProgram_, "uAlbedo");
        if (buildingTransform_ < 0 || buildingLift_ < 0 || buildingMVP_ < 0 || buildingDist_ < 0)
            throw std::runtime_error("Missing building uniform");
    }
    static void bindBuilding(GLuint name, bool terrain) {
        const auto stride = terrain ? 32U : kBuildingStride;
        glBindBuffer(GL_ARRAY_BUFFER, name);
        glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
        glVertexAttribPointer(0, 2, GL_SHORT, GL_FALSE, stride, nullptr);
        glVertexAttribPointer(1, 1, terrain ? GL_FLOAT : GL_UNSIGNED_SHORT, GL_FALSE, stride, reinterpret_cast<void*>(terrain ? 12 : 4));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, reinterpret_cast<void*>(8));
        if (terrain) {
            glEnableVertexAttribArray(3); glEnableVertexAttribArray(4);
            glVertexAttribPointer(3,3,GL_BYTE,GL_TRUE,stride,reinterpret_cast<void*>(28));
            glVertexAttribPointer(4,1,GL_FLOAT,GL_FALSE,stride,reinterpret_cast<void*>(16));
            glEnableVertexAttribArray(5);
            glVertexAttribPointer(5,1,GL_UNSIGNED_SHORT,GL_FALSE,stride,reinterpret_cast<void*>(4));
        } else {
            glDisableVertexAttribArray(3); glDisableVertexAttribArray(4); glDisableVertexAttribArray(5);
            glVertexAttrib3f(3,0,0,1); glVertexAttrib1f(4,0); glVertexAttrib1f(5,0);
        }
    }
    static void check(const char* operation) {
        auto error = glGetError();
        if (error != GL_NO_ERROR) throw std::runtime_error(std::string(operation) + ": " + std::to_string(error));
    }
    static GLuint shader(GLenum type, const char* source) {
        GLuint name = glCreateShader(type); glShaderSource(name, 1, &source, nullptr); glCompileShader(name);
        GLint compiled = 0; glGetShaderiv(name, GL_COMPILE_STATUS, &compiled);
        if (!compiled) {
            std::array<char, 4096> log{}; glGetShaderInfoLog(name, log.size(), nullptr, log.data());
            glDeleteShader(name); throw std::runtime_error(std::string("Tile shader: ") + log.data());
        }
        return name;
    }
    GLint location(const char* name) {
        GLint value = glGetUniformLocation(program_, name);
        if (value < 0) throw std::runtime_error(std::string("Missing tile uniform ") + name);
        return value;
    }
    void releaseLayer() {
        if (layerFbo_) glDeleteFramebuffers(1, &layerFbo_);
        if (layerTex_) glDeleteTextures(1, &layerTex_);
        if (layerDepth_) glDeleteRenderbuffers(1, &layerDepth_);
        layerFbo_ = layerTex_ = layerDepth_ = 0;
    }
    void ensureLayer(int width, int height) {
        if (compositeProgram_ == 0) {
            const char* vertex = R"(#version 300 es
layout(location=0) in vec2 aPosition;
out vec2 vUv;
void main() { vUv = aPosition; gl_Position = vec4(aPosition * 2.0 - 1.0, 0.0, 1.0); })";
            const char* fragment = R"(#version 300 es
precision mediump float;
in vec2 vUv;
uniform sampler2D uLayer;
uniform float uAlpha;
out vec4 colour;
void main() { vec4 t = texture(uLayer, vUv); colour = vec4(t.rgb, t.a > 0.0 ? uAlpha : 0.0); })";
            GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = shader(GL_FRAGMENT_SHADER, fragment);
            compositeProgram_ = glCreateProgram();
            glAttachShader(compositeProgram_, vs); glAttachShader(compositeProgram_, fs); glLinkProgram(compositeProgram_);
            glDeleteShader(vs); glDeleteShader(fs);
            GLint linked = 0; glGetProgramiv(compositeProgram_, GL_LINK_STATUS, &linked);
            if (!linked) { glDeleteProgram(compositeProgram_); compositeProgram_ = 0; throw std::runtime_error("Fade program link failed"); }
            compositeLayer_ = glGetUniformLocation(compositeProgram_, "uLayer");
            compositeAlpha_ = glGetUniformLocation(compositeProgram_, "uAlpha");
            if (compositeLayer_ < 0 || compositeAlpha_ < 0) throw std::runtime_error("Missing fade uniform");
        }
        if (layerFbo_ != 0 && width == layerWidth_ && height == layerHeight_) return;
        releaseLayer();
        glGenTextures(1, &layerTex_); glBindTexture(GL_TEXTURE_2D, layerTex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenRenderbuffers(1, &layerDepth_); glBindRenderbuffer(GL_RENDERBUFFER, layerDepth_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
        glGenFramebuffers(1, &layerFbo_); glBindFramebuffer(GL_FRAMEBUFFER, layerFbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, layerTex_, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, layerDepth_);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            releaseLayer(); throw std::runtime_error("Fade layer incomplete: " + std::to_string(status));
        }
        layerWidth_ = width; layerHeight_ = height;
        check("Create fade layer");
    }
    GLuint layerFbo_ = 0, layerTex_ = 0, layerDepth_ = 0, compositeProgram_ = 0;
    GLint compositeLayer_ = -1, compositeAlpha_ = -1;
    int layerWidth_ = 0, layerHeight_ = 0;
    bool stencilOn_ = true, maskOn_ = true; int coverShadow_ = -1;
    // Purpose (Claude 2026-12-07, user screenshots: route on open road drawn pale): every building/tree fragment that
    // wins the depth test sets stencil bit 0x80, so NavGlLayer hides the route only where a building or tree is in
    // front of it - never where raised kerbs/sidewalks/bridge decks (detailed surfaces) also write depth. The flat
    // passes are finished before the 3D pass and begin() clears the stencil, so the bit lives until the nav layer.
    static constexpr GLuint kBuildingStencilBit = 0x80;
    // TILE-HEIGHT REWORK (2026-12-07): route occlusion ignores detailed surfaces only because they are re-based on a per-cell ground
    // minimum (DetailedSurface.onGround) while the route is flat. With real terrain, route and surfaces share one ground,
    // so surfaces could join the depth test again and this building-only stencil may be revisited.
    void markBuildingStencil() {
        setStencil(true);
        glStencilMask(kBuildingStencilBit);
        glStencilFunc(GL_ALWAYS, kBuildingStencilBit, kBuildingStencilBit);
        glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    }
    void setStencil(bool on) { if (on != stencilOn_) { if (on) glEnable(GL_STENCIL_TEST); else glDisable(GL_STENCIL_TEST); stencilOn_ = on; } }
    void setMask(bool on) { if (on != maskOn_) { const GLboolean v = on ? GL_TRUE : GL_FALSE; glColorMask(v, v, v, v); maskOn_ = on; } }
    void setCover(int mode) { if (mode != coverShadow_) { glUniform1i(coverMode_, mode); coverShadow_ = mode; } }
    static void bind(GLuint name, std::size_t base = 0) {   // base = byte offset of a pooled path's first vertex
        glBindBuffer(GL_ARRAY_BUFFER, name);
        glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, kStride, reinterpret_cast<void*>(base));
        glVertexAttribPointer(1, 2, GL_BYTE, GL_TRUE, kStride, reinterpret_cast<void*>(base + 8));
        glVertexAttribPointer(2, 1, GL_UNSIGNED_BYTE, GL_FALSE, kStride, reinterpret_cast<void*>(base + 10));
    }
    GLuint program_ = 0, vao_ = 0;
    GLint transform_ = -1, radius_ = -1, clip_ = -1, colour_ = -1, stripe_ = -1, coverMode_ = -1;
    int width_ = 1, height_ = 1;
    RetainedGpuBuffer cover_;
    std::unordered_map<std::uint64_t, std::unique_ptr<Item>> items_;
    std::uint64_t next_ = 0;
};
}  // namespace iosmaps
