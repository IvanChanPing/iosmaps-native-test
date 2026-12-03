#pragma once
// flyover_scene.hpp — the authentic iOS Flyover (photo-textured 3D) layer drawn INSIDE the map renderer (Claude 2026-12-01).
//
// WHAT: GPU owner for one prebaked Flyover scene (several decoded iOS style-98 tiles already placed in one local ENU frame by
//   /tmp/iosmaps-claude/build_scene.py, which reuses nmt3325 geography.world_positions). Mesh vertices = [east, up, south,
//   u, v] float32, grouped per atlas (one texture bind + draw range each); splat vertices = [east, up, south, r, g, b, a].
// WHY: user 2026-12-01 — the iOS-tile test app needs a 3D button that shows the Flyover buildings ON TOP OF the app's own
//   iOS map (never hiding it), tilted with the map. Drawing it in the same GL pass with the same camera matrix
//   (TileGpuRenderer::cameraPx) keeps the photo buildings glued to the map's streets at any pan/zoom/pitch.
// PLACEMENT: draw(camera, tx, ty, ppm, ground) maps ENU metres to the renderer's flat-pixel world (origin screen centre,
//   x right, y north/up-screen, z towards the viewer): x = ppm*east + tx, y = -ppm*south + ty, z = ppm*(up - ground).
//   tx/ty = the scene origin's flat-pixel offset from the camera centre; ppm = screen px per ground metre.
// SHADERS mirror verify_flyover_scene.cpp (host-verified 2026-12-01: HORSESHOE tower + Paris-LV rooftop pool rendered).
// STATUS: host-verified via verify_pitch (scene over tiles); Android on-screen result UNVERIFIED until the APK is run.
#include <GLES3/gl3.h>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace iosmaps {

struct FlyoverAtlas { int width = 0, height = 0, start = 0, count = 0; std::vector<std::uint8_t> rgba; };

class FlyoverScene {
public:
    FlyoverScene(const std::vector<std::uint8_t>& mesh, const std::vector<std::uint8_t>& splats,
                 std::vector<FlyoverAtlas> atlases) {
        if (mesh.empty() || mesh.size() % 20 != 0) throw std::invalid_argument("Flyover mesh must be 20-byte vertices");
        if (splats.size() % 28 != 0) throw std::invalid_argument("Flyover splats must be 28-byte vertices");
        const int meshVerts = static_cast<int>(mesh.size() / 20);
        for (const auto& a : atlases) {
            if (a.width <= 0 || a.height <= 0 || a.rgba.size() != static_cast<std::size_t>(a.width) * a.height * 4)
                throw std::invalid_argument("Flyover atlas size mismatch");
            if (a.start < 0 || a.count < 0 || a.start + a.count > meshVerts) throw std::invalid_argument("Flyover atlas range");
        }
        try {
            meshProgram_ = link(kMeshVs, kMeshFs);
            splatProgram_ = link(kSplatVs, kSplatFs);
            meshMvp_ = glGetUniformLocation(meshProgram_, "uMVP");
            meshTex_ = glGetUniformLocation(meshProgram_, "uTex");
            splatMvp_ = glGetUniformLocation(splatProgram_, "uMVP");
            if (meshMvp_ < 0 || meshTex_ < 0 || splatMvp_ < 0) throw std::runtime_error("Missing Flyover uniform");
            glGenVertexArrays(1, &meshVao_); glBindVertexArray(meshVao_);
            glGenBuffers(1, &meshVbo_); glBindBuffer(GL_ARRAY_BUFFER, meshVbo_);
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(mesh.size()), mesh.data(), GL_STATIC_DRAW);
            glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 20, nullptr);
            glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 20, reinterpret_cast<void*>(12));
            splatCount_ = static_cast<GLsizei>(splats.size() / 28);
            if (splatCount_ > 0) {
                glGenVertexArrays(1, &splatVao_); glBindVertexArray(splatVao_);
                glGenBuffers(1, &splatVbo_); glBindBuffer(GL_ARRAY_BUFFER, splatVbo_);
                glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(splats.size()), splats.data(), GL_STATIC_DRAW);
                glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 28, nullptr);
                glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 28, reinterpret_cast<void*>(12));
            }
            glBindVertexArray(0);
            for (const auto& a : atlases) {
                GLuint tex = 0; glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, a.width, a.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, a.rgba.data());
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                groups_.push_back({tex, a.start, a.count});
            }
            const GLenum error = glGetError();
            if (error != GL_NO_ERROR) throw std::runtime_error("Flyover upload GL error " + std::to_string(error));
        } catch (...) { release(true); throw; }
    }
    FlyoverScene(const FlyoverScene&) = delete;
    FlyoverScene& operator=(const FlyoverScene&) = delete;

    // camera = flat-pixel world -> clip (TileGpuRenderer::cameraPx). Caller has set depth test on, stencil off,
    // colour mask on (TileGpuRenderer::beginExternal3D) and restores renderer state afterwards (endExternal3D).
    void draw(const float* camera, float tx, float ty, float ppm, float ground) {
        // model: (east, up, south) -> (ppm*east + tx, -ppm*south + ty, ppm*(up - ground)); column-major.
        const float model[16] = {ppm, 0, 0, 0,   0, 0, ppm, 0,   0, -ppm, 0, 0,   tx, ty, -ppm * ground, 1};
        float mvp[16];
        for (int col = 0; col < 4; ++col) for (int row = 0; row < 4; ++row) {
            float sum = 0; for (int k = 0; k < 4; ++k) sum += camera[k * 4 + row] * model[col * 4 + k];
            mvp[col * 4 + row] = sum;
        }
        glDisable(GL_BLEND);
        glUseProgram(meshProgram_);
        glUniformMatrix4fv(meshMvp_, 1, GL_FALSE, mvp);
        glUniform1i(meshTex_, 0);
        glActiveTexture(GL_TEXTURE0);
        glBindVertexArray(meshVao_);
        for (const auto& g : groups_) {
            if (g.count == 0) continue;
            glBindTexture(GL_TEXTURE_2D, g.texture);
            glDrawArrays(GL_TRIANGLES, g.start, g.count);
        }
        if (splatCount_ > 0) {   // soft vegetation/detail splats: alpha-blended, depth-tested, no depth writes
            glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glUseProgram(splatProgram_);
            glUniformMatrix4fv(splatMvp_, 1, GL_FALSE, mvp);
            glBindVertexArray(splatVao_);
            glDepthMask(GL_FALSE);
            glDrawArrays(GL_TRIANGLES, 0, splatCount_);
            glDepthMask(GL_TRUE);
        }
        glBindVertexArray(0);
        draws++;
    }
    // current = this context still exists (delete names); false = context already lost (forget names only).
    void release(bool current) {
        if (current) {
            for (const auto& g : groups_) glDeleteTextures(1, &g.texture);
            if (meshVbo_) glDeleteBuffers(1, &meshVbo_);
            if (splatVbo_) glDeleteBuffers(1, &splatVbo_);
            if (meshVao_) glDeleteVertexArrays(1, &meshVao_);
            if (splatVao_) glDeleteVertexArrays(1, &splatVao_);
            if (meshProgram_) glDeleteProgram(meshProgram_);
            if (splatProgram_) glDeleteProgram(splatProgram_);
        }
        groups_.clear(); meshVbo_ = splatVbo_ = meshVao_ = splatVao_ = meshProgram_ = splatProgram_ = 0;
    }
    std::size_t draws = 0;

