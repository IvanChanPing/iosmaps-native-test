// Purpose: check build-once geometry, UInt16 domains and persisted triangle identity.
// Invocation: GitHub Actions with the existing STYL fixture. Contract: production builders,
// more than 65536 vertices, exact triangle preservation through disk reload and restyling.
// Verification: byte comparisons, index limits and truncated-file rejection below.
#include "mesh.hpp"
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <cstdio>
using namespace iosmaps::core;
namespace {
void require(bool ok, const char* text) { if (!ok) throw std::runtime_error(text); }
std::vector<MeshVertex> expand(const TileMesh& m) {
    std::vector<MeshVertex> out;
    for (const auto& c : m.chunks)
        for (std::size_t i = c.first; i < c.first + c.count; ++i) {
            require(m.indices[i] <= 65535, "wide index");
            require(c.vertexOffset + m.indices[i] < m.vertices.size(), "chunk index escaped vertex buffer");
            out.push_back(m.vertices[c.vertexOffset + m.indices[i]]);
        }
    require(out.size() == m.indices.size(), "chunk coverage");
    return out;
}
}
int main(int argc, char** argv) {
    try {
        require(argc == 3, "usage: mesh_check fixture.styl output.imc");
        std::ifstream in(argv[1], std::ios::binary);
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        auto sheet = style::Sheet::parse(bytes.data(), bytes.size());
        VectorTile tile;
        tile.lines.attrs = {{}, {{1, 2}}};
        for (unsigned i = 0; i < 40000; ++i) {
            tile.lines.xy.push_back(float(i) / 40000);
            tile.lines.xy.push_back(float(i & 1) * 0.001f);
        }
        tile.lines.shapes = {{0, 40000}};
        tile.lines.shapeAttrs = {1};
        auto mesh = buildRoadMesh(tile, sheet, 14);
        require(mesh.vertices.size() >= 80000 && mesh.chunks.size() > 1, "oversized road not partitioned");
        require(mesh.vertices.size() <= 80004, "excessive road vertex duplication");
        require(mesh.indices.size() == 39999 * 6, "two triangles per segment");
        const auto triangles = expand(mesh);
        const auto packed = mesh.vertices;
        const auto indices = mesh.indices;
        for (int zoom : {5, 14, 20, 14, 5}) {
            const auto styled = styleMesh(*mesh.style, zoom);
            require(!styled.batches.empty(), "fixture vanished on restyle");
        }
        require(indices == mesh.indices && packed.size() == mesh.vertices.size() &&
                std::memcmp(packed.data(), mesh.vertices.data(), packed.size() * sizeof(MeshVertex)) == 0, "restyle changed geometry");
        std::string error;
        if (!writeMesh(argv[2], mesh, error)) throw std::runtime_error(error);
        TileMesh loaded;
        if (!readMesh(argv[2], 1, sheet, loaded, error)) throw std::runtime_error(error);
        const auto restored = expand(loaded);
        require(triangles.size() == restored.size() &&
                std::memcmp(triangles.data(), restored.data(), restored.size() * sizeof(MeshVertex)) == 0, "disk changed triangles");
        require(loaded.gpuBytes() == loaded.vertices.size() * 8 + loaded.indices.size() * 2, "GPU payload is not UInt16");
        { std::ofstream bad(argv[2], std::ios::binary | std::ios::trunc); bad << "IMC2"; }
        require(!readMesh(argv[2], 1, sheet, loaded, error), "truncated cache accepted");
        std::remove(argv[2]);
        std::cout << "mesh: UInt16 partition, restyle identity, disk round trip and truncation passed\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
