// verify_flyover_render — SLICE 1 host GLES render of ONE authentic iOS-27 Flyover tile's TEXTURED MESH (Claude 2026-12-01).
//
// WHAT: a standalone host-EGL verifier (no TileGpuRenderer, no Android) that loads one decoded Apple Flyover tile
//   (mesh-xyz-f32le.bin, mesh-uv-f32le.bin, mesh-position-indices-u32le.bin, mesh-uv-indices-u32le.bin) plus its
//   atlas as raw RGBA, de-indexes the mesh, and draws it top-down (orthographic over the mesh's own local XY) to a
//   PPM. Face-materials are all atlas-0 for the slice-1 tile, so one texture is bound.
// WHY: slice 1 of porting the authentic Apple Flyover (photo-textured 3D — the "images on them" buildings) into the
//   iosmaps-rea test app's native GLES renderer. This proves the textured-mesh GL pass + atlas sampling + local
//   placement on the box (I view the PPM) BEFORE any on-device or TileGpuRenderer integration. Later slices add the
//   triangle-splat pass (S2), multi-tile ECEF placement (S3), and the android-demo satellite-3D mode (S4).
// HOW THE CONTRACT WAS READ (2026-12-01): mesh positions are local metres (this tile ~31x31 m, z~-613); UV in [0,1];
//   positions and UVs are SEPARATELY indexed (position-indices vs uv-indices, OBJ-style) so we de-index to a flat
//   per-vertex array. UV is sampled at (u, 1 - v): nmt3325's glTF exporter flips v for glTF's top-left image origin,
//   and our raw atlas is uploaded PIL-top-row-first (texcoord t=0 == top row), so the same flip reproduces its
//   proven-correct render.
// RUN: verify_flyover_render OUT.ppm <tileDir> <atlasRGBA> <atlasW> <atlasH>
// STATUS: host-render slice; on-device render UNVERIFIED (a later slice). PASS printed with covered-pixel count.
#include "host_egl_context.hpp"
#include <GLES3/gl3.h>
#include <cmath>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
std::vector<std::uint8_t> slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path);
    return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), {});
}
template <class T>
std::vector<T> slurpAs(const std::string& path) {
    auto bytes = slurp(path);
    if (bytes.size() % sizeof(T) != 0) throw std::runtime_error("bad length " + path);
    std::vector<T> out(bytes.size() / sizeof(T));
    std::memcpy(out.data(), bytes.data(), bytes.size());
    return out;
}
GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        std::array<char, 4096> log{};
        glGetShaderInfoLog(s, log.size(), nullptr, log.data());
        throw std::runtime_error(std::string("shader: ") + log.data());
    }
    return s;
}
// Column-major 4x4 camera math for the tilt pass (glUniformMatrix4fv transpose=GL_FALSE expects column-major).
void perspectiveMat(float fovy, float aspect, float n, float f, float* m) {
    const float t = 1.f / std::tan(fovy * 0.5f);
    for (int i = 0; i < 16; ++i) m[i] = 0.f;
    m[0] = t / aspect; m[5] = t; m[10] = (f + n) / (n - f); m[11] = -1.f; m[14] = (2.f * f * n) / (n - f);
}
void lookAtMat(const float* eye, const float* c, const float* up, float* m) {
    float fwd[3] = {c[0] - eye[0], c[1] - eye[1], c[2] - eye[2]};
    float fl = std::sqrt(fwd[0]*fwd[0] + fwd[1]*fwd[1] + fwd[2]*fwd[2]); for (float& x : fwd) x /= fl;
    float s[3] = {fwd[1]*up[2]-fwd[2]*up[1], fwd[2]*up[0]-fwd[0]*up[2], fwd[0]*up[1]-fwd[1]*up[0]};
    float sl = std::sqrt(s[0]*s[0] + s[1]*s[1] + s[2]*s[2]); for (float& x : s) x /= sl;
    float u[3] = {s[1]*fwd[2]-s[2]*fwd[1], s[2]*fwd[0]-s[0]*fwd[2], s[0]*fwd[1]-s[1]*fwd[0]};
    m[0]=s[0]; m[4]=s[1]; m[8]=s[2]; m[12]=-(s[0]*eye[0]+s[1]*eye[1]+s[2]*eye[2]);
    m[1]=u[0]; m[5]=u[1]; m[9]=u[2]; m[13]=-(u[0]*eye[0]+u[1]*eye[1]+u[2]*eye[2]);
    m[2]=-fwd[0]; m[6]=-fwd[1]; m[10]=-fwd[2]; m[14]=(fwd[0]*eye[0]+fwd[1]*eye[1]+fwd[2]*eye[2]);
    m[3]=0; m[7]=0; m[11]=0; m[15]=1;
}
void mul4(const float* a, const float* b, float* o) {   // column-major o = a*b
    for (int col = 0; col < 4; ++col)
        for (int row = 0; row < 4; ++row) {
            float s = 0; for (int k = 0; k < 4; ++k) s += a[k*4+row] * b[col*4+k];
            o[col*4+row] = s;
        }
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 6 || argc > 7) {
        std::cerr << "usage: verify_flyover_render OUT.ppm tileDir atlasRGBA atlasW atlasH [tiltDeg]\n";
        return 2;
    }
    using iosmaps::test::require;
    try {
        const std::string out = argv[1], dir = argv[2], atlasPath = argv[3];
        const int aw = std::atoi(argv[4]), ah = std::atoi(argv[5]);
        require(aw > 0 && ah > 0, "bad atlas size");

        auto xyz = slurpAs<float>(dir + "/mesh-xyz-f32le.bin");         // verts*3
        auto uv = slurpAs<float>(dir + "/mesh-uv-f32le.bin");           // uvs*2
        auto pidx = slurpAs<std::uint32_t>(dir + "/mesh-position-indices-u32le.bin");
        auto uidx = slurpAs<std::uint32_t>(dir + "/mesh-uv-indices-u32le.bin");
        auto atlas = slurp(atlasPath);
        require(xyz.size() % 3 == 0 && uv.size() % 2 == 0, "bad mesh array length");
        require(pidx.size() == uidx.size() && pidx.size() % 3 == 0, "index count mismatch");
        require(atlas.size() == static_cast<std::size_t>(aw) * ah * 4, "atlas size != w*h*4");
        const std::size_t count = pidx.size();

        // De-index to a flat interleaved array: [x,y,z,u,v] per emitted vertex.
        std::vector<float> verts(count * 5);
        float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f, minz = 1e30f, maxz = -1e30f;
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t pi = pidx[i], ui = uidx[i];
            require(pi * 3 + 2 < xyz.size() && ui * 2 + 1 < uv.size(), "index out of range");
            float* v = verts.data() + i * 5;
            v[0] = xyz[pi * 3]; v[1] = xyz[pi * 3 + 1]; v[2] = xyz[pi * 3 + 2];
            v[3] = uv[ui * 2]; v[4] = uv[ui * 2 + 1];
            minx = std::min(minx, v[0]); maxx = std::max(maxx, v[0]);
            miny = std::min(miny, v[1]); maxy = std::max(maxy, v[1]);
            minz = std::min(minz, v[2]); maxz = std::max(maxz, v[2]);
        }
        const float cx = (minx + maxx) * 0.5f, cy = (miny + maxy) * 0.5f, cz = (minz + maxz) * 0.5f;
        const float half = std::max(std::max(maxx - minx, maxy - miny), maxz - minz) * 0.5f * 1.05f;
        require(half > 0, "degenerate mesh extent");

        // Camera (S3 tilt, 2026-12-01). Verified from nmt3325 geography.py (ecef = local@R.T + t) that Apple's local
        // +z points DOWN, so world up = (0,0,-1). Default elevation 40 deg (argv[6] overrides) gives an oblique view so
        // buildings stand up and are visible — a top-down view shows only roofs ("if it's not tilted you can't see it").
        const float PI = 3.14159265f;
        const float tiltDeg = (argc >= 7) ? static_cast<float>(std::atof(argv[6])) : 40.f;
        float mvp[16];
        {
            const float E = tiltDeg * PI / 180.f, A = 45.f * PI / 180.f;
            const float dist = half / std::tan(45.f * PI / 360.f) * 1.4f;
            const float eye[3] = {cx + dist * std::cos(E) * std::cos(A),
                                  cy + dist * std::cos(E) * std::sin(A),
                                  cz - dist * std::sin(E)};            // world up is -z, so rise by -sin(E)
            const float center[3] = {cx, cy, cz}, up[3] = {0.f, 0.f, -1.f};
            float proj[16], view[16];
            perspectiveMat(45.f * PI / 180.f, 1.f, half * 0.05f, dist + half * 4.f, proj);
            lookAtMat(eye, center, up, view);
            mul4(proj, view, mvp);
        }

        const int S = 1024;
        iosmaps::test::Context ctx(S, S);

        const char* vsrc = R"(#version 300 es
