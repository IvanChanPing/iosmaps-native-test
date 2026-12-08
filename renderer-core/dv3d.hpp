#pragma once
// dv3d.hpp — PINE detailed street surface meshes from VMP4 tag 100 (see dv3d.cpp header for the full contract).
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace iosmaps {
struct SurfaceMesh {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> attributes;  // material style attributes (e.g. 5:19, 100:11)
    std::vector<float> triangles;                                     // x,y triplets in tile units, y up
    std::array<float, 4> mapping{};                                   // directional texture mapping (originX, originY, dirX, dirY)
    bool has_mapping = false;
    std::vector<std::vector<float>> lines;                            // mgcl polyline strips: x,y pairs in tile units, y up
    std::uint64_t material_id = 0;                                    // bound DvMt material (lane_marking textures for lanes)
    // Purpose: preserve source elevation without changing MAP's XY representation.
    // Invocation: read_surface_meshes; Contract: one local-tile Z per XY vertex,
    // including each polyline strip; metres = local Z * z_div (this tile's header).
    // Verification: verify_surface_z host probe on retained style-58 chapters.
    std::vector<float> triangle_z;
    std::vector<std::vector<float>> line_z;
    float z_div = 1;
};
// iOS 3D trees / instanced library models (Claude 2026-12-04). One instance of a DVas model placed by the ch100 tail:
// GeoServices _readDaVinci3DData -> readRenderableTransforms 0x192f95a14 (u32 n, f32 scaleMin, f32 scaleMax, u16 rotBits,
// u16 scaleBits, varuint len, gcl::gpcc point cloud) -> dequantizePointCloud 0x192f94ed8 (attr0 = 3 Euler angles
// q/(2^rotBits-1)*2pi-pi, attr1 = scale smin+q*(smax-smin)/(2^scaleBits-1), attr2 = renderable index) -> used by
// _decodeDaVinciRenderables 0x190615ebc for renderables without inline transforms. Evidence: claude-review/rea-trees.
// x, y: tile units 0..1, y up. yaw: rotation about the vertical axis in radians (attr0[0]; attr0[1..2] are ~0 for every
// tree seen, so only yaw is applied - not Apple's full quaternion). sx, sy, sz: model scale in tile units (a DVas model is
// ~1 unit tall, so height in metres = sz * tile size in metres). assetKey / materialMapKey: u64 DVas model id and the
// u64 material-map id the model's materials are chosen by.
// Purpose: preserve source placement Z for terrain-mode trees and landmarks.
// Invocation: ch100/ch147 decode. Contract: z is absolute tile-local height;
// legacy six-float transport is unchanged, with Z appended separately in NXYP/11.
// Verification: real capture decoder and wire host checks.
struct TreeInstance { std::uint64_t assetKey = 0, materialMapKey = 0; float x = 0, y = 0, yaw = 0, sx = 0, sy = 0, sz = 0, z = 0; };
struct TreeResult { std::vector<TreeInstance> instances; std::string error; std::uint32_t points = 0, renderables = 0; };
// Purpose: preserve native paint pose, material and referenced road triangles.
// Invocation: chapter100 decoder -> NXYP/14 -> tile worker. Contract: pose is XYZ,
// quaternion XYZW, width/height in tile units; vertices are XYZUV. Keep all seed
// references even for coincident poses. Verification: real z17 host paint probe.
struct SurfaceDecal {
    std::uint64_t material_id = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> attributes;
    std::array<float, 9> pose{};
    std::uint16_t material_index = 0, mesh = 0, triangle = 0;
    std::vector<float> vertices;
};
// Decoded tag-100 chapter bytes (compression byte already removed). Throws DecodeError on malformed input.
// trees (optional): filled with the ch100 instanced library models; a decode failure sets trees->error and keeps the
// surface meshes.
std::vector<SurfaceMesh> read_surface_meshes(const std::uint8_t* data, std::size_t size, TreeResult* trees = nullptr,
                                         std::vector<SurfaceDecal>* decals = nullptr);
}  // namespace iosmaps
