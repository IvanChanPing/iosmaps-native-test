#pragma once
// vmp4 — Apple VMP4 vector tile -> plain C++ geometry for iOS Maps Core (2026-12-10).
// Format facts (GeoServices 24B156, REA-verified in the old project; journal FACTS SPEC; vertex chapter in vertex_pool):
//  - envelope "VMP4", u16 chapter count at byte 6, then 10-byte entries (u16 tag, u32 offset, u32 length), little-endian;
//    chapter payload byte 0 = 0 stored | 1 = u32 size + zlib.
//  - tag 31 = line features, tag 32 = polygon features; each starts with the ordinal of the tag-20 vertex chapter it uses.
//  - features carry running style attributes (start {5:1} lines / {5:2} polygons, max 32 keys, add/update then removals)
//    that later features inherit.
// What is NEW here vs the old app: no NXYP byte wire and no per-shape attribute copies — one attribute list per feature,
// shapes point at it. Slice 1 reads lines + polygons only (labels, points, surfaces, trees come later).
#include "vertex_pool.hpp"
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace iosmaps::core {
using AttrList = std::vector<std::pair<std::uint32_t, std::uint32_t>>;   // sorted by key, unique, <= 32 entries
const std::uint32_t* attrValue(const AttrList& attrs, std::uint32_t key);  // nullptr = absent

struct ShapeLayer {
    std::vector<float> xy;                        // x,y pairs in tile units (0..1, y up), curves already flattened
    std::vector<ShapeRange> shapes;               // point ranges into xy (start/count in points)
    std::vector<std::uint32_t> shapeAttrs;        // per shape: index into attrs; 0 = no feature (empty list)
    std::vector<AttrList> attrs;                  // attrs[0] is always the empty list
};
struct VectorTile {
    ShapeLayer lines;      // tag 31
    ShapeLayer polygons;   // tag 32 (each shape is one ring; holes are separate rings of the same feature)
};
// zoom = tile key z (Apple flattens curves finer above z14). Throws DecodeError on malformed input.
VectorTile decodeVectorTile(const std::uint8_t* data, std::size_t size, unsigned zoom);
// Purpose: reuse validated VMP4 framing/decompression for the existing Apple-specific content decoders.
// Invocation: style-58 local worker and Actions host check. Contract: first matching chapter, empty if absent;
// malformed envelopes/compression throw DecodeError under the same 32 MiB chapter bound as base/roads.
std::vector<std::uint8_t> readTileChapter(const std::uint8_t* data, std::size_t size, unsigned tag);
}  // namespace iosmaps::core
