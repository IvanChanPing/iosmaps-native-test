// verify_bldg_render — host GLES render of Apple 3D buildings through the real TileGpuRenderer (Claude 2026-12-01).
// Usage: verify_bldg_render OUT.ppm LAT child00 child10 child01 child11  (four z15 style-73 tiles of one z14 tile,
// named by column/row inside the parent; row 0 = north). Draws them as ONE z14 map tile exactly like the app does
// (building_mesh with MeshPlacement scale 0.5), zoomed 2x on the tile centre, BUILDING_FOV_DEG 30.
#include "bldg142.hpp"
#include "tile_gpu_renderer.hpp"
#include "host_egl_context.hpp"
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
int main(int argc, char** argv) {
    if (argc != 7) return 2;
    using iosmaps::test::require;
    try {
        const int S = 1024;
        std::vector<std::uint8_t> mesh;
        for (int i = 0; i < 4; ++i) {
            std::ifstream in(argv[3 + i], std::ios::binary);
            std::vector<std::uint8_t> tile((std::istreambuf_iterator<char>(in)), {});
            require(!tile.empty(), "missing child tile");
            const int col = i & 1, row = i >> 1;
            iosmaps::building_mesh(tile, {0.5, col * 0.5, (1 - row) * 0.5}, mesh);
        }
        iosmaps::test::Context context(S, S);
        GLint depth = 0; glGetIntegerv(GL_DEPTH_BITS, &depth);
        iosmaps::TileGpuRenderer renderer;
        auto id = renderer.addBuildings(mesh);
        const double lat = std::atof(argv[2]) * M_PI / 180;
        const float unit = 2.0f * S;                                  // z14 tile = 2048 px: zoomed 2x
        const double metres = 40075016.686 / 16384 * std::cos(lat);  // ground metres across a z14 tile
        const double distance = (S / 2.0) / std::tan(30.0 * M_PI / 360);
        const float lift = static_cast<float>(unit / metres / distance);
        renderer.begin(S, S);
        renderer.drawBuildings(id, -S / 2.f, S + S / 2.f, unit, lift);
        renderer.endBuildings();
        std::vector<std::uint8_t> px(S * S * 4);
        glReadPixels(0, 0, S, S, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        require(glGetError() == GL_NO_ERROR, "readback failed");
        std::size_t covered = 0;
        for (std::size_t i = 0; i < px.size(); i += 4) if (px[i] != 249 || px[i + 1] != 245 || px[i + 2] != 237) covered++;
        std::ofstream out(argv[1], std::ios::binary);
        out << "P6\n" << S << ' ' << S << "\n255\n";
        for (int y = S - 1; y >= 0; --y) for (int x = 0; x < S; ++x) out.write(reinterpret_cast<const char*>(&px[(y * S + x) * 4]), 3);
        std::cout << "PASS verts=" << mesh.size() / 12 << " MB=" << mesh.size() / 1048576.0 << " depthBits=" << depth
                  << " covered=" << covered << " draws=" << renderer.buildingDraws << " lift=" << lift
                  << " renderer=" << glGetString(GL_RENDERER) << '\n';
        renderer.remove(id); renderer.release(true);
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
