#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <cmath>
#include <cstring>
#include <iostream>
// Old 3-step stencil draw (direct=false) vs single-pass stencil-once (direct=true) for translucent
// union-safe items: overlapping triangle fills and a self-overlapping stroke. Pixels must match exactly.
static void put(std::vector<float>& v, float x, float y, float ex, float ey, float d) { v.insert(v.end(), {x, y, ex, ey, d}); }
static std::vector<std::uint8_t> bytes(const std::vector<float>& v) { std::vector<std::uint8_t> b(v.size() * 4); std::memcpy(b.data(), v.data(), b.size()); return b; }
static std::vector<float> stroke(const std::vector<float>& c) {   // same packing as TilePath.prepare(asStroke=true)
    std::vector<float> v; int n = c.size() / 2;
    for (int i = 0; i < n; i++) {
        float x = c[2*i], y = c[2*i+1];
        put(v,x,y,-1,-1,1); put(v,x,y,1,-1,1); put(v,x,y,-1,1,1); put(v,x,y,-1,1,1); put(v,x,y,1,-1,1); put(v,x,y,1,1,1);
        if (i + 1 == n) continue;
        float bx = c[2*i+2], by = c[2*i+3]; double len = std::hypot(bx - x, by - y);
        float nx = len == 0 ? 0 : (float)((y - by) / len), ny = len == 0 ? 0 : (float)((bx - x) / len);
        put(v,x,y,nx,ny,0); put(v,x,y,-nx,-ny,0); put(v,bx,by,nx,ny,0); put(v,bx,by,nx,ny,0); put(v,x,y,-nx,-ny,0); put(v,bx,by,-nx,-ny,0);
    }
    return v;
}
int main() {
    using iosmaps::test::require;
    iosmaps::test::Context ctx(256, 256);
    iosmaps::TileGpuRenderer r;
    std::vector<float> fill;   // two overlapping triangles (ear-clipped output of two overlapping rings)
    put(fill,.1f,.1f,0,0,0); put(fill,.7f,.1f,0,0,0); put(fill,.4f,.7f,0,0,0);
    put(fill,.3f,.3f,0,0,0); put(fill,.9f,.3f,0,0,0); put(fill,.6f,.9f,0,0,0);
    auto fid = r.add(bytes(fill), false);
    auto sid = r.add(bytes(stroke({.1f,.5f, .9f,.5f, .5f,.1f, .5f,.9f, .2f,.2f})), true);   // crosses itself
    const float clip[] = {0, 0, 1, 1}, clip2[] = {.2f, .2f, .8f, .8f}, ns[] = {0, 0, 0, 0};
    auto render = [&](bool once, std::vector<std::uint8_t>& out) {
        r.begin(256, 256);
        for (int k = 0; k < 70; k++) {   // > 63 single-pass draws: exercises the ref wrap clear
            r.draw(fid, 0, 256, 256, (k & 1) ? clip2 : clip, 0, 0x80336699u, ns, once);
            r.draw(sid, 0, 256, 256, clip, 6.f / 256, 0x60cc3300u, ns, once);
            if (k == 30) r.draw(fid, 0, 256, 256, clip, 0, 0x40008800u, ns, false);   // old path mixed in
        }
        out.resize(256 * 256 * 4); glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, out.data());
        require(glGetError() == GL_NO_ERROR, "readback");
    };
    std::vector<std::uint8_t> a, b; render(false, a); render(true, b);
    std::size_t diff = 0, maxd = 0, changed = 0;
    for (std::size_t i = 0; i < a.size(); i++) { int d = std::abs(a[i] - b[i]); if (d) diff++; maxd = std::max<std::size_t>(maxd, d); }
    for (std::size_t i = 0; i < a.size(); i += 4) if (a[i] != 249 || a[i+1] != 245 || a[i+2] != 237) changed++;
    std::cout << "changedPixels=" << changed << " differingBytes=" << diff << " maxByteDiff=" << maxd
              << " onceDraws=" << r.onceDraws << " stencilDraws=" << r.stencilDraws << "\n";
    return diff == 0 && changed > 1000 ? 0 : 1;
}
