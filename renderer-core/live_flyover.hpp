#pragma once
// live_flyover.hpp — LIVE iOS Flyover (photo-textured 3D + vegetation splats) streamed tile by tile and drawn INSIDE the
// test app's map renderer (Claude session 5zer, 2026-12-02).
//
// WHAT: GPU owner for any number of decoded iOS style-98 Flyover tiles (AppleFlyoverSource.Tile on the Java side). Each
//   tile = its height layers (mesh corners [east, north, height-above-tile-ground, u, v] float32, de-indexed, + one RGBA
//   atlas each) and its splat triangles (20-byte corners: east/north/height f32, sRGB RGBA u8, group u8, 3 pad).
// WHY: user 2026-12-02 — the test app (com.iosmaps.renderer.demo, "the smoother map") gets a "Flyover" button that shows
//   the live iOS Flyover anywhere, not only the 8 prebaked Las Vegas tiles of flyover_scene.hpp.
// PLACEMENT: draw() maps tile metres to the renderer's flat-pixel world (origin = screen centre, x right, y up, z towards
//   the viewer): x = ppm*east + tx, y = ppm*north + ty, z = ppm*(height + dz). tx/ty = tile centre offset in flat px,
//   ppm = screen px per ground metre, dz = tile ground minus the shared height datum (approved 2026-12-01: one datum for
//   every tile = no steps between tiles). Same camera matrix as the 2D map (TileGpuRenderer::cameraPx) = glued to it.
// SPLATS = the shading the user approved on the Google-map branch (claude/5zer-splat-shading, FlyoverTileOverlay.kt):
//   Apple Flyover::splat_fragment alpha = min(0.99, p * a * pow(b0*b1*b2, c)) with the tile's own per-layer (c, p),
//   premultiplied back-to-front "over" (each tile's triangles sorted far->near, tiles drawn far->near, depth-tested
//   against the meshes, no depth write). NOT ported here: that branch's separate splat target + linear-light resolve;
//   splats blend straight onto the map in encoded space (visible difference possible on dense trees; flagged).
// FADE (approved 2026-12-01): a tile drawn with alpha < 1 blends over what is under it; the caller also draws the tile it
//   replaces clipped to the new tile's square (clip rect in flat px; clip.z <= clip.x = no clip).
// STATUS: compile-only until built; on-device look UNVERIFIED (needs the user's eyes).
#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace iosmaps {

struct LiveFlyoverPart {
    int vertexCount = 0;                 // mesh corners (multiple of 3)
    std::vector<std::uint8_t> verts;     // vertexCount * 20 bytes
    int width = 0, height = 0;           // atlas size
    std::vector<std::uint8_t> rgba;      // width * height * 4 bytes, row 0 = first image row (like GLUtils.texImage2D)
    // Purpose: carry original decoded YUV420 samples from the existing buffer decoder, avoiding CPU RGB expansion.
    // Invocation: JNI upload on GL thread. Contract: tight full-size Y and half-size interleaved UV, copied before
    // decoder release; color mapping matches the approved overlay. Full mip chains, no new texture downsampling.
    // Verification: real-atlas GL parity/context-loss checks; device driver throughput pending.
    std::vector<std::uint8_t> y, uv;
    std::array<float, 9> matrix{};
    std::array<float, 2> range{};
};

class LiveFlyover {
public:
    static constexpr int kMeshStride = 20, kSplatStride = 20, kGroupFloats = 6, kMaxGroups = 24, kParams = 9;

    LiveFlyover() = default;
    LiveFlyover(const LiveFlyover&) = delete;
    LiveFlyover& operator=(const LiveFlyover&) = delete;

