// tile_dump — CI host-check helper for iOS Maps Core (not part of the app; built only by .github/workflows/core-app.yml).
//   tile_dump tile <file.vmp4> <zoom>          decoded tile (vmp4.hpp API) as text, every float as its exact bit pattern,
//                                              so two builds of the decoder can be compared byte for byte
//   tile_dump request <manifest.pb> <z> <x> <y> the base tileset and the tile request the app builds (needs CORE_REQUEST)
// Exit 0 on success, 1 on a decode/parse error (message on stderr), 2 on bad usage.
#include "vmp4.hpp"
#ifdef CORE_REQUEST
#include "apple_tiles.hpp"
#endif
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
std::vector<std::uint8_t> readFile(const char* path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error(std::string("cannot open ") + path);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::uint32_t bitsOf(float f) { std::uint32_t u; std::memcpy(&u, &f, sizeof u); return u; }

void dumpLayer(const char* name, const iosmaps::core::ShapeLayer& layer) {
    std::printf("layer %s shapes=%zu points=%zu features=%zu\n", name, layer.shapes.size(), layer.xy.size() / 2,
                layer.attrs.size());
    for (std::size_t s = 0; s < layer.shapes.size(); ++s) {
        const auto& r = layer.shapes[s];
        std::printf("shape %zu start=%u count=%u feature=%u\n", s, static_cast<unsigned>(r.start),
                    static_cast<unsigned>(r.count), static_cast<unsigned>(layer.shapeAttrs[s]));
        for (std::uint32_t i = 0; i < r.count; ++i) {
            const std::size_t p = 2 * (std::size_t{r.start} + i);
            std::printf(" %08x,%08x", bitsOf(layer.xy[p]), bitsOf(layer.xy[p + 1]));
        }
        std::printf("\n");
    }
    for (std::size_t f = 0; f < layer.attrs.size(); ++f) {
        std::printf("feature %zu", f);
        for (const auto& kv : layer.attrs[f]) std::printf(" %u=%u", kv.first, kv.second);
        std::printf("\n");
    }
}
}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::strcmp(argv[1], "tile") == 0) {
            const auto bytes = readFile(argv[2]);
            const auto tile = iosmaps::core::decodeVectorTile(bytes.data(), bytes.size(), static_cast<unsigned>(std::stoul(argv[3])));
            dumpLayer("lines", tile.lines);
            dumpLayer("polygons", tile.polygons);
            return 0;
        }
#ifdef CORE_REQUEST
        // Purpose: inspect the production decoder's source labels without changing the historical geometry A/B format.
        // Invocation: core_host_check.py with the NEW binary only. Contract: UTF-8 bytes printed as hex, references and
        // language stay in source order; old decoder headers need not define these fields. Verification: Actions fixtures.
        if (argc == 4 && std::strcmp(argv[1], "labels") == 0) {
            const auto bytes = readFile(argv[2]);
            const auto tile = iosmaps::core::decodeVectorTile(bytes.data(), bytes.size(), static_cast<unsigned>(std::stoul(argv[3])));
            for (const auto& group : {std::make_pair("road", &tile.roadLabels), std::make_pair("place", &tile.placeLabels)})
                for (const auto& label : *group.second) {
                    std::printf("%s %u %u %u ", group.first, label.first, label.count, label.language);
                    for (const unsigned char c : label.text) std::printf("%02x", c);
                    std::printf("\n");
                }
            return 0;
        }
        if ((argc == 6 || argc == 7) && std::strcmp(argv[1], "request") == 0) {
            const auto bytes = readFile(argv[2]);
            const auto manifest = iosmaps::core::apple::readManifest(bytes.data(), bytes.size());
            // Purpose: compare the production source selection for all flat-map layers with the Python facts reader.
            // Invocation: Actions request fixture, optional final style ID; unsupported IDs fail explicitly.
            // Contract: same manifest owner/request signer, never a second request implementation.
            const int style = argc == 7 ? std::stoi(argv[6]) : 1;
            if (style != 1 && style != 13 && style != 20 && style != 58 && style != 73) throw std::runtime_error("unsupported request style");
            const auto& base = style == 1 ? manifest.base : style == 13 ? manifest.pois : style == 20 ? manifest.roads : style == 58 ? manifest.detail : manifest.buildings;
            std::printf("version %s\nzooms", base.version.c_str());
            for (int z = 0; z < 32; ++z) if (base.covers(z)) std::printf(" %d", z);
            std::printf("\n");
            const auto r = iosmaps::core::apple::tileRequest(base, std::stoi(argv[3]), std::stoi(argv[4]), std::stoi(argv[5]));
            std::printf("url %s\n", r.url.c_str());
            for (const auto& h : r.headers) std::printf("header %s: %s\n", h.first.c_str(), h.second.c_str());
            return 0;
        }
        // stylesheet <manifest.pb>: the stylesheet URL the app downloads (for scene_bench; kept out of "request", whose
        // output core_host_check.py compares line for line with its own).
        if (argc == 3 && std::strcmp(argv[1], "stylesheet") == 0) {
            const auto bytes = readFile(argv[2]);
            std::printf("%s\n", iosmaps::core::apple::readManifest(bytes.data(), bytes.size()).stylesheetUrl.c_str());
            return 0;
        }
#endif
        std::fprintf(stderr, "usage: tile_dump tile <file> <zoom> | request <manifest> <z> <x> <y> [style]\n");
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "tile_dump: %s\n", e.what());
        return 1;
    }
}
