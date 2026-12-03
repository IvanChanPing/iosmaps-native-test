// verify_pitch — regression + tilt check for the map camera pitch (Claude 2026-12-01).
//
// WHAT: renders one real iOS style-73 building tile (midtown.bin -> building_mesh) plus a 2D fill and a 2D stroke
//   through the real TileGpuRenderer, full-screen, and writes a PPM.
// WHY: the map camera is getting a real pitch (user: "allow it to be tilted but do not always have tilt"). Pitch 0
//   must stay pixel-identical to the renderer before the change, and pitch > 0 must visibly tilt tiles and buildings
//   together. Build once WITHOUT -DHAVE_PITCH against the old renderer to get the baseline image, then rebuild with
//   -DHAVE_PITCH after the change: argv[3] = 0 must match the baseline; argv[3] = 45 shows the tilt.
// RUN: verify_pitch OUT.ppm midtown.bin [pitchDeg]
// STATUS: host-only check (llvmpipe); the Android app path is separate.
#include "bldg142.hpp"
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <algorithm>

namespace {
std::vector<std::uint8_t> legacy(const std::vector<float>& xy, float ox = 0, float oy = 0) {
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i + 1 < xy.size(); i += 2) {
        float v[5] = {xy[i], xy[i + 1], ox, oy, 0};
        const auto* b = reinterpret_cast<const std::uint8_t*>(v);
        out.insert(out.end(), b, b + sizeof(v));
    }
    return out;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 3 || argc > 5) { std::cerr << "usage: verify_pitch OUT.ppm midtown.bin [pitchDeg] [flyoverSceneDir]\n"; return 2; }
    using iosmaps::test::require;
    try {
        const int S = 1024;
        std::ifstream in(argv[2], std::ios::binary);
        std::vector<std::uint8_t> tile((std::istreambuf_iterator<char>(in)), {});
        require(!tile.empty(), "missing building tile");
        std::vector<std::uint8_t> mesh;
        iosmaps::building_mesh(tile, {1, 0, 0}, mesh);
        iosmaps::test::Context context(S, S);
        iosmaps::TileGpuRenderer renderer;
        // 2D fill: the tile's lower-left quarter; 2D stroke: a diagonal band across the tile (tile units, y up).
        auto fill = renderer.add(legacy({0.05f, 0.05f, 0.5f, 0.05f, 0.05f, 0.5f, 0.5f, 0.05f, 0.5f, 0.5f, 0.05f, 0.5f}), false);
        auto band = renderer.add(legacy({0.0f, 0.1f, 0.9f, 1.0f, 0.0f, 0.2f, 0.9f, 1.0f, 1.0f, 1.0f, 0.0f, 0.2f}), false);
        auto buildings = renderer.addBuildings(mesh);
#ifdef HAVE_PITCH
        const float pitchDeg = argc >= 4 ? static_cast<float>(std::atof(argv[3])) : 0.f;
        renderer.setPitch(pitchDeg * 3.14159265f / 180.f);
#endif
        renderer.begin(S, S);
        const float clip[] = {0, 0, 1, 1}, stripe[] = {0, 0, 0, 0};
        renderer.draw(fill, 0, S, S, clip, 0, 0xffa2daf2, stripe, true);
        renderer.draw(band, 0, S, S, clip, 0, 0xfffcd34d, stripe, false);
        const double lat = 40.75 * M_PI / 180;
        const double metres = 40075016.686 / 32768 * std::cos(lat);      // ground metres across a z15 tile
        const double distance = (S / 2.0) / std::tan(30.0 * M_PI / 360);  // BUILDING_FOV_DEG = 30
#ifdef HAVE_FLYOVER
        // argv[4] = flyover-scene dir (scene.txt + mesh/splats/atlas files): draw the iOS Flyover through the SAME
        // renderer + camera instead of the vector buildings, scene centred on screen, ~80% of the image wide.
        if (argc >= 5) {
            const std::string dir = argv[4];
            auto slurp = [](const std::string& p) {
                std::ifstream f(p, std::ios::binary);
                return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)), {});
            };
            std::ifstream sceneTxt(dir + "/scene.txt");
            std::vector<iosmaps::FlyoverAtlas> atlases;
            double minE = 0, minU = 0, minS = 0, maxE = 0, maxU = 0, maxS = 0;
            for (std::string line; std::getline(sceneTxt, line);) {
                std::istringstream in(line); std::string kind; in >> kind;
                if (kind == "bounds") in >> minE >> minU >> minS >> maxE >> maxU >> maxS;
                else if (kind == "atlas") {
                    iosmaps::FlyoverAtlas a; std::string name; in >> name >> a.width >> a.height >> a.start >> a.count;
                    a.rgba = slurp(dir + "/" + name); atlases.push_back(std::move(a));
                }
            }
            const auto mesh = slurp(dir + "/mesh.bin"), splats = slurp(dir + "/splats.bin");
            renderer.loadFlyover(mesh, splats, std::move(atlases));
            const float ppm = static_cast<float>(0.8 * S / std::max(maxE - minE, maxS - minS));
            const float tx = static_cast<float>(-ppm * (minE + maxE) / 2), ty = static_cast<float>(ppm * (minS + maxS) / 2);
            renderer.drawFlyover(tx, ty, ppm, static_cast<float>(minU));
            std::cout << "flyover meshVerts=" << mesh.size() / 20 << " splatVerts=" << splats.size() / 28 << " ppm=" << ppm << '\n';
        } else
#endif
        {
            renderer.drawBuildings(buildings, 0, S, S, static_cast<float>(S / metres / distance));
            renderer.endBuildings();
        }
        std::vector<std::uint8_t> px(static_cast<std::size_t>(S) * S * 4);
        glReadPixels(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        require(glGetError() == GL_NO_ERROR, "readback failed");
        std::ofstream out(argv[1], std::ios::binary);
        out << "P6\n" << S << ' ' << S << "\n255\n";
        for (int y = S - 1; y >= 0; --y)
            for (int x = 0; x < S; ++x) out.write(reinterpret_cast<const char*>(&px[(static_cast<std::size_t>(y) * S + x) * 4]), 3);
        std::cout << "PASS bldgVerts=" << mesh.size() / 12 << " buildingDraws=" << renderer.buildingDraws
                  << " direct=" << renderer.directDraws << " stencil=" << renderer.stencilDraws << '\n';
        renderer.release(true);
    } catch (const std::exception& e) { std::cerr << "FAIL " << e.what() << '\n'; return 1; }
    return 0;
}
