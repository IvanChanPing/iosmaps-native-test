// Purpose: check build-once geometry, UInt16 domains and persisted triangle identity.
// Invocation: GitHub Actions with the existing STYL fixture. Contract: production builders,
// more than 65536 vertices, exact triangle preservation through disk reload and restyling.
// Verification: byte comparisons, index limits and truncated-file rejection below.
#include "mesh.hpp"
#include <algorithm>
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
        // Keep the parsed sheet shared by the built and reloaded meshes, as the production loader does.
        std::shared_ptr<const style::Sheet> sheet = style::Sheet::parse(bytes.data(), bytes.size());
        VectorTile tile;
        tile.lines.attrs = {{}, {{1, 2}}};
        for (unsigned i = 0; i < 40000; ++i) {
            tile.lines.xy.push_back(float(i) / 40000);
            tile.lines.xy.push_back(float(i & 1) * 0.001f);
        }
        tile.lines.shapes = {{0, 40000}};
        tile.lines.shapeAttrs = {1};
        // Purpose: require immutable multilingual source labels to survive chunking, restyle and disk reload.
        // Invocation: this production mesh fixture on Actions. Contract: 4-byte XY paths, shared attrs, exact UTF-8/locale;
        // point category zero stays distinct from a road. Verification: equality and truncated-extension rejection below.
        tile.roadLabels = {{0, 1, 0, "Canal Street"}, {0, 1, 7, "Rue du Canal"}};
        tile.points.xy = {-0.5f, 0.25f};
        tile.points.shapes = {{0, 1}};
        tile.points.shapeAttrs = {1};
        tile.points.attrs = {{}, {{5, 3}, {6, 0}, {10, 4}, {85, 8}}};
        tile.placeLabels = {{0, 1, 7, "Montréal"}};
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
        require(loaded.style->labels.size() == 2 && loaded.style->labels[1].text == "Rue du Canal" &&
                loaded.style->labels[1].language == 7 && loaded.style->labels[0].path.count == 40000 &&
                loaded.style->labels[0].path.start == loaded.style->labels[1].path.start &&
                loaded.style->labelPoints.size() == 40000,
                "road label disk metadata changed");
        require(std::memcmp(loaded.style->labelPoints.data(), mesh.style->labelPoints.data(),
                            40000 * sizeof(LabelPoint)) == 0, "disk changed compact label path");
        // Purpose: cover the formerly omitted style-1 lines through the same packed/disk owners as polygons.
        // Invocation: this Actions fixture; contract: an out-of-tile line extends the shared quantization box, both
        // geometry kinds survive chunking/restyling/reload, and casing/fill remain separate draw passes.
        VectorTile base = tile;
        base.lines.xy[0] = -0.25f;
        base.polygons.xy = {0, 0, 1, 0, 0, 1};
        base.polygons.shapes = {{0, 3}};
        base.polygons.shapeAttrs = {1};
        base.polygons.attrs = {{}, {{1, 2}}};
        const auto mixed = buildAreaMesh(base, sheet, 14);
        require(mixed.rings == 1 && mixed.segments == 39999 && mixed.baseLineFeatures == 1, "base line content missing");
        require(mixed.quant[2] - mixed.quant[0] <= -0.25f, "base line escaped shared quantization");
        require(mixed.indices.size() == mesh.indices.size() + 9, "mixed area/line triangle count");
        const auto mixedTriangles = expand(mixed);
        for (int zoom : {5, 14, 20, 14, 5}) {
            const auto styled = styleMesh(*mixed.style, zoom);
            for (unsigned pass : {0u, 1u, 2u})
                require(std::any_of(styled.batches.begin(), styled.batches.end(),
                                   [pass](const auto& b) { return b.pass == pass; }), "mixed base pass missing");
        }
        if (!writeMesh(argv[2], mixed, error) || !readMesh(argv[2], 0, sheet, loaded, error)) throw std::runtime_error(error);
        const auto mixedRestored = expand(loaded);
        require(mixedTriangles.size() == mixedRestored.size() &&
                std::memcmp(mixedTriangles.data(), mixedRestored.data(), mixedRestored.size() * sizeof(MeshVertex)) == 0,
                "mixed base disk changed triangles");
        require(loaded.style->features.size() == 2 && loaded.style->features[0].rings == 1 &&
                loaded.style->features[1].rings == 0, "mixed base disk lost geometry kind");
        require(loaded.style->labels.size() == 3, "base lost source labels");
        // Chain preparation may reorder roads; point identity, never vector position, owns this assertion.
        const auto point = std::find_if(loaded.style->labels.begin(), loaded.style->labels.end(), [](const auto& l) { return l.point; });
        require(point != loaded.style->labels.end(), "base lost source point label");
        const auto& place = *point;
        require(place.point == 1 && place.type == 0 && place.text == "Montréal" && place.language == 7 &&
                place.rank == 4 && place.minZoom == 8 && place.path.count == 1 &&
                loaded.style->labelPoints.size() == 40001, "place source metadata changed");
        const float px = loaded.style->labelPoints[place.path.start].x / 32767.f * loaded.quant[0] + loaded.quant[2];
        require(px > -0.5001f && px < -0.4999f, "source point clipped by quantization");
        { // A partial extension must never publish an otherwise valid geometry-only cache entry.
            std::ifstream saved(argv[2], std::ios::binary);
            std::vector<char> truncated{std::istreambuf_iterator<char>(saved), std::istreambuf_iterator<char>()};
            saved.close(); truncated.pop_back();
            std::ofstream partial(argv[2], std::ios::binary | std::ios::trunc);
            partial.write(truncated.data(), truncated.size());
        }
        require(!readMesh(argv[2], 0, sheet, loaded, error), "truncated label extension accepted");
        { std::ofstream bad(argv[2], std::ios::binary | std::ios::trunc); bad << "IMC2"; }
        require(!readMesh(argv[2], 1, sheet, loaded, error), "truncated cache accepted");
        std::remove(argv[2]);
        std::cout << "mesh: UInt16 partition, restyle identity, source labels, disk round trip and truncation passed\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