    // Uploads one tile (GL thread). groups = kGroupFloats per splat layer: [alphaConcentration, alphaPreFactor,
    // firstVert, vertCount, zMin, zMax]. Returns the tile id (never 0). Throws (and uploads nothing) on bad input.
    std::uint64_t add(std::vector<LiveFlyoverPart> parts, const std::vector<std::uint8_t>& splats, int splatVerts,
                      const std::vector<float>& groups) {
        ensurePrograms();
        if (splatVerts < 0 || splatVerts % 3 != 0 || splats.size() != static_cast<std::size_t>(splatVerts) * kSplatStride)
            throw std::invalid_argument("Live Flyover splat size mismatch");
        if (groups.size() % kGroupFloats != 0 || groups.size() / kGroupFloats > static_cast<std::size_t>(kMaxGroups))
            throw std::invalid_argument("Live Flyover splat groups");
        auto t = std::make_unique<Tile>();
        try {
            for (auto& p : parts) {
                if (p.vertexCount <= 0 || p.verts.size() != static_cast<std::size_t>(p.vertexCount) * kMeshStride)
                    throw std::invalid_argument("Live Flyover mesh size mismatch");
                const bool yuv = !p.y.empty();
                if (p.width <= 0 || p.height <= 0 || (!yuv && p.rgba.size() != static_cast<std::size_t>(p.width) * p.height * 4) ||
                    (yuv && (p.y.size() != static_cast<std::size_t>(p.width) * p.height ||
                        p.uv.size() != static_cast<std::size_t>((p.width + 1) / 2) * ((p.height + 1) / 2) * 2 || !p.rgba.empty())))
                    throw std::invalid_argument("Live Flyover atlas size mismatch");
                Part g;
                g.count = p.vertexCount;
                glGenVertexArrays(1, &g.vao); glBindVertexArray(g.vao);
                glGenBuffers(1, &g.vbo); glBindBuffer(GL_ARRAY_BUFFER, g.vbo);
                glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(p.verts.size()), p.verts.data(), GL_STATIC_DRAW);
                glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, kMeshStride, nullptr);
                glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, kMeshStride, reinterpret_cast<void*>(12));
                glGenTextures(1, &g.tex); glBindTexture(GL_TEXTURE_2D, g.tex);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, yuv ? GL_R8 : GL_RGBA8, p.width, p.height, 0,
                    yuv ? GL_RED : GL_RGBA, GL_UNSIGNED_BYTE, yuv ? p.y.data() : p.rgba.data());
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glGenerateMipmap(GL_TEXTURE_2D);
                if (yuv) {
                    glGenTextures(1, &g.texUv); glBindTexture(GL_TEXTURE_2D, g.texUv);
                    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, (p.width + 1) / 2, (p.height + 1) / 2, 0, GL_RG, GL_UNSIGNED_BYTE, p.uv.data());
                    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    glGenerateMipmap(GL_TEXTURE_2D);
                    g.matrix = p.matrix; g.range = p.range;
                }
                t->bytes += p.verts.size() + (yuv ? p.y.size() + p.uv.size() : p.rgba.size()) * 4 / 3;
                t->parts.push_back(g);
            }
            if (splatVerts > 0) {
                const int tris = splatVerts / 3;
                t->splatVerts = splatVerts;
                glGenVertexArrays(1, &t->splatVao); glBindVertexArray(t->splatVao);
                glGenBuffers(1, &t->splatVbo); glBindBuffer(GL_ARRAY_BUFFER, t->splatVbo);
                glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(splats.size()), splats.data(), GL_STATIC_DRAW);
                glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, kSplatStride, nullptr);
                glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, kSplatStride, reinterpret_cast<void*>(12));
                glEnableVertexAttribArray(2); glVertexAttribIPointer(2, 1, GL_UNSIGNED_BYTE, kSplatStride, reinterpret_cast<void*>(16));
                std::vector<std::uint32_t> order(static_cast<std::size_t>(splatVerts));
                for (int i = 0; i < splatVerts; ++i) order[static_cast<std::size_t>(i)] = static_cast<std::uint32_t>(i);
                glGenBuffers(1, &t->splatIbo); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, t->splatIbo);   // recorded in the VAO
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(order.size() * 4), order.data(), GL_DYNAMIC_DRAW);
                t->centroids.resize(static_cast<std::size_t>(tris) * 3);
                for (int tri = 0; tri < tris; ++tri) for (int a = 0; a < 3; ++a) {
                    float sum = 0;
                    for (int v = 0; v < 3; ++v) { float f; std::memcpy(&f, splats.data() + (3 * tri + v) * kSplatStride + 4 * a, 4); sum += f; }
                    t->centroids[static_cast<std::size_t>(3 * tri + a)] = sum / 3.f;
                }
                t->bytes += splats.size() + order.size() * 4;
            }
            const std::size_t ng = groups.size() / kGroupFloats;
            t->groupCount = static_cast<int>(ng);
            for (std::size_t g = 0; g < ng; ++g) { t->groups[2 * g] = groups[g * kGroupFloats]; t->groups[2 * g + 1] = groups[g * kGroupFloats + 1]; }
            glBindVertexArray(0);
            const GLenum error = glGetError();
            if (error != GL_NO_ERROR) throw std::runtime_error("Live Flyover upload GL error " + std::to_string(error));
        } catch (...) { releaseTile(*t, true); glBindVertexArray(0); throw; }
        const auto id = ++next_;
        tiles_.emplace(id, std::move(t));
        return id;
    }

    void remove(std::uint64_t id) {
        auto it = tiles_.find(id);
        if (it == tiles_.end()) return;
        releaseTile(*it->second, true);
        tiles_.erase(it);
    }
    std::size_t bytes(std::uint64_t id) const { auto it = tiles_.find(id); return it == tiles_.end() ? 0 : it->second->bytes; }

    // camera = flat px -> clip (TileGpuRenderer::cameraPx); eye = camera position in flat px. params = kParams floats per
    // id: tx, ty, ppm, dz, alpha, clipX0, clipY0, clipX1, clipY1. Entries draw in the given order (settled, then the
    // clipped tiles being replaced, then fading ones). Splats re-sort only after the eye moved more than sortRel of its
    // distance to the tile, within sortBudgetMs (nearest first). Returns how many tiles still wait for a re-sort.
    // Caller has depth test + depth write on, stencil and colour mask set; this leaves blend ON (src alpha) like before.
    int draw(const float* camera, const float* eye, const std::uint64_t* ids, const float* params, int n,
             float sortRel, double sortBudgetMs) {
        if (n <= 0) return 0;
        ensurePrograms();
        lastSorts = 0;
        // Pass 1: meshes (opaque unless fading).
        glUseProgram(meshProgram_);
        glUniformMatrix4fv(meshMvp_, 1, GL_FALSE, camera);
        glUniform1i(meshTex_, 0);
        glUniform1i(meshTexUv_, 1);
        glActiveTexture(GL_TEXTURE0);
        bool blend = false, offset = false;
        glDisable(GL_BLEND);
        for (int i = 0; i < n; ++i) {
            auto it = tiles_.find(ids[i]);
            if (it == tiles_.end()) continue;
            const float* p = params + kParams * i;
            const bool fading = p[4] < 0.999f;
            if (fading && !blend) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); blend = true; }
            if (fading && !offset) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(-1.f, -1.f); offset = true; }
            float model[16]; makeModel(p, model);
            glUniformMatrix4fv(meshModel_, 1, GL_FALSE, model);
            glUniform1f(meshAlpha_, p[4]);
            glUniform4f(meshClip_, p[5], p[6], p[7], p[8]);
            for (const auto& g : it->second->parts) {
                glBindVertexArray(g.vao);
                glUniform1i(meshYuv_, g.texUv ? 1 : 0);
                if (g.texUv) {
                    glUniformMatrix3fv(meshYuvM_, 1, GL_FALSE, g.matrix.data());
                    glUniform2fv(meshYuvY_, 1, g.range.data());
                    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, g.texUv);
                    glActiveTexture(GL_TEXTURE0);
                }
                glBindTexture(GL_TEXTURE_2D, g.tex);
                glDrawArrays(GL_TRIANGLES, 0, g.count);
            }
        }
        if (offset) glDisable(GL_POLYGON_OFFSET_FILL);
        // Pass 2: splats, tiles far -> near, each tile's triangles already far -> near.
        std::vector<std::pair<float, int>> order;
        for (int i = 0; i < n; ++i) {
            auto it = tiles_.find(ids[i]);
            if (it == tiles_.end() || it->second->splatVerts == 0) continue;
            const float* p = params + kParams * i;
            const float dx = eye[0] - p[0], dy = eye[1] - p[1], dzz = eye[2] - p[2] * p[3];
            order.emplace_back(dx * dx + dy * dy + dzz * dzz, i);
        }
        int pending = 0;
        if (!order.empty()) {
            // Re-sort (nearest first, within the budget; always at least one).
            std::vector<std::pair<float, int>> nearFirst(order);
            std::sort(nearFirst.begin(), nearFirst.end());
            const auto t0 = std::chrono::steady_clock::now();
            for (const auto& e : nearFirst) {
                Tile& t = *tiles_.at(ids[e.second]);
                const float* p = params + kParams * e.second;
                const float ppm = p[2] > 0 ? p[2] : 1.f;
                const float ce = (eye[0] - p[0]) / ppm, cn = (eye[1] - p[1]) / ppm, ch = eye[2] / ppm - p[3];
                const float dist = std::sqrt(ce * ce + cn * cn + ch * ch);
                const float me = ce - t.sortedCam[0], mn = cn - t.sortedCam[1], mh = ch - t.sortedCam[2];
                if (t.sorted && std::sqrt(me * me + mn * mn + mh * mh) <= sortRel * dist) continue;
                const double spent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (lastSorts > 0 && spent > sortBudgetMs) { pending++; continue; }
                sortTile(t, ce, cn, ch);
            }
            std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);
            glUseProgram(splatProgram_);
            glUniformMatrix4fv(splatMvp_, 1, GL_FALSE, camera);
            for (const auto& e : order) {
                const Tile& t = *tiles_.at(ids[e.second]);
                const float* p = params + kParams * e.second;
                float model[16]; makeModel(p, model);
                glUniformMatrix4fv(splatModel_, 1, GL_FALSE, model);
                glUniform1f(splatAlpha_, p[4]);
                glUniform4f(splatClip_, p[5], p[6], p[7], p[8]);
                if (t.groupCount > 0) glUniform2fv(splatGroups_, t.groupCount, t.groups.data());
                glBindVertexArray(t.splatVao);
                glDrawElements(GL_TRIANGLES, t.splatVerts, GL_UNSIGNED_INT, nullptr);
            }
            glDepthMask(GL_TRUE);
        }
        glBindVertexArray(0);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        return pending;
    }

    // current = the context still exists (delete GL names); false = it is already lost (forget the names only).
    void release(bool current) {
        for (auto& pair : tiles_) releaseTile(*pair.second, current);
        tiles_.clear();
        if (current) {
            if (meshProgram_) glDeleteProgram(meshProgram_);
            if (splatProgram_) glDeleteProgram(splatProgram_);
        }
        meshProgram_ = splatProgram_ = 0;
    }
    std::size_t tileCount() const { return tiles_.size(); }
    int lastSorts = 0;

