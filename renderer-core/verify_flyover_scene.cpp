// verify_flyover_scene — SLICE 3 host GLES render of ALL decoded Flyover tiles placed as ONE tilted scene (Claude 2026-12-01).
//
// WHAT: standalone host-EGL verifier that loads the combined multi-tile scene produced by /tmp/iosmaps-claude/build_scene.py
//   (scene.txt + mesh.bin + splats.bin + atlas-N.rgba under flyover-assets/scene/) and renders the whole Vegas block with
//   a tilted perspective camera. Mesh triangles are grouped per atlas (one texture bind + draw range each); splats drawn
//   alpha-blended over the mesh.
// WHY: slice 3 of the authentic Apple Flyover port into the iosmaps-rea test app. Proves tile-to-tile placement (each tile's
//   ECEF georeference → one common ENU frame, done in build_scene.py via the nmt3325 reference geography.world_positions) and
//   a full tilted block render, on the box (I view the PNG), before the android-demo app integration.
// FRAME: build_scene.py uses the ENU basis east/up/south, so world +Y is UP → camera up = (0,1,0) (unlike the single-tile
//   verifier whose local frame had up = -z).
// RUN: verify_flyover_scene <sceneDir> OUT.ppm [tiltDeg]   (sceneDir holds scene.txt + the bins + atlases)
// STATUS: host-render slice; on-device render UNVERIFIED (a later slice).
#include "host_egl_context.hpp"
#include <GLES3/gl3.h>
#include <cmath>
#include <array>
#include <cstring>
#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
std::vector<std::uint8_t> slurp(const std::string& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + p);
    return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), {});
}
std::vector<float> slurpF(const std::string& p) {
    auto b = slurp(p); std::vector<float> o(b.size() / 4); std::memcpy(o.data(), b.data(), o.size() * 4); return o;
}
GLuint compile(GLenum t, const char* s) {
    GLuint sh = glCreateShader(t); glShaderSource(sh, 1, &s, nullptr); glCompileShader(sh);
    GLint ok = 0; glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) { std::array<char, 4096> l{}; glGetShaderInfoLog(sh, l.size(), nullptr, l.data()); throw std::runtime_error(std::string("shader: ") + l.data()); }
    return sh;
}
GLuint link(const char* vs, const char* fs) {
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs), p = glCreateProgram();
    glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok); if (!ok) throw std::runtime_error("link failed");
    glDeleteShader(v); glDeleteShader(f); return p;
}
// Column-major 4x4 camera math (glUniformMatrix4fv transpose=GL_FALSE).
void perspectiveMat(float fovy, float aspect, float n, float f, float* m) {
    const float t = 1.f / std::tan(fovy * 0.5f);
    for (int i = 0; i < 16; ++i) m[i] = 0.f;
    m[0] = t / aspect; m[5] = t; m[10] = (f + n) / (n - f); m[11] = -1.f; m[14] = (2.f * f * n) / (n - f);
}
void lookAtMat(const float* eye, const float* c, const float* up, float* m) {
    float fwd[3] = {c[0]-eye[0], c[1]-eye[1], c[2]-eye[2]};
    float fl = std::sqrt(fwd[0]*fwd[0]+fwd[1]*fwd[1]+fwd[2]*fwd[2]); for (float& x : fwd) x /= fl;
    float s[3] = {fwd[1]*up[2]-fwd[2]*up[1], fwd[2]*up[0]-fwd[0]*up[2], fwd[0]*up[1]-fwd[1]*up[0]};
    float sl = std::sqrt(s[0]*s[0]+s[1]*s[1]+s[2]*s[2]); for (float& x : s) x /= sl;
    float u[3] = {s[1]*fwd[2]-s[2]*fwd[1], s[2]*fwd[0]-s[0]*fwd[2], s[0]*fwd[1]-s[1]*fwd[0]};
    m[0]=s[0]; m[4]=s[1]; m[8]=s[2]; m[12]=-(s[0]*eye[0]+s[1]*eye[1]+s[2]*eye[2]);
    m[1]=u[0]; m[5]=u[1]; m[9]=u[2]; m[13]=-(u[0]*eye[0]+u[1]*eye[1]+u[2]*eye[2]);
    m[2]=-fwd[0]; m[6]=-fwd[1]; m[10]=-fwd[2]; m[14]=(fwd[0]*eye[0]+fwd[1]*eye[1]+fwd[2]*eye[2]);
    m[3]=0; m[7]=0; m[11]=0; m[15]=1;
}
void mul4(const float* a, const float* b, float* o) {
    for (int col = 0; col < 4; ++col) for (int row = 0; row < 4; ++row) {
        float s = 0; for (int k = 0; k < 4; ++k) s += a[k*4+row] * b[col*4+k]; o[col*4+row] = s;
    }
}
struct Atlas { std::string file; int w, h, start, count; };
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3 || argc > 4) { std::cerr << "usage: verify_flyover_scene sceneDir OUT.ppm [tiltDeg]\n"; return 2; }
    using iosmaps::test::require;
    try {
        const std::string dir = argv[1], out = argv[2];
        const float tiltDeg = (argc >= 4) ? std::atof(argv[3]) : 40.f;
        std::ifstream scene(dir + "/scene.txt"); require(scene.good(), "no scene.txt");
        float bmin[3] = {0,0,0}, bmax[3] = {0,0,0};
        std::string meshFile, splatFile; int meshVerts = 0, splatVerts = 0;
        std::vector<Atlas> atlases;
        std::string line;
        while (std::getline(scene, line)) {
            std::istringstream ss(line); std::string tag; ss >> tag;
            if (tag == "bounds") ss >> bmin[0] >> bmin[1] >> bmin[2] >> bmax[0] >> bmax[1] >> bmax[2];
            else if (tag == "mesh") ss >> meshFile >> meshVerts;
            else if (tag == "splat") ss >> splatFile >> splatVerts;
            else if (tag == "atlas") { Atlas a; ss >> a.file >> a.w >> a.h >> a.start >> a.count; atlases.push_back(a); }
        }
        require(!atlases.empty() && meshVerts > 0, "empty scene");
        auto mesh = slurpF(dir + "/" + meshFile);                   // meshVerts * 5
        auto splat = splatVerts > 0 ? slurpF(dir + "/" + splatFile) : std::vector<float>{};  // splatVerts * 7

        const float cx = (bmin[0]+bmax[0])*0.5f, cy = (bmin[1]+bmax[1])*0.5f, cz = (bmin[2]+bmax[2])*0.5f;
        float half = std::max(std::max(bmax[0]-bmin[0], bmax[1]-bmin[1]), bmax[2]-bmin[2]) * 0.5f * 1.1f;
        require(half > 0, "degenerate bounds");
        const float PI = 3.14159265f, E = tiltDeg*PI/180.f, A = 45.f*PI/180.f;
        const float dist = half / std::tan(45.f*PI/360.f) * 1.4f;
        const float eye[3] = {cx + dist*std::cos(E)*std::cos(A), cy + dist*std::sin(E), cz + dist*std::cos(E)*std::sin(A)};
        const float center[3] = {cx, cy, cz}, up[3] = {0.f, 1.f, 0.f};   // ENU: +Y is up
        float proj[16], view[16], mvp[16];
        perspectiveMat(45.f*PI/180.f, 1.f, half*0.05f, dist + half*4.f, proj);
        lookAtMat(eye, center, up, view); mul4(proj, view, mvp);

        const int S = 1024;
        iosmaps::test::Context ctx(S, S);
        GLuint meshProg = link(
            "#version 300 es\nlayout(location=0) in vec3 aPos;\nlayout(location=1) in vec2 aUv;\nuniform mat4 uMVP;\nout vec2 vUv;\n"
            "void main(){ vUv = vec2(aUv.x, 1.0 - aUv.y); gl_Position = uMVP * vec4(aPos,1.0); }",
            "#version 300 es\nprecision mediump float;\nin vec2 vUv;\nuniform sampler2D uTex;\nout vec4 c;\nvoid main(){ c = texture(uTex, vUv); }");
        GLuint splatProg = link(
            "#version 300 es\nlayout(location=0) in vec3 aPos;\nlayout(location=1) in vec4 aCol;\nuniform mat4 uMVP;\nout vec4 vCol;\n"
            "void main(){ vCol = aCol; gl_Position = uMVP * vec4(aPos,1.0); }",
            "#version 300 es\nprecision mediump float;\nin vec4 vCol;\nout vec4 c;\nvoid main(){ c = vCol; }");

        GLuint mvao, mvbo; glGenVertexArrays(1, &mvao); glBindVertexArray(mvao);
        glGenBuffers(1, &mvbo); glBindBuffer(GL_ARRAY_BUFFER, mvbo);
        glBufferData(GL_ARRAY_BUFFER, mesh.size()*4, mesh.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 20, nullptr);
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 20, reinterpret_cast<void*>(12));

        std::vector<GLuint> tex(atlases.size());
        glGenTextures(atlases.size(), tex.data());
        for (std::size_t i = 0; i < atlases.size(); ++i) {
            auto rgba = slurp(dir + "/" + atlases[i].file);
            require(rgba.size() == (std::size_t)atlases[i].w * atlases[i].h * 4, "atlas size mismatch");
            glBindTexture(GL_TEXTURE_2D, tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, atlases[i].w, atlases[i].h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }

        glViewport(0, 0, S, S);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDisable(GL_CULL_FACE); glDisable(GL_BLEND);
        glClearColor(20.f/255, 20.f/255, 40.f/255, 1.f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glUseProgram(meshProg);
        glUniformMatrix4fv(glGetUniformLocation(meshProg, "uMVP"), 1, GL_FALSE, mvp);
        glUniform1i(glGetUniformLocation(meshProg, "uTex"), 0);
        glActiveTexture(GL_TEXTURE0); glBindVertexArray(mvao);
        for (std::size_t i = 0; i < atlases.size(); ++i) {
            glBindTexture(GL_TEXTURE_2D, tex[i]);
            glDrawArrays(GL_TRIANGLES, atlases[i].start, atlases[i].count);
        }
        require(glGetError() == GL_NO_ERROR, "mesh draw error");

        if (splatVerts > 0) {
            GLuint svao, svbo; glGenVertexArrays(1, &svao); glBindVertexArray(svao);
            glGenBuffers(1, &svbo); glBindBuffer(GL_ARRAY_BUFFER, svbo);
            glBufferData(GL_ARRAY_BUFFER, splat.size()*4, splat.data(), GL_STATIC_DRAW);
            glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 28, nullptr);
            glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 28, reinterpret_cast<void*>(12));
            glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glUseProgram(splatProg);
            glUniformMatrix4fv(glGetUniformLocation(splatProg, "uMVP"), 1, GL_FALSE, mvp);
            glDepthMask(GL_FALSE);
            glDrawArrays(GL_TRIANGLES, 0, splatVerts);
            glDepthMask(GL_TRUE); glDisable(GL_BLEND);
            require(glGetError() == GL_NO_ERROR, "splat draw error");
        }

        std::vector<std::uint8_t> px((std::size_t)S*S*4);
        glReadPixels(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        require(glGetError() == GL_NO_ERROR, "readback failed");
        std::size_t covered = 0;
        for (std::size_t i = 0; i < px.size(); i += 4) if (px[i] != 20 || px[i+1] != 20 || px[i+2] != 40) covered++;
        std::ofstream ppm(out, std::ios::binary); ppm << "P6\n" << S << ' ' << S << "\n255\n";
        for (int y = S-1; y >= 0; --y) for (int x = 0; x < S; ++x) ppm.write(reinterpret_cast<const char*>(&px[((std::size_t)y*S+x)*4]), 3);
        std::cout << "PASS atlases=" << atlases.size() << " meshVerts=" << meshVerts << " splatVerts=" << splatVerts
                  << " tilt=" << tiltDeg << " covered=" << covered << " bounds_y=[" << bmin[1] << "," << bmax[1] << "]"
                  << " renderer=" << glGetString(GL_RENDERER) << '\n';
    } catch (const std::exception& e) { std::cerr << "FAIL " << e.what() << '\n'; return 1; }
    return 0;
}
