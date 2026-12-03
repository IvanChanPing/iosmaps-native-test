// verify_bldg142 — host check of the C++ Apple-buildings decoder (Claude 2026-12-01).
// Usage: verify_bldg142 <style73 VMP4 tile> <out.txt>. Writes the topology stream (one u32 per line), then
// "rgb" + the colour bytes, then "mesh <vertex count>". compare_bldg142.py checks the stream against the Apple oracle.
#include "bldg142.hpp"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <zlib.h>
#include <cstring>
int main(int argc, char** argv) {
    if (argc < 3) return 2;
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<std::uint8_t> tile((std::istreambuf_iterator<char>(in)), {});
    // chapter 142 for the topology dump (building_mesh does the same internally)
    unsigned count = tile[6] | (tile[7] << 8); std::vector<std::uint8_t> raw;
    for (unsigned i = 0; i < count; ++i) {
        const std::uint8_t* e = &tile[8 + i * 10];
        unsigned tag = e[0] | (e[1] << 8); std::uint32_t off, size; std::memcpy(&off, e + 2, 4); std::memcpy(&size, e + 6, 4);
        if (tag != 142) continue;
        raw.resize(64u << 20); uLongf len = raw.size();
        if (uncompress(raw.data(), &len, &tile[off + 5], size - 5) != Z_OK) return 3;
        raw.resize(len);
    }
    auto t = iosmaps::building_topology(raw.data(), raw.size());
    std::vector<std::uint8_t> mesh; iosmaps::building_mesh(tile, {}, mesh);
    FILE* f = std::fopen(argv[2], "w");
    for (auto v : t.stream) std::fprintf(f, "%u\n", v);
    std::fprintf(f, "rgb\n");
    for (auto v : t.rgb) std::fprintf(f, "%u\n", v);
    std::fprintf(f, "mesh %zu\n", mesh.size() / 12);
    std::fclose(f);
    std::printf("stream %zu rgb %zu meshVerts %zu\n", t.stream.size(), t.rgb.size() / 3, mesh.size() / 12);
    return 0;
}