private:
    struct Part { GLuint vao = 0, vbo = 0, tex = 0, texUv = 0; GLsizei count = 0;
        std::array<float, 9> matrix{}; std::array<float, 2> range{}; };
    struct Tile {
        std::vector<Part> parts;
        GLuint splatVao = 0, splatVbo = 0, splatIbo = 0;
        GLsizei splatVerts = 0;
        std::vector<float> centroids;            // x,y,z per splat triangle (tile metres)
        std::array<float, 2 * kMaxGroups> groups{};
        int groupCount = 0;
        bool sorted = false;
        float sortedCam[3] = {0, 0, 0};
        std::size_t bytes = 0;
    };
    std::unordered_map<std::uint64_t, std::unique_ptr<Tile>> tiles_;
    std::uint64_t next_ = 0;
    GLuint meshProgram_ = 0, splatProgram_ = 0;
    GLint meshMvp_ = -1, meshModel_ = -1, meshTex_ = -1, meshAlpha_ = -1, meshClip_ = -1;
    GLint meshTexUv_ = -1, meshYuv_ = -1, meshYuvM_ = -1, meshYuvY_ = -1;
    GLint splatMvp_ = -1, splatModel_ = -1, splatAlpha_ = -1, splatClip_ = -1, splatGroups_ = -1;

    static void makeModel(const float* p, float* m) {   // column-major: (e, n, h) -> (ppm e + tx, ppm n + ty, ppm (h + dz))
        const float ppm = p[2];
        const float v[16] = {ppm, 0, 0, 0,  0, ppm, 0, 0,  0, 0, ppm, 0,  p[0], p[1], ppm * p[3], 1};
        std::memcpy(m, v, sizeof v);
    }

    void sortTile(Tile& t, float ce, float cn, float ch) {
        const int tris = t.splatVerts / 3;
        std::vector<std::uint64_t> keys(static_cast<std::size_t>(tris));
        for (int i = 0; i < tris; ++i) {
            const float dx = t.centroids[3 * i] - ce, dy = t.centroids[3 * i + 1] - cn, dz = t.centroids[3 * i + 2] - ch;
            const float d2 = dx * dx + dy * dy + dz * dz;   // >= 0, so the float bits sort like the value
            std::uint32_t bits; std::memcpy(&bits, &d2, 4);
            keys[static_cast<std::size_t>(i)] = (static_cast<std::uint64_t>(~bits) << 32) | static_cast<std::uint32_t>(i);   // far first
        }
        std::sort(keys.begin(), keys.end());
        std::vector<std::uint32_t> idx(static_cast<std::size_t>(tris) * 3);
        for (int j = 0; j < tris; ++j) {
            const std::uint32_t i = static_cast<std::uint32_t>(keys[static_cast<std::size_t>(j)] & 0xffffffffu);
            idx[3 * j] = 3 * i; idx[3 * j + 1] = 3 * i + 1; idx[3 * j + 2] = 3 * i + 2;
        }
        glBindVertexArray(0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, t.splatIbo);
        glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(idx.size() * 4), idx.data());
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        t.sorted = true; t.sortedCam[0] = ce; t.sortedCam[1] = cn; t.sortedCam[2] = ch;
        lastSorts++;
    }

    static void releaseTile(Tile& t, bool current) {
        if (current) {
            for (auto& g : t.parts) {
                if (g.tex) glDeleteTextures(1, &g.tex);
                if (g.texUv) glDeleteTextures(1, &g.texUv);
                if (g.vbo) glDeleteBuffers(1, &g.vbo);
                if (g.vao) glDeleteVertexArrays(1, &g.vao);
            }
            if (t.splatVbo) glDeleteBuffers(1, &t.splatVbo);
            if (t.splatIbo) glDeleteBuffers(1, &t.splatIbo);
            if (t.splatVao) glDeleteVertexArrays(1, &t.splatVao);
        }
        t.parts.clear(); t.splatVao = t.splatVbo = t.splatIbo = 0; t.splatVerts = 0;
    }

    void ensurePrograms() {
        if (meshProgram_ && splatProgram_) return;
        meshProgram_ = link(kMeshVs, kMeshFs);
        meshMvp_ = glGetUniformLocation(meshProgram_, "uMVP"); meshModel_ = glGetUniformLocation(meshProgram_, "uModel");
        meshTex_ = glGetUniformLocation(meshProgram_, "uTex"); meshAlpha_ = glGetUniformLocation(meshProgram_, "uAlpha");
        meshClip_ = glGetUniformLocation(meshProgram_, "uClip");
        meshTexUv_ = glGetUniformLocation(meshProgram_, "uTexUv"); meshYuv_ = glGetUniformLocation(meshProgram_, "uYuv");
        meshYuvM_ = glGetUniformLocation(meshProgram_, "uYuvM"); meshYuvY_ = glGetUniformLocation(meshProgram_, "uYuvY");
        splatProgram_ = link(kSplatVs, kSplatFs);
        splatMvp_ = glGetUniformLocation(splatProgram_, "uMVP"); splatModel_ = glGetUniformLocation(splatProgram_, "uModel");
        splatAlpha_ = glGetUniformLocation(splatProgram_, "uAlpha"); splatClip_ = glGetUniformLocation(splatProgram_, "uClip");
        splatGroups_ = glGetUniformLocation(splatProgram_, "uGroups");
        if (meshMvp_ < 0 || meshModel_ < 0 || meshTex_ < 0 || meshAlpha_ < 0 || meshClip_ < 0 || splatMvp_ < 0 ||
            splatModel_ < 0 || splatAlpha_ < 0 || splatClip_ < 0 || splatGroups_ < 0 || meshTexUv_ < 0 || meshYuv_ < 0 || meshYuvM_ < 0 || meshYuvY_ < 0)
            throw std::runtime_error("Missing live Flyover uniform");
    }

    static constexpr const char* kMeshVs = R"(#version 300 es
