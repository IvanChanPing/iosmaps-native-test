#pragma once
// bldg142.hpp — Apple 3D buildings from a style-73 (BUILDINGS_V2) VMP4 tile, chapter 142 (Claude 2026-12-01).
// Port of the Python decoder in claude-review/bldg/port/ (checked equal to Apple's own GeoServices 24B156 code run
// under Unicorn on 4 z15 tiles: Manhattan, SF, London, Tokyo). See bldg142.cpp for the stage-by-stage contract.
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <map>

namespace iosmaps {
struct BuildingMaterialBinding {
    std::uint64_t id=0;
    std::map<std::uint32_t,std::uint32_t> attributes;
};

// Apple's BldgDecoderV1 topology u32 stream (lambda $_5 output) plus the per-building colour attribute spr14 (RGB,
// one per building, in stream order) and the chapter's Mercator dequantiser. Type 253 feature ids are NOT decoded
// (id words are 0); nothing here needs them to draw.
struct BuildingTopology {
    std::vector<std::uint32_t> stream;
    std::vector<std::uint8_t> rgb;          // 3 bytes per building (spr14), empty if absent; 0,0,1 = no colour (spr16 == 0)
    // Purpose: retain the native chapter-142 material identity independently of spr14.
    // Invocation: building_topology, after the G-PCC block. Contract: table order is
    // spr01 order; buildingMaterials has one resolved ID per decoded building.
    // Verification: original _readMaterials(true) and the two-entry Queensboro fixture.
    std::vector<std::uint64_t> materialIds, buildingMaterials;
    std::vector<BuildingMaterialBinding> materialBindings;
    std::uint16_t xyScaleBits = 0, zScaleBits = 0;
    std::int32_t xyOffset = 0, zOffset = 0;
    std::int16_t zMin = 0, zMax = 0;
    float zDiv = 0;                         // tile size in Mercator metres (equator), e.g. 1222.99 at z15
};

// Decompressed chapter-142 bytes -> topology. Throws DecodeError on malformed input.
BuildingTopology building_topology(const std::uint8_t* data, std::size_t size);

// Where a building tile sits inside the map tile it is drawn with: out = offset + in * scale (tile units, y up).
// Identity for the same tile; a z15 child of a z14 map tile uses scale 0.5, offset (col/2, (1-row)/2), row 0 = north.
struct MeshPlacement { double scale = 1, offsetX = 0, offsetY = 0; };

// Complete style-73 VMP4 response -> GPU-ready triangle list appended to out (TileGpuRenderer::addBuildings).
// Vertex = 12 bytes, little-endian: int16 x, int16 y (tile units * 16384, y up; buildings reach ~0.1 past the
// tile edge because Apple stores each border building whole in every tile it touches), uint16 height (decimetres
// above the part's lowest ring vertex), u8 face (0 roof, 1 wall), u8 0, u8 r, g, b (Apple spr14 colour times a
// fixed face shade - the shade is ours, not Apple's lighting), u8 0. A tile without chapter 142 appends nothing.
// Purpose: optionally retain section elevations beside the unchanged MAP mesh.
// Invocation: decodeBuildings requests both outputs in one decode. Contract: terrain
// vertices are 32 bytes: legacy12, float32 absolute Z and base in destination tile
// units, uint64 native material ID, snorm8 normal XYZ + pad. All sections retained,
// including upper tiers. Verification: datum and MAP byte probes.
void building_mesh(const std::vector<std::uint8_t>& tile, const MeshPlacement& placement, std::vector<std::uint8_t>& out,
                   std::vector<std::uint8_t>* terrain = nullptr);
// Purpose: preserve feature-conditioned bindings beside unchanged 32-byte geometry.
// Invocation: Android decodeBuildings. Contract: ID slot contains an index into the
// accompanying table, including attrs; legacy building_mesh keeps raw IDs for host
// callers. MAP bytes are identical. Verification: binding transport/cache host test.
void building_mesh_bound(const std::vector<std::uint8_t>& tile,const MeshPlacement& placement,
                         std::vector<std::uint8_t>& out,std::vector<std::uint8_t>* terrain,
                         std::vector<BuildingMaterialBinding>* bindings);

// Generic gcl::gpcc point cloud (Claude 2026-12-04, iOS trees). Same TLV stream as chapter 142 without the building
// prefix: GeoServices geo::codec::decodePointCloud 0x192f95ba8 hands the raw bytes to gcl::gpcc::Decoder::decode.
// Used by the style-58 ch100 renderable transforms (dv3d.cpp read_tree_instances). Points are decoded integers in
// octree order; attrs[i].values holds count*dims raw values (RawAttributeDecoder, MSB-first) in the same point order.
struct PointCloudAttr { std::uint32_t dims = 0, bits = 0, label = 0; std::vector<std::uint32_t> values; };
struct PointCloud { std::vector<std::array<std::int32_t, 3>> points; std::vector<PointCloudAttr> attrs; };
PointCloud decode_point_cloud(const std::uint8_t* data, std::size_t size);

}  // namespace iosmaps
