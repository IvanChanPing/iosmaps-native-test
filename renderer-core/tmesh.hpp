#pragma once
// tmesh.hpp — Apple GeoServices gcl::tmesh mesh decoder (DaVinci3D mesh list B), see tmesh.cpp header.
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace iosmaps {
struct TMesh {
    std::vector<std::array<std::int32_t, 3>> positions;  // quantized ints (+ blob offset); dequantize with the tile's Mercator info
    std::vector<std::array<std::int32_t, 3>> triangles;  // vertex indices into positions
    // Native logical submesh IDs, parallel to stably grouped triangles; empty if unpartitioned.
    std::vector<std::int32_t> triangle_groups;
    // Vertex attribute chunks after the positions chunk (magic 0xEEB6CC7F): geo_type 1 = UV (2 comps), 2 = normal (3).
    // Quantized ints per vertex (components back to back); dequantize with the DVas mesh header ranges.
    struct Attribute { int geo_type = 0, components = 0; std::vector<std::int32_t> values; };
    std::vector<Attribute> attributes;
};
// One mesh-list-B blob (magic 0xFAA28E71). Throws DecodeError on malformed / unsupported input.
TMesh decode_tmesh(const std::uint8_t* data, std::size_t size);

struct Polyline {  // mgcl::polyline (DaVinci3D lane markings), see tmesh.cpp
    std::vector<std::array<std::int32_t, 3>> points;  // quantized ints (+ blob offset), all strips back to back
    std::vector<int> strip_len;                         // points per strip
    std::vector<int> strips_per_mesh;                   // consecutive strips per polyline mesh
};
// One mgcl polyline blob (magic 0xEE79C389). Throws DecodeError on malformed / unsupported input.
Polyline decode_polyline(const std::uint8_t* data, std::size_t size);

// iOS DaVinci ground material raster (style-58 VMP4 chapter 155, Claude 2026-12-07), see tmesh.cpp.
// pixels: width*height stack indices, row 0 = NORTH edge (ground_base_vertex textureCoord = (x, 1 - y));
// stacks[i]: indices into material_ids for raster value i, in source order (iOS sorts them by DvMt zIndex later).
struct MaterialRaster {
    int width = 0, height = 0, kind = 0;
    std::vector<std::uint64_t> material_ids;            // external DvMt material keys (style-60 assets)
    std::vector<std::vector<std::uint16_t>> stacks;
    std::vector<std::uint8_t> pixels;
};
// Decoded chapter-155 bytes (compression byte already removed). Throws DecodeError on malformed / unsupported input.
MaterialRaster decode_material_raster(const std::uint8_t* data, std::size_t size);
}  // namespace iosmaps