layout(location=0) in vec3 aPos;
layout(location=1) in vec2 aUv;
uniform mat4 uMVP;
uniform mat4 uModel;
out vec2 vUv;
out vec2 vFlat;
void main() { vec4 w = uModel * vec4(aPos, 1.0); vFlat = w.xy; vUv = aUv; gl_Position = uMVP * w; })";
    // Atlas sampled at (u, 1 - v), as the Google-map overlay (FlyoverTileOverlay) and nmt3325's glTF export do.
    static constexpr const char* kMeshFs = R"(#version 300 es
precision highp float;
in vec2 vUv;
in vec2 vFlat;
uniform sampler2D uTex;
uniform sampler2D uTexUv;
uniform int uYuv;
uniform mat3 uYuvM;
uniform vec2 uYuvY;
uniform float uAlpha;
uniform vec4 uClip;
out vec4 colour;
void main() {
  if (uClip.z > uClip.x && (vFlat.x < uClip.x || vFlat.x > uClip.z || vFlat.y < uClip.y || vFlat.y > uClip.w)) discard;
  vec2 tc = vec2(vUv.x, 1.0 - vUv.y);
  vec3 rgb = uYuv == 1
    ? clamp(uYuvM * vec3((texture(uTex, tc).r - uYuvY.x) * uYuvY.y, texture(uTexUv, tc).rg - 0.5), 0.0, 1.0)
    : texture(uTex, tc).rgb;
  colour = vec4(rgb, uAlpha); })";
    static constexpr const char* kSplatVs = R"(#version 300 es
