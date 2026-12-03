#pragma once
// dv3d.hpp — PINE detailed street surface meshes from VMP4 tag 100 (see dv3d.cpp header for the full contract).
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace iosmaps {
struct SurfaceMesh {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> attributes;  // material style attributes (e.g. 5:19, 100:11)
    std::vector<float> triangles;                                     // x,y triplets in tile units, y up
    std::array<float, 4> mapping{};                                   // directional texture mapping (originX, originY, dirX, dirY)
    bool has_mapping = false;
    std::vector<std::vector<float>> lines;                            // mgcl polyline strips: x,y pairs in tile units, y up
};
// Decoded tag-100 chapter bytes (compression byte already removed). Throws DecodeError on malformed input.
std::vector<SurfaceMesh> read_surface_meshes(const std::uint8_t* data, std::size_t size);
}  // namespace iosmaps
