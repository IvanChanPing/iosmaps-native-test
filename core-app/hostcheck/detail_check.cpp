// Purpose: validate flat detail retention through the actual Apple decoder, compact builder, styling and disk owner.
// Invocation: Actions detail_check fixture.styl live.styl z14.vmp4 z17.vmp4 output.imc;
// host-only --road-cover live.styl screenshot.vmp4 also exercises the captured road/land-cover regression.
// Contract: preserve source triangles/mappings; lane geometry and disk bytes never depend on display zoom.
// Verification: synthetic material/unit assertions and real style-58 content/packing checks below; pixels via tour.
#include "mesh.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
using namespace iosmaps::core;
namespace {
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
std::vector<std::uint8_t> bytes(const char* path) {
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "fixture not readable");
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
std::shared_ptr<const style::Sheet> sheet(const char* path) {
    const auto data = bytes(path);
    return style::Sheet::parse(data.data(), data.size());
}
std::vector<MeshVertex> expand(const TileMesh& m) {
    std::vector<MeshVertex> out;
    for (const auto& c : m.chunks) for (std::size_t i = c.first; i < c.first + c.count; ++i) {
        require(m.indices[i] <= 65535 && c.vertexOffset + m.indices[i] < m.vertices.size(), "invalid UInt16 domain");
        out.push_back(m.vertices[c.vertexOffset + m.indices[i]]);
    }
    require(out.size() == m.indices.size(), "incomplete index domains");
    return out;
}
void roundtrip(const TileMesh& mesh, const char* path) {
    const auto original = expand(mesh);
    const auto packed = mesh.vertices;
    const auto indices = mesh.indices;
    std::string error;
    if (!writeMesh(path, mesh, error)) throw std::runtime_error(error);
    TileMesh restored;
    if (!readMesh(path, 2, mesh.style->sheet, restored, error)) throw std::runtime_error(error);
    const auto reloaded = expand(restored);
    require(original.size() == reloaded.size() &&
            std::memcmp(original.data(), reloaded.data(), original.size() * sizeof(MeshVertex)) == 0, "disk changed triangles");
    require(mesh.style->stripes == restored.style->stripes && mesh.style->tileMetres == restored.style->tileMetres,
            "disk lost detail mapping or metre scale");
    for (int z : {12, 14, 18, 20, 14}) {
        const auto a = styleMesh(*mesh.style, z), b = styleMesh(*restored.style, z);
        require(a.batches.size() == b.batches.size(), "disk changed material count");
        for (std::size_t i = 0; i < a.batches.size(); ++i) {
            const auto& x = a.batches[i]; const auto& y = b.batches[i];
            require(x.kind == y.kind && x.first == y.first && x.count == y.count && x.argb == y.argb &&
                    x.halfWidthPt == y.halfWidthPt && x.order == y.order && x.pass == y.pass &&
                    x.stripe == y.stripe && x.widthInTileUnits == y.widthInTileUnits, "disk changed style output");
        }
    }
    require(indices == mesh.indices && packed.size() == mesh.vertices.size() &&
            std::memcmp(packed.data(), mesh.vertices.data(), packed.size() * sizeof(MeshVertex)) == 0, "zoom rebuilt geometry");
    require(mesh.gpuBytes() == mesh.vertices.size() * 8 + mesh.indices.size() * 2, "expanded detail GPU format");
}
}
int main(int argc, char** argv) {
    try {
        // Purpose: prevent land-cover PID104 values from sorting above road beds in the shared street pass.
        // Invocation: --road-cover with retained17/38676/49274; production decoder, builder and restyler.
        // Contract: grass remains present in its separate pre-road pass; source geometry/colours stay intact.
        // Verification: baseline fails this real-tile case; all four restyle zooms must preserve separation.
        if (argc == 4 && std::string(argv[1]) == "--road-cover") {
            const auto raw = bytes(argv[3]);
            const auto chapter = readTileChapter(raw.data(), raw.size(), 100);
            const auto decoded = iosmaps::read_surface_meshes(chapter.data(), chapter.size());
            require(decoded.size() == 26, "screenshot fixture identity/count changed");
            const auto mesh = buildDetailMesh(decoded, sheet(argv[2]), 17, 231);
            for (int zoom : {16, 17, 18, 19}) {
                const auto styled = styleMesh(*mesh.style, zoom);
                std::size_t land = 0, road = 0;
                for (const auto& feature : mesh.style->features) {
                    if (!feature.rings) continue;
                    const auto material = attrValue(mesh.style->attrs[feature.attrs], 100);
                    if (!material || (*material != 0 && *material != 10)) continue;
                    const auto found = std::find_if(styled.batches.begin(), styled.batches.end(), [&](const auto& b) {
                        return b.first == feature.firstIndex && b.count == feature.indexCount && (b.argb >> 24);
                    });
                    require(found != styled.batches.end(), "road/land-cover geometry was dropped");
                    if (*material == 10) { ++land; require(found->pass == 6, "land cover still paints in the road pass"); }
                    else { ++road; require(found->pass == 3, "road bed left its street pass"); }
                }
                require(land == 6 && road == 2, "screenshot road/land-cover coverage changed");
            }
            std::cout << "road-cover: six land-cover surfaces precede two road beds at zoom16..19\n";
            return 0;
        }
        require(argc == 6, "usage: detail_check fixture live z14 z17 output");
        std::vector<iosmaps::SurfaceMesh> input(4);
        for (unsigned i = 0; i < 3; ++i) {
            input[i].attributes = {{100, i == 0 ? 3u : i == 1 ? 4u : 11u}, {5, 19}, {1, 2}};
            input[i].triangles = {0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1};
        }
        input[2].has_mapping = true;
        input[2].mapping = {0.25f, 0.125f, 0.25f, 0};
        input[3].attributes = {{101, 1}, {5, 19}, {1, 2}};
        input[3].lines = {{0, 0, 0.5f, 0.25f, 1, 1}};
        const auto synthetic = buildDetailMesh(input, sheet(argv[1]), 14, 1000);
        require(synthetic.vertices.size() == 10, "triangle vertices not shared / lane point duplication");
        require(synthetic.indices.size() == 30 && synthetic.segments == 2, "detail topology changed");
        const auto styled = styleMesh(*synthetic.style, 14);
        for (unsigned pass : {0u, 3u, 4u, 5u})
            require(std::any_of(styled.batches.begin(), styled.batches.end(),
                               [pass](const auto& b) { return b.pass == pass; }), "detail pass missing");
        for (const auto& b : styled.batches) {
            if (b.pass == 4) require(b.widthInTileUnits && std::abs(b.halfWidthPt - 0.002f) < 1e-7f &&
                                     b.argb == 0xfffffb00u, "lane metre width/palette changed");
            if (b.pass == 5) require(b.stripe == std::array<float, 4>{4, 0, -1, 1}, "crosswalk mapping changed");
        }
        roundtrip(synthetic, argv[5]);
        auto live = sheet(argv[2]);
        std::size_t lanes = 0, crosswalks = 0;
        for (int i = 3; i <= 4; ++i) {
            const auto raw = bytes(argv[i]);
            const auto chapter = readTileChapter(raw.data(), raw.size(), 100);
            require(!chapter.empty(), "real detail chapter absent");
            const auto decoded = iosmaps::read_surface_meshes(chapter.data(), chapter.size());
            const auto mesh = buildDetailMesh(decoded, live, i == 3 ? 14 : 17, i == 3 ? 1850 : 231);
            require(!mesh.vertices.empty() && !mesh.style->features.empty(), "real detail decoded empty");
            const auto flat = expand(mesh);
            for (const auto& f : mesh.style->features) {
                if (!f.rings) { ++lanes; continue; }
                require(f.source < decoded.size(), "source material identity lost");
                const auto& src = decoded[f.source];
                require(f.indexCount * 2 == src.triangles.size(), "source triangle count changed");
                for (std::size_t p = 0; p < f.indexCount; ++p) {
                    const auto& v = flat[f.firstIndex + p];
                    require(std::abs(v.x / 32767.f * mesh.quant[0] + mesh.quant[2] - src.triangles[p * 2]) <= mesh.quant[0] / 32767.f + 1e-6f &&
                            std::abs(v.y / 32767.f * mesh.quant[1] + mesh.quant[3] - src.triangles[p * 2 + 1]) <= mesh.quant[1] / 32767.f + 1e-6f,
                            "source position exceeds quantization error");
                }
                const auto material = attrValue(mesh.style->attrs[f.attrs], 100);
                if (material && *material == 11) ++crosswalks;
            }
            roundtrip(mesh, argv[5]);
            std::cout << "detail file=" << argv[i] << " records=" << decoded.size() << " features=" << mesh.style->features.size()
                      << " vertices=" << mesh.vertices.size() << " indices=" << mesh.indices.size() << " gpu_bytes=" << mesh.gpuBytes()
                      << " unmatched=" << mesh.unmatched << '\n';
        }
        require(lanes > 0 && crosswalks > 0, "real fixtures did not exercise lanes and crosswalks");
        const auto serialized = bytes(argv[5]);
        { std::ofstream truncated(argv[5], std::ios::binary | std::ios::trunc);
          truncated.write(reinterpret_cast<const char*>(serialized.data()), serialized.size() - 1); }
        TileMesh bad; std::string error;
        require(!readMesh(argv[5], 2, live, bad, error), "truncated mapping accepted");
        std::remove(argv[5]);
        std::cout << "detail: source triangles, compact indexing, lane units, stripe mapping, restyles and disk retention passed\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