layout(location=0) in vec3 aPos;
layout(location=1) in vec4 aCol;
layout(location=2) in uint aGroup;
uniform mat4 uMVP;
uniform mat4 uModel;
uniform vec2 uGroups[24];
flat out vec4 vCol;
out vec3 vBary;
flat out vec2 vAlpha;
out vec2 vFlat;
void main() {
  vec4 w = uModel * vec4(aPos, 1.0); vFlat = w.xy; gl_Position = uMVP * w;
  int k = gl_VertexID % 3;
  vBary = vec3(k == 0 ? 1.0 : 0.0, k == 1 ? 1.0 : 0.0, k == 2 ? 1.0 : 0.0);
  vCol = aCol; vAlpha = uGroups[min(aGroup, 23u)]; })";
    static constexpr const char* kSplatFs = R"(#version 300 es
precision highp float;
flat in vec4 vCol;
in vec3 vBary;
flat in vec2 vAlpha;
in vec2 vFlat;
uniform float uAlpha;
uniform vec4 uClip;
out vec4 colour;
void main() {
  if (uClip.z > uClip.x && (vFlat.x < uClip.x || vFlat.x > uClip.z || vFlat.y < uClip.y || vFlat.y > uClip.w)) discard;
  float p = vBary.x * vBary.y * vBary.z;
  if (p <= 0.0 || vCol.a <= 0.0) discard;
  float a = min(0.99, vAlpha.y * vCol.a * pow(p, vAlpha.x)) * uAlpha;
  colour = vec4(vCol.rgb * a, a); })";

    static GLuint compile(GLenum type, const char* source) {
        GLuint s = glCreateShader(type); glShaderSource(s, 1, &source, nullptr); glCompileShader(s);
        GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            std::array<char, 2048> log{}; glGetShaderInfoLog(s, static_cast<GLsizei>(log.size()), nullptr, log.data());
            glDeleteShader(s); throw std::runtime_error(std::string("Live Flyover shader: ") + log.data());
        }
        return s;
    }
    static GLuint link(const char* vs, const char* fs) {
        GLuint v = compile(GL_VERTEX_SHADER, vs), f = 0;
        try { f = compile(GL_FRAGMENT_SHADER, fs); } catch (...) { glDeleteShader(v); throw; }
        GLuint p = glCreateProgram(); glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
        glDeleteShader(v); glDeleteShader(f);
        GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) {
            std::array<char, 2048> log{}; glGetProgramInfoLog(p, static_cast<GLsizei>(log.size()), nullptr, log.data());
            glDeleteProgram(p); throw std::runtime_error(std::string("Live Flyover link: ") + log.data());
        }
        return p;
    }
};

}  // namespace iosmaps
