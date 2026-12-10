#pragma once
// vmp4 — Apple VMP4 vector tile -> plain C++ geometry for iOS Maps Core (2026-12-10).
// Format facts (from the old app's GeoServices 24B156 ports, renderer-core/tile_wire.cpp + native_tile.cpp, both REA-verified):
//  - envelope "VMP4", u16 chapter count at byte 6, then 10-byte entries (u16 tag, u32 offset, u32 length), little-endian;
//    chapter payload byte 0 = 0 stored | 1 = u32 size + zlib.
//  - tag 31 = line features, tag 32 = polygon features; each starts with the ordinal of the tag-20 vertex chapter it uses.
//  - features carry running style attributes (start {5:1} lines / {5:2} polygons, max 32 keys, add/update then removals)
//    that later features inherit.
// What is NEW here vs the old app: no NXYP byte wire and no per-shape attribute copies — one attribute list per feature,
// shapes point at it. Slice 1 reads lines + polygons only (labels, points, surfaces, trees come later).
#include "native_tile.hpp"
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace iosmaps::core {
using AttrList = std::vector<std::pair<std::uint32_t, std::uint32_t>>;   // sorted by key, unique, <= 32 entries
const std::uint32_t* attrValue(const AttrList& attrs, std::uint32_t key);  // nullptr = absent

struct ShapeLayer {
    std::vector<float> xy;                        // x,y pairs in tile units (0..1, y up), curves already flattened
    std::vector<iosmaps::ShapeRange> shapes;      // point ranges into xy (start/count in points)
    std::vector<std::uint32_t> shapeAttrs;        // per shape: index into attrs; 0 = no feature (empty list)
    std::vector<AttrList> attrs;                  // attrs[0] is always the empty list
};
struct VectorTile {
    ShapeLayer lines;      // tag 31
    ShapeLayer polygons;   // tag 32 (each shape is one ring; holes are separate rings of the same feature)
};
// zoom = tile key z (Apple flattens curves finer above z14). Throws iosmaps::DecodeError on malformed input.
VectorTile decodeVectorTile(const std::uint8_t* data, std::size_t size, unsigned zoom);
}  // namespace iosmaps::core