layout(location=0) in vec3 aPos;
layout(location=1) in vec2 aUv;
uniform mat4 uMVP;
out vec2 vUv;
void main() {
    vUv = vec2(aUv.x, 1.0 - aUv.y);                 // match nmt3325 glTF export (top-left image origin)
    gl_Position = uMVP * vec4(aPos, 1.0);
})";
        const char* fsrc = R"(#version 300 es
precision mediump float;
in vec2 vUv;
uniform sampler2D uTex;
out vec4 colour;
void main() { colour = texture(uTex, vUv); })";

        GLuint vs = compile(GL_VERTEX_SHADER, vsrc), fs = compile(GL_FRAGMENT_SHADER, fsrc);
        GLuint prog = glCreateProgram();
        glAttachShader(prog, vs); glAttachShader(prog, fs); glLinkProgram(prog);
        GLint linked = 0; glGetProgramiv(prog, GL_LINK_STATUS, &linked);
        require(linked, "link failed");
        glDeleteShader(vs); glDeleteShader(fs);

        GLuint tex = 0; glGenTextures(1, &tex);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, aw, ah, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlas.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        GLuint vao = 0, vbo = 0;
        glGenVertexArrays(1, &vao); glBindVertexArray(vao);
        glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float), verts.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 20, nullptr);
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 20, reinterpret_cast<void*>(12));

        glViewport(0, 0, S, S);
        glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDisable(GL_CULL_FACE); glDisable(GL_BLEND);
        glClearColor(20.f / 255, 20.f / 255, 40.f / 255, 1.f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glUseProgram(prog);
        glUniformMatrix4fv(glGetUniformLocation(prog, "uMVP"), 1, GL_FALSE, mvp);
        glUniform1i(glGetUniformLocation(prog, "uTex"), 0);
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(count));
        require(glGetError() == GL_NO_ERROR, "draw error");

        // S2 (2026-12-01): triangle-splat pass — Apple soft vegetation/detail splats. Each decoded splat RECORD is one
        // triangle (3 consecutive splat-xyz verts, same local-metre frame as the mesh) coloured by splat-material20
        // (bytes 0..3 = R,G,B,A; nmt3325 pack_material20 packs attr channels 1,2,3,0 * 255). Drawn alpha-blended over
        // the opaque mesh. The remaining 16 bytes/record (float size/orientation) are not used yet — flat coloured tris
        // are the honest first cut; the soft falloff is a later refinement.
        std::size_t splatTris = 0;
        {
            auto sxyz = slurpAs<float>(dir + "/splat-xyz-f32le.bin");
            auto smat = slurp(dir + "/splat-material20.bin");
            if (!sxyz.empty() && sxyz.size() % 9 == 0 && smat.size() == (sxyz.size() / 9) * 20) {
                const std::size_t recs = sxyz.size() / 9;   // 3 verts * 3 floats per record
                splatTris = recs;
                std::vector<float> sv(recs * 3 * 7);        // [x,y,z,r,g,b,a] per vertex
                for (std::size_t r = 0; r < recs; ++r) {
                    const float rr = smat[r * 20] / 255.f, gg = smat[r * 20 + 1] / 255.f;
                    const float bb = smat[r * 20 + 2] / 255.f, aa = smat[r * 20 + 3] / 255.f;
                    for (int v = 0; v < 3; ++v) {
                        float* o = sv.data() + (r * 3 + v) * 7;
                        const std::size_t p = (r * 3 + v) * 3;
                        o[0] = sxyz[p]; o[1] = sxyz[p + 1]; o[2] = sxyz[p + 2];
                        o[3] = rr; o[4] = gg; o[5] = bb; o[6] = aa;
                    }
                }
                const char* svsrc = R"(#version 300 es
layout(location=0) in vec3 aPos;
layout(location=1) in vec4 aCol;
uniform mat4 uMVP;
out vec4 vCol;
void main() { vCol = aCol; gl_Position = uMVP * vec4(aPos, 1.0); })";
                const char* sfsrc = R"(#version 300 es
precision mediump float;
in vec4 vCol;
out vec4 colour;
void main() { colour = vCol; })";
                GLuint svs = compile(GL_VERTEX_SHADER, svsrc), sfs = compile(GL_FRAGMENT_SHADER, sfsrc);
                GLuint sprog = glCreateProgram();
                glAttachShader(sprog, svs); glAttachShader(sprog, sfs); glLinkProgram(sprog);
                GLint slinked = 0; glGetProgramiv(sprog, GL_LINK_STATUS, &slinked); require(slinked, "splat link failed");
                glDeleteShader(svs); glDeleteShader(sfs);
                GLuint svao = 0, svbo = 0;
                glGenVertexArrays(1, &svao); glBindVertexArray(svao);
                glGenBuffers(1, &svbo); glBindBuffer(GL_ARRAY_BUFFER, svbo);
                glBufferData(GL_ARRAY_BUFFER, sv.size() * sizeof(float), sv.data(), GL_STATIC_DRAW);
                glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 28, nullptr);
                glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 28, reinterpret_cast<void*>(12));
                glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glUseProgram(sprog);
                glUniformMatrix4fv(glGetUniformLocation(sprog, "uMVP"), 1, GL_FALSE, mvp);
                glDepthMask(GL_FALSE);   // splats are translucent: test depth but don't occlude later splats
                glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(recs * 3));
                glDepthMask(GL_TRUE);
                require(glGetError() == GL_NO_ERROR, "splat draw error");
                glDisable(GL_BLEND);
                glDeleteBuffers(1, &svbo); glDeleteVertexArrays(1, &svao); glDeleteProgram(sprog);
            }
        }

        std::vector<std::uint8_t> px(static_cast<std::size_t>(S) * S * 4);
        glReadPixels(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        require(glGetError() == GL_NO_ERROR, "readback failed");
        std::size_t covered = 0;
        for (std::size_t i = 0; i < px.size(); i += 4)
            if (px[i] != 20 || px[i + 1] != 20 || px[i + 2] != 40) covered++;

        std::ofstream ppm(out, std::ios::binary);
        ppm << "P6\n" << S << ' ' << S << "\n255\n";
        for (int y = S - 1; y >= 0; --y)
            for (int x = 0; x < S; ++x)
                ppm.write(reinterpret_cast<const char*>(&px[(static_cast<std::size_t>(y) * S + x) * 4]), 3);

        std::cout << "PASS tris=" << count / 3 << " splatTris=" << splatTris << " verts=" << xyz.size() / 3
                  << " atlas=" << aw << "x" << ah << " extent_m=" << (half * 2) << " tilt=" << tiltDeg << " covered=" << covered
                  << " renderer=" << glGetString(GL_RENDERER) << '\n';
        glDeleteBuffers(1, &vbo); glDeleteVertexArrays(1, &vao);
        glDeleteTextures(1, &tex); glDeleteProgram(prog);
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
    return 0;
}
