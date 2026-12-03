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
}  // namespace iosmaps