private:
    struct Group { GLuint texture; GLint start; GLsizei count; };
    std::vector<Group> groups_;
    GLuint meshProgram_ = 0, splatProgram_ = 0, meshVao_ = 0, meshVbo_ = 0, splatVao_ = 0, splatVbo_ = 0;
    GLint meshMvp_ = -1, meshTex_ = -1, splatMvp_ = -1;
    GLsizei splatCount_ = 0;

    static constexpr const char* kMeshVs = R"(#version 300 es
layout(location=0) in vec3 aPos;
layout(location=1) in vec2 aUv;
uniform mat4 uMVP;
out vec2 vUv;
void main() { vUv = vec2(aUv.x, 1.0 - aUv.y); gl_Position = uMVP * vec4(aPos, 1.0); })";
    static constexpr const char* kMeshFs = R"(#version 300 es
precision mediump float;
in vec2 vUv;
uniform sampler2D uTex;
out vec4 colour;
void main() { colour = texture(uTex, vUv); })";
    static constexpr const char* kSplatVs = R"(#version 300 es
layout(location=0) in vec3 aPos;
layout(location=1) in vec4 aCol;
uniform mat4 uMVP;
out vec4 vCol;
void main() { vCol = aCol; gl_Position = uMVP * vec4(aPos, 1.0); })";
    static constexpr const char* kSplatFs = R"(#version 300 es
precision mediump float;
in vec4 vCol;
out vec4 colour;
void main() { colour = vCol; })";

    static GLuint compile(GLenum type, const char* source) {
        GLuint s = glCreateShader(type); glShaderSource(s, 1, &source, nullptr); glCompileShader(s);
        GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            std::array<char, 2048> log{}; glGetShaderInfoLog(s, log.size(), nullptr, log.data());
            glDeleteShader(s); throw std::runtime_error(std::string("Flyover shader: ") + log.data());
        }
        return s;
    }
    static GLuint link(const char* vs, const char* fs) {
        GLuint v = compile(GL_VERTEX_SHADER, vs), f = 0;
        try { f = compile(GL_FRAGMENT_SHADER, fs); } catch (...) { glDeleteShader(v); throw; }
        GLuint p = glCreateProgram(); glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
        glDeleteShader(v); glDeleteShader(f);
        GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) { glDeleteProgram(p); throw std::runtime_error("Flyover program link failed"); }
        return p;
    }
};

}  // namespace iosmaps
