#include "tile_wire.hpp"
#include "dv3d.hpp"
#include "native_tile.hpp"
#include "tmesh.hpp"
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <algorithm>
#include <functional>
#include <limits>
#include <unordered_map>
#include <zlib.h>

namespace iosmaps {
namespace {
// Purpose: strict byte-order reads/writes at the wire boundary.
// Invocation: tile_geometry only; bounds checked before every source read.
// Contract: little-endian Apple envelope, big-endian NXYP output.
// Verification: source fixture counts and output round-trip checks.
std::uint32_t le(const std::vector<std::uint8_t>& b, std::size_t p, unsigned n) {
    if (p > b.size() || n > b.size() - p) throw DecodeError("truncated tile header");
    std::uint32_t v = 0;
    for (unsigned i = 0; i < n; ++i) v |= std::uint32_t{b[p + i]} << (8 * i);
    return v;
}
void be(std::vector<std::uint8_t>& b, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) b.push_back(static_cast<std::uint8_t>(v >> shift));
}
struct Chapter { unsigned tag; std::vector<std::uint8_t> bytes; };
// Purpose: share one cumulative attribute map per feature rather than copying it for every polygon shape.
// Invocation: polygon_shape_attributes produces indices; tile_geometry writes the same per-shape NXYP/6 bytes.
// Contract: zero denotes the empty map for shapes without a tag-32 feature; indices remain stable on vector growth.
// Verification: byte-for-byte real-tile output and independent full-attribute comparison.
struct PolygonAttrs {
    std::vector<std::map<std::uint32_t, std::uint32_t>> features;
    std::vector<std::uint32_t> shapeFeature;
    const std::map<std::uint32_t, std::uint32_t>& at(std::size_t shape) const {
        return features[shapeFeature[shape]];
    }
};

// Purpose: per-shape style attributes for the polygon pool (Claude 2026-11-30, plan B1/B3 in
// docs/IOSMAPS_RENDERER_IOS_LOOK_PLAN_CLAUDE.md).
// Invocation: tile_geometry with the tag-32 chapter bytes and its pool's shape count.
// Contract: port of Codex's verified probe f42f83 / contract R05 - header (vertex chapter, initial
// shape, label capacity, feature count); per feature: labels, flags (0x80 shape count, 0x40 8 bytes,
// 0x20 varuint, 0x10 4 bytes, 0x08 add/update pairs then removals); running attributes start {5:2},
// capped at 32, inherited by following features. Returns the complete cumulative
// attribute map per pool shape for conditional native colors. Ghost/flag/offset
// tails are not needed for styling and are not read.
// Verification: python port consumed 4541/4541 bytes of real z12/1205/1539, 68 features, 845/845
// shapes; attr3=18 drawn = Hudson/Hackensack/Passaic water.
PolygonAttrs polygon_shape_attributes(const std::vector<std::uint8_t>& bytes, std::size_t shapes) {
    PolygonAttrs result;
    result.features.emplace_back();
    result.shapeFeature.assign(shapes, 0);
    ChapterReader r(bytes.data(), bytes.size());
    r.varuint32();
    std::uint32_t start = r.varuint32();
    r.varuint32();
    const auto count = r.varuint32();
    std::map<std::uint32_t, std::uint32_t> style{{5, 2}};
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto labels = r.varuint32();
        for (std::uint32_t l = 0; l < labels; ++l) { r.varuint32(); r.varuint32(); }
        const auto flags = r.bits(8);
        const std::uint32_t n = (flags & 0x80) ? r.varuint32() : 1;
        if (flags & 0x40) { r.bits(32); r.bits(32); }
        if (flags & 0x20) r.varuint32();
        if (flags & 0x10) r.bits(32);
        if (flags & 0x08) {
            const auto adds = r.varuint32();
            for (std::uint32_t k = 0; k < adds; ++k) {
                const auto key = r.varuint32();
                const auto value = r.varuint32();
                if (style.count(key) || style.size() < 32) style[key] = value;
            }
            const auto removes = r.varuint32();
            for (std::uint32_t k = 0; k < removes; ++k) style.erase(r.varuint32());
        }
        if (start + std::size_t{n} > shapes) throw DecodeError("polygon feature exceeds pool shapes");
        result.features.push_back(style);
        const auto feature = static_cast<std::uint32_t>(result.features.size() - 1);
        for (std::uint32_t s = start; s < start + n; ++s) result.shapeFeature[s] = feature;
        start += n;
    }
    return result;
}

// Purpose: per-shape cumulative style attributes for the road/line pool (Claude 2026-11-30, plan B2).
// Invocation: tile_geometry with the tag-31 chapter bytes and its pool's shape count.
// Contract: port of GeoServices geo::codec::_readLines 0x1905a9b98 (REA evidence native-line-features.json):
// header varuints vertex chapter, initial shape, label/shield/lane capacities, feature count; per feature one
// byte (high nibble labels, low nibble shields), labels 2 varuints, shields varuint + varint64, flags byte
// read high bit first: 0x80 shape count, 0x40 8 bytes, 0x20 2 bytes, 0x10 varuint, 0x08 4 bytes, 0x04 lane
// geometry 24 bytes, 0x02 attribute add/update pairs then removals (accumulateStyleAttributes, cap 32).
// Running attributes start {5:1} (attributesForFeatureType(1)) and are inherited by following features.
// The version-72 compressed tail after the features is not needed here and is not read.
// Verification: python port (styl-decoder-claude/roadparse.py) on real style-20 z15/9647/12320: 320 roads,
// 41 attribute sets, every one resolving to a named Apple road style.
struct RoadLabel { std::uint32_t start, count, language; std::string text; };
struct RoadFeatures {
    std::vector<std::map<std::uint32_t, std::uint32_t>> attributes;
    std::vector<RoadLabel> labels;
};
// Purpose: retain settlement/state point anchors already present in the style-1 Apple tile.
// Invocation: tag-30 decode after its referenced tag-20 point pool and tag-10 strings are ready.
// Contract: settlement (3), state (2), borough (187), and source building numbers (190) cross NXYP/8.
// Number text is read from the same real string table and point pool; nothing is synthesized.
// All stateful varuint reads remain sequenced explicitly. Other point classes remain untouched.
// Verification: original z10/z12 tag-30 names and NXYP trailer counts on a host.
struct PlaceLabel { float x, y; std::uint32_t type, rank, minZoom, language; std::string text; };
std::vector<PlaceLabel> place_labels(const std::vector<std::uint8_t>& bytes,
                                    const XYPool& pool, const std::vector<std::uint8_t>* strings) {
    ChapterReader r(bytes.data(), bytes.size());
    r.varuint32();
    const auto first = r.varuint32();
    r.varuint32();
    const auto count = r.varuint32();
    if (count > pool.shapes.size() || first > pool.shapes.size() - count)
        throw DecodeError("place count exceeds point pool");
    std::map<std::uint32_t, std::uint32_t> style{{5, 3}};
    std::vector<PlaceLabel> result;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto labels = r.varuint32();
        if (labels > 255) throw DecodeError("too many place labels");
        std::vector<std::pair<std::uint32_t, std::uint32_t>> refs;
        for (std::uint32_t n = 0; n < labels; ++n) {
            const auto offset = r.varuint32();
            const auto language = r.varuint32();
            refs.emplace_back(offset, language);
        }
        const auto flags = r.bits(8);
        if (flags & 0x80) { r.bits(32); r.bits(32); }
        if (flags & 0x40) { r.bits(32); r.bits(32); }
        if (flags & 0x20) r.bits(32);
        if (flags & 0x10) r.varuint32();
        if (flags & 0x08) r.varuint32();
        if (flags & 0x04) {
            const auto adds = r.varuint32();
            if (adds > 1000) throw DecodeError("too many place attributes");
            for (std::uint32_t n = 0; n < adds; ++n) {
                const auto key = r.varuint32();
                const auto value = r.varuint32();
                if (style.count(key) || style.size() < 32) style[key] = value;
            }
            const auto removes = r.varuint32();
            if (removes > 1000) throw DecodeError("too many place removals");
            for (std::uint32_t n = 0; n < removes; ++n) style.erase(r.varuint32());
        }
        const auto type = style.count(6) ? style.at(6) : 0;
        if (type != 2 && type != 3 && type != 187 && type != 190) continue;
        const auto& shape = pool.shapes[first + i];
        if (shape.start >= pool.vertices.size()) throw DecodeError("invalid place point reference");
        const auto& point = pool.vertices[shape.start];
        for (const auto& [offset, language] : refs) {
            if (strings == nullptr || offset >= strings->size()) throw DecodeError("place label outside string table");
            auto end = offset;
            while (end < strings->size() && (*strings)[end] != 0 && end - offset <= 4096) ++end;
            if (end == strings->size() || end - offset > 4096) throw DecodeError("unterminated place label");
            // App-owned house-number priority/zoom policy; text and point coordinates remain source data.
            result.push_back({point.x, point.y, type, type == 190 ? 99U : (style.count(10) ? style.at(10) : 99),
                    type == 190 ? 16U : (style.count(85) ? style.at(85) : 0), language,
                    std::string(reinterpret_cast<const char*>(strings->data() + offset), end - offset)});
        }
    }
    return result;
}
// Purpose: retain Apple's actual tag-31 road names with their line-shape ranges.
// Invocation: tile_geometry decodes tag-31 against the tile's tag-10 UTF-8 string table.
// Contract: offsets include valid zero; malformed offsets/terminators and absent tables fail the tile.
// The language code is preserved for the consumer; no text is synthesized from geometry.
// Verification: real VMP4 label refs versus the independent roadparse.py parser; Android pixels pending.
RoadFeatures road_shape_attributes(const std::vector<std::uint8_t>& bytes, std::size_t shapes,
                                   const std::vector<std::uint8_t>* strings) {
    RoadFeatures result;
    result.attributes.resize(shapes);
    ChapterReader r(bytes.data(), bytes.size());
    r.varuint32();
    std::uint32_t start = r.varuint32();
    r.varuint32(); r.varuint32(); r.varuint32();
    const auto count = r.varuint32();
    std::map<std::uint32_t, std::uint32_t> style{{5, 1}};
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto nibbles = r.bits(8);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> labels;
        for (std::uint32_t l = 0; l < (nibbles >> 4); ++l) {
            const auto offset = r.varuint32();
            const auto language = r.varuint32();
            labels.emplace_back(offset, language);
        }
        for (std::uint32_t s = 0; s < (nibbles & 15); ++s) { r.varuint32(); r.varuint32(); }
        const auto flags = r.bits(8);
        const std::uint32_t n = (flags & 0x80) ? r.varuint32() : 1;
        if (flags & 0x40) { r.bits(32); r.bits(32); }
        if (flags & 0x20) r.bits(16);
        if (flags & 0x10) r.varuint32();
        if (flags & 0x08) r.bits(32);
        if (flags & 0x04) for (int k = 0; k < 6; ++k) r.bits(32);
        if (flags & 0x02) {
            const auto adds = r.varuint32();
            for (std::uint32_t k = 0; k < adds; ++k) {
                const auto key = r.varuint32();
                const auto value = r.varuint32();
                if (style.count(key) || style.size() < 32) style[key] = value;
            }
            const auto removes = r.varuint32();
            for (std::uint32_t k = 0; k < removes; ++k) style.erase(r.varuint32());
        }
        if (start + std::size_t{n} > shapes) throw DecodeError("road feature exceeds pool shapes");
        for (const auto& [offset, language] : labels) {
            if (strings == nullptr || offset >= strings->size()) throw DecodeError("road label offset outside string table");
            auto end = offset;
            while (end < strings->size() && (*strings)[end] != 0 && end - offset <= 4096) ++end;
            if (end == strings->size() || end - offset > 4096) throw DecodeError("unterminated or oversized road label");
            result.labels.push_back({start, n, language,
                    std::string(reinterpret_cast<const char*>(strings->data() + offset), end - offset)});
        }
        for (std::uint32_t s = start; s < start + n; ++s) result.attributes[s] = style;
        start += n;
    }
    return result;
}
}

namespace {
// One chapter's payload after its compression byte (0 = stored, 1 = u32 size + zlib). Moved unchanged out of
// tile_geometry (Claude 2026-12-04) so tile_trees can share it.
void chapter_payload(const std::vector<std::uint8_t>& tile, std::size_t offset, std::size_t length,
                     std::vector<std::uint8_t>& out) {
    if (tile[offset] == 0) {
        out.assign(tile.begin() + offset + 1, tile.begin() + offset + length);
    } else if (tile[offset] == 1 && length >= 5) {
        const auto decoded = le(tile, offset + 1, 4);
        // Host policy: one decoded chapter may use at most 32 MiB, enough
        // for the recovered <2^20 vertex/range limits without 4-GiB allocations.
        if (decoded > 32U * 1024U * 1024U) throw DecodeError("chapter exceeds memory budget");
        out.resize(decoded);
        // API26 has inflate but not uncompress2 (introduced in API28).
        // Preserve stream completion and exact consumption, including an
        // empty output, and release zlib state before any error is thrown.
        std::uint8_t empty_output = 0;
        z_stream stream{};
        stream.next_in = const_cast<Bytef*>(tile.data() + offset + 5);
        stream.avail_in = length - 5;
        stream.next_out = decoded == 0 ? &empty_output : out.data();
        stream.avail_out = decoded == 0 ? 1 : decoded;
        if (inflateInit(&stream) != Z_OK) throw DecodeError("cannot initialize decompressor");
        const int result = inflate(&stream, Z_FINISH);
        const auto output = stream.total_out;
        const auto input = stream.total_in;
        const int released = inflateEnd(&stream);
        if (result != Z_STREAM_END || released != Z_OK || output != decoded || input != length - 5) {
            throw DecodeError("invalid compressed chapter");
        }
    } else {
        throw DecodeError("unsupported chapter compression");
    }
}
// NXYP/9 tree trailer (dv3d.hpp TreeInstance): u32 error byte count + UTF-8 error (empty = ok), u32 point-cloud points,
// u32 renderables, u32 instance count, then per instance asset key hi/lo, material-map key hi/lo (u32 each), x, y,
// yaw, sx, sy, sz (raw float bits). Shared by tile_geometry and tile_trees.
void append_trees(std::vector<std::uint8_t>& out, const TreeResult& trees) {
    be(out, static_cast<std::uint32_t>(trees.error.size()));
    out.insert(out.end(), trees.error.begin(), trees.error.end());
    be(out, trees.points); be(out, trees.renderables);
    be(out, static_cast<std::uint32_t>(trees.instances.size()));
    for (const auto& t : trees.instances) {
        be(out, static_cast<std::uint32_t>(t.assetKey >> 32)); be(out, static_cast<std::uint32_t>(t.assetKey));
        be(out, static_cast<std::uint32_t>(t.materialMapKey >> 32)); be(out, static_cast<std::uint32_t>(t.materialMapKey));
        for (float f : {t.x, t.y, t.yaw, t.sx, t.sy, t.sz}) { std::uint32_t raw; std::memcpy(&raw, &f, 4); be(out, raw); }
    }
}
// Purpose: append source model elevations without changing the legacy MAP prefix.
// Invocation: NXYP/11 after detailed surfaces; tree-only stream after its old trailer.
// Contract: count followed by big-endian float Z in the exact instance order.
// Verification: real capture count reconciliation and Java round trip.
void append_tree_z(std::vector<std::uint8_t>& out, const TreeResult& trees) {
    be(out, static_cast<std::uint32_t>(trees.instances.size()));
    for (const auto& t : trees.instances) {
        std::uint32_t raw; std::memcpy(&raw, &t.z, 4); be(out, raw);
    }
}
}

// iOS 3D landmarks (Claude 2026-12-04, user: "CN Tower missing"): style-73 tag-147 chapter = u32 version, u16 renderable
// count, then the same renderable records as the tag-100 tail (dv3d.cpp; probe /tmp/treeprobe/probe.py parse147): u8 flags,
// bit0 asset (u64 >= 0x11 else u32) + key2 (u64 > 0x14 else u16) | else u16 local mesh, bit1 u64 feature id, bit4 u8,
// bit2 u16 count (else 1), bit3 inline transforms count x (10 f32: x, y, z, sx, sy, sz, qx, qy, qz, qw; + u16 if >= 0x14).
// Box-verified 2026-12-04: CN Tower z15 9158/11960 -> DVas 0x1108af5648882e39 (552 m tall model) at x 0.0107 y 0.7922
// (tile units, y up; geographic 0.0097 / 1-0.179), scale 0.0008 (~1/1223 m per z15 tile unit). Only kind-8 DVas models
// are kept; source z is retained in tile units for terrain-mode placement. Errors land in trees.error, never thrown.
void read_landmarks(const std::vector<std::uint8_t>& d, TreeResult& trees) {
    std::size_t p = 0;
    auto need = [&](std::size_t n) { if (n > d.size() - p) throw DecodeError("ch147 truncated"); };
    auto u = [&](unsigned n) { need(n); std::uint64_t v = 0; for (unsigned i = 0; i < n; ++i) v |= std::uint64_t{d[p + i]} << (8 * i); p += n; return v; };
    auto f32 = [&]() { const auto raw = static_cast<std::uint32_t>(u(4)); float f; std::memcpy(&f, &raw, 4); return f; };
    const auto version = static_cast<std::uint32_t>(u(4));
    const auto n = static_cast<unsigned>(u(2));
    trees.renderables += n;
    for (unsigned k = 0; k < n; ++k) {
        const auto f = static_cast<unsigned>(u(1));
        std::uint64_t asset = 0, key2 = 0;
        if (f & 1) { asset = u(version >= 0x11 ? 8 : 4); if (version > 0x14) key2 = u(8); else u(2); } else u(2);
        if (f & 2) u(8);
        if (f & 0x10) u(1);
        const unsigned count = (f & 4) ? static_cast<unsigned>(u(2)) : 1;
        if (!(f & 8)) continue;   // ch147 landmarks always carry inline transforms; nothing to place otherwise
        for (unsigned j = 0; j < count; ++j) {
            float v[10];
            for (auto& x : v) x = f32();
            if (version >= 0x14) u(2);
            if (((asset >> 48) & 0xff) != 8) continue;
            TreeInstance t; t.assetKey = asset; t.materialMapKey = key2;
            t.x = v[0]; t.y = v[1]; t.z = v[2]; t.sx = v[3]; t.sy = v[4]; t.sz = v[5]; t.yaw = 2.f * std::atan2(v[8], v[9]);
            trees.instances.push_back(t);
        }
    }
}

std::vector<std::uint8_t> tile_trees(const std::vector<std::uint8_t>& tile) {
    if (tile.size() < 8 || std::memcmp(tile.data(), "VMP4", 4) != 0) throw DecodeError("native tile is not VMP4");
    const auto count = le(tile, 6, 2);
    if (8 + std::size_t{count} * 10 > tile.size()) throw DecodeError("invalid chapter table");
    TreeResult trees;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t entry = 8 + i * 10;
        const auto offset = le(tile, entry + 2, 4);
        const auto length = le(tile, entry + 6, 4);
        if (offset > tile.size() || length == 0 || length > tile.size() - offset) throw DecodeError("invalid chapter extent");
        const auto tag = le(tile, entry, 2);
        if (tag != 100 && tag != 147) continue;
        std::vector<std::uint8_t> bytes;
        chapter_payload(tile, offset, length, bytes);
        if (tag == 100) { read_surface_meshes(bytes.data(), bytes.size(), &trees); continue; }
        try { read_landmarks(bytes, trees); } catch (const DecodeError& e) { trees.instances.clear(); trees.error = e.what(); }
    }
    std::vector<std::uint8_t> out;
    append_trees(out, trees);
    append_tree_z(out, trees);
    return out;
}

std::vector<std::uint8_t> tile_geometry(const std::vector<std::uint8_t>& tile, unsigned zoom) {
    if (tile.size() < 8 || std::memcmp(tile.data(), "VMP4", 4) != 0) {
        throw DecodeError("native tile is not VMP4");
    }
    const auto count = le(tile, 6, 2);
    if (8 + std::size_t{count} * 10 > tile.size()) throw DecodeError("invalid chapter table");
    std::vector<Chapter> chapters;
    chapters.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t entry = 8 + i * 10;
        const auto tag = le(tile, entry, 2);
        const auto offset = le(tile, entry + 2, 4);
        const auto length = le(tile, entry + 6, 4);
        if (offset > tile.size() || length == 0 || length > tile.size() - offset) {
            throw DecodeError("invalid chapter extent");
        }
        Chapter chapter{tag, {}};
        // Decode only geometry and referring feature chapters; preserve ordinal slots.
        if (tag == 10 || tag == 20 || tag == 30 || tag == 31 || tag == 32 || tag == 100 || tag == 155) {
            chapter_payload(tile, offset, length, chapter.bytes);
        }
        chapters.push_back(std::move(chapter));
    }
    std::array<XYPool, 3> pools;
    XYPool placePool;
    for (const auto& chapter : chapters) {
        if (chapter.tag != 30) continue;
        ChapterReader reader(chapter.bytes.data(), chapter.bytes.size());
        const auto index = reader.varuint32();
        if (index >= chapters.size() || chapters[index].tag != 20)
            throw DecodeError("place references invalid vertex chapter");
        placePool = decode_xy_pool(chapters[index].bytes.data(), chapters[index].bytes.size());
        break;
    }
    for (unsigned layer = 1; layer < 3; ++layer) {
        for (const auto& chapter : chapters) {
            if (chapter.tag != 30 + layer) continue;
            ChapterReader reader(chapter.bytes.data(), chapter.bytes.size());
            const auto index = reader.varuint32();
            if (index >= chapters.size() || chapters[index].tag != 20) {
                throw DecodeError("feature references invalid vertex chapter");
            }
            const auto& bytes = chapters[index].bytes;
            pools[layer] = decode_xy_pool(bytes.data(), bytes.size());
            if (pools[layer].curves) pools[layer] = flatten_curve_pool(pools[layer], zoom > 14);
            break;
        }
    }
    std::vector<std::uint8_t> out;
    be(out, 0x4e585950); be(out, 14); be(out, 3);   // 14: append material-bound paint XYZUV
    for (const auto& pool : pools) {
        be(out, static_cast<std::uint32_t>(pool.shapes.size()));
        be(out, static_cast<std::uint32_t>(pool.vertices.size()));
        for (const auto& shape : pool.shapes) { be(out, shape.start); be(out, shape.count); }
        for (const auto& vertex : pool.vertices) {
            for (float coordinate : {vertex.x, vertex.y}) {
                std::uint32_t raw;
                std::memcpy(&raw, &coordinate, sizeof(raw));
                be(out, raw);
            }
        }
    }
    // NXYP/2 trailer (Claude 2026-11-30): polygon-pool shape count, then (attr3, attr71) per shape
    // in layer-2 order. Absent tag 32 -> all 0xffffffff.
    PolygonAttrs attrs;
    attrs.features.emplace_back();
    attrs.shapeFeature.assign(pools[2].shapes.size(), 0);
    for (const auto& chapter : chapters) {
        if (chapter.tag != 32) continue;
        attrs = polygon_shape_attributes(chapter.bytes, pools[2].shapes.size());
        break;
    }
    be(out, static_cast<std::uint32_t>(pools[2].shapes.size()));
    for (std::size_t i = 0; i < attrs.shapeFeature.size(); ++i) {
        const auto& shape = attrs.at(i);
        auto a3 = shape.find(3), a71 = shape.find(71);
        be(out, a3 == shape.end() ? 0xffffffffU : a3->second);
        be(out, a71 == shape.end() ? 0xffffffffU : a71->second);
    }
    // NXYP/3 trailer (Claude 2026-11-30): line-pool shape count, then per shape the attribute pair count and
    // (key, value) pairs in key order. Absent tag 31 -> every shape has zero pairs.
    std::vector<std::map<std::uint32_t, std::uint32_t>> roads(pools[1].shapes.size());
    std::vector<RoadLabel> roadLabels;
    const std::vector<std::uint8_t>* strings = nullptr;
    for (const auto& chapter : chapters) if (chapter.tag == 10) { strings = &chapter.bytes; break; }
    for (const auto& chapter : chapters) {
        if (chapter.tag != 31) continue;
        auto features = road_shape_attributes(chapter.bytes, pools[1].shapes.size(), strings);
        roads = std::move(features.attributes);
        roadLabels = std::move(features.labels);
        break;
    }
    be(out, static_cast<std::uint32_t>(roads.size()));
    for (const auto& road : roads) {
        be(out, static_cast<std::uint32_t>(road.size()));
        for (const auto& [key, value] : road) { be(out, key); be(out, value); }
    }
    // NXYP/4 trailer (Claude 2026-11-30): PINE street-surface meshes of the tag-100 DaVinci3D chapter (style-58 tiles;
    // uncompressed mesh list A only, see dv3d.cpp). Mesh count, then per mesh: attribute pair count + (key, value) pairs,
    // has-mapping flag + 4 raw floats (originX, originY, dirX, dirY), triangle float count + x,y floats (tile units, y up).
    std::vector<SurfaceMesh> surface;
    std::vector<SurfaceDecal> decals;
    TreeResult trees;   // NXYP/9 (Claude 2026-12-04): iOS 3D trees placed by the same tag-100 chapter
    for (const auto& chapter : chapters) {
        if (chapter.tag != 100) continue;
        surface = read_surface_meshes(chapter.bytes.data(), chapter.bytes.size(), &trees, &decals);
        break;
    }
    be(out, static_cast<std::uint32_t>(surface.size()));
    for (const auto& mesh : surface) {
        be(out, static_cast<std::uint32_t>(mesh.attributes.size()));
        for (const auto& [key, value] : mesh.attributes) { be(out, key); be(out, value); }
        be(out, static_cast<std::uint32_t>(mesh.material_id >> 32)); be(out, static_cast<std::uint32_t>(mesh.material_id));
        be(out, mesh.has_mapping ? 1U : 0U);
        for (float f : mesh.mapping) { std::uint32_t raw; std::memcpy(&raw, &f, 4); be(out, raw); }
        be(out, static_cast<std::uint32_t>(mesh.triangles.size()));
        for (float f : mesh.triangles) { std::uint32_t raw; std::memcpy(&raw, &f, 4); be(out, raw); }
        // NXYP/5 (Claude 2026-11-30): mgcl lane-marking strips of this mesh: strip count, per strip float count + x,y floats.
        be(out, static_cast<std::uint32_t>(mesh.lines.size()));
        for (const auto& line : mesh.lines) {
            be(out, static_cast<std::uint32_t>(line.size()));
            for (float f : line) { std::uint32_t raw; std::memcpy(&raw, &f, 4); be(out, raw); }
        }
    }
    // NXYP/6: the full tag-32 cumulative attribute map for each polygon-pool shape.
    // Java matches and resolves Apple conditional colors on the tile worker; the
    // earlier (attr3, attr71) trailer remains byte-for-byte compatible for readers.
    be(out, static_cast<std::uint32_t>(attrs.shapeFeature.size()));
    for (std::size_t i = 0; i < attrs.shapeFeature.size(); ++i) {
        const auto& shape = attrs.at(i);
        be(out, static_cast<std::uint32_t>(shape.size()));
        for (const auto& [key, value] : shape) { be(out, key); be(out, value); }
    }
    // NXYP/7: exact tag-10 road text, tag-31 line range and locale, after the stable NXYP/6 fields.
    be(out, static_cast<std::uint32_t>(roadLabels.size()));
    for (const auto& label : roadLabels) {
        be(out, label.start); be(out, label.count); be(out, label.language);
        be(out, static_cast<std::uint32_t>(label.text.size()));
        out.insert(out.end(), label.text.begin(), label.text.end());
    }
    // NXYP/8: filtered Apple place points with source rank and first eligible zoom.
    std::vector<PlaceLabel> places;
    for (const auto& chapter : chapters) if (chapter.tag == 30) {
        places = place_labels(chapter.bytes, placePool, strings);
        break;
    }
    be(out, static_cast<std::uint32_t>(places.size()));
    for (const auto& place : places) {
        std::uint32_t x, y;
        std::memcpy(&x, &place.x, 4); std::memcpy(&y, &place.y, 4);
        be(out, x); be(out, y); be(out, place.type); be(out, place.rank);
        be(out, place.minZoom); be(out, place.language);
        be(out, static_cast<std::uint32_t>(place.text.size()));
        out.insert(out.end(), place.text.begin(), place.text.end());
    }
    // NXYP/9 (Claude 2026-12-04, iOS 3D trees): decode diagnostics, then instances (dv3d.hpp TreeInstance).
    // u32 error byte count + UTF-8 error (empty = ok), u32 point-cloud points, u32 renderables, u32 instance count, then
    // per instance: asset key hi/lo, material-map key hi/lo (u32 each), x, y, yaw, sx, sy, sz (raw float bits).
    append_trees(out, trees);
    // Purpose: NXYP/10 appends detailed XYZ without changing any NXYP/9 MAP bytes.
    // Invocation: NativeMapGeometry -> DetailedSurface.readWire on the tile worker.
    // Contract: same material order as the flattened records; each record carries
    // attrs, mapping, XYZ triangle floats, then XYZ strips. Z is local tile units.
    // NXYP/11 follows this trailer with per-instance source Z.
    // Verification: real capture decoder ranges and Java cache/wire host checks.
    be(out, static_cast<std::uint32_t>(surface.size()));
    auto fp = [&](float f) { std::uint32_t raw; std::memcpy(&raw, &f, 4); be(out, raw); };
    for (const auto& mesh : surface) {
        be(out, static_cast<std::uint32_t>(mesh.attributes.size()));
        for (const auto& [key, value] : mesh.attributes) { be(out, key); be(out, value); }
        be(out, static_cast<std::uint32_t>(mesh.material_id >> 32)); be(out, static_cast<std::uint32_t>(mesh.material_id));
        be(out, mesh.has_mapping ? 1U : 0U);
        for (float f : mesh.mapping) fp(f);
        be(out, static_cast<std::uint32_t>(mesh.triangle_z.size() * 3));
        for (std::size_t i = 0; i < mesh.triangle_z.size(); ++i) {
            fp(mesh.triangles[2 * i]); fp(mesh.triangles[2 * i + 1]); fp(mesh.triangle_z[i]);
        }
        be(out, static_cast<std::uint32_t>(mesh.lines.size()));
        for (std::size_t k = 0; k < mesh.lines.size(); ++k) {
            be(out, static_cast<std::uint32_t>(mesh.line_z[k].size() * 3));
            for (std::size_t i = 0; i < mesh.line_z[k].size(); ++i) {
                fp(mesh.lines[k][2 * i]); fp(mesh.lines[k][2 * i + 1]); fp(mesh.line_z[k][i]);
            }
        }
    }
    append_tree_z(out, trees);
    // NXYP/12 (Claude 2026-12-07): iOS ground material raster of the style-58 tag-155 chapter (tmesh.hpp MaterialRaster).
    // Why: iOS colours the 3D ground per pixel from it (md::MaterialRaster + DaVinci::ground_fragment); parks/cemeteries
    // in Kittyhawk regions have no flat fill there. Contract: u32 status 0 = no chapter, 1 = ok, 2 = decode error.
    // ok: u32 width, u32 height, u32 material count + (hi, lo) u32 per u64 DvMt id, u32 stack count + per stack u32 n + n
    // u32 material indices, u32 byte count + the decoded chapter bytes (pixels are decoded again natively at GPU upload,
    // so the 1 MB index image never lives in the Java heap). error: u32 byte count + UTF-8 message.
    // Verification: decode_material_raster == mraster.py on 13 real tiles; Java wire read host check.
    const std::vector<std::uint8_t>* groundChapter = nullptr;
    for (const auto& chapter : chapters) if (chapter.tag == 155) { groundChapter = &chapter.bytes; break; }
    if (!groundChapter) {
        be(out, 0U);
    } else {
        try {
            const auto ground = decode_material_raster(groundChapter->data(), groundChapter->size());
            std::vector<std::uint8_t> body;
            be(body, static_cast<std::uint32_t>(ground.width)); be(body, static_cast<std::uint32_t>(ground.height));
            be(body, static_cast<std::uint32_t>(ground.material_ids.size()));
            for (const auto id : ground.material_ids) {
                be(body, static_cast<std::uint32_t>(id >> 32)); be(body, static_cast<std::uint32_t>(id));
            }
            be(body, static_cast<std::uint32_t>(ground.stacks.size()));
            for (const auto& stack : ground.stacks) {
                be(body, static_cast<std::uint32_t>(stack.size()));
                for (const auto index : stack) be(body, static_cast<std::uint32_t>(index));
            }
            be(body, static_cast<std::uint32_t>(groundChapter->size()));
            body.insert(body.end(), groundChapter->begin(), groundChapter->end());
            be(out, 1U);
            out.insert(out.end(), body.begin(), body.end());
        } catch (const DecodeError& e) {
            const std::string message = e.what();
            be(out, 2U); be(out, static_cast<std::uint32_t>(message.size()));
            out.insert(out.end(), message.begin(), message.end());
        }
    }
    // Purpose: NXYP/14 transports complete decal identity and projected road vertices.
    // Invocation: paint worker after GroundRaster. Contract: big-endian XYZUV and
    // source pose/references, including empty projections. Verification: z17 EOF probe.
    be(out, static_cast<std::uint32_t>(decals.size()));
    for (const auto& d : decals) {
        be(out, static_cast<std::uint32_t>(d.material_id >> 32)); be(out, static_cast<std::uint32_t>(d.material_id));
        be(out, static_cast<std::uint32_t>(d.attributes.size()));
        for (const auto& a : d.attributes) { be(out, a.first); be(out, a.second); }
        for (float f : d.pose) fp(f);
        be(out, std::uint32_t(d.mesh)); be(out, std::uint32_t(d.triangle));
        be(out, static_cast<std::uint32_t>(d.vertices.size()));
        for (float f : d.vertices) fp(f);
    }
    return out;
}
}

namespace iosmaps {
// iOS raised bridge/ramp roads in 3D (Claude 2026-12-04, user: "piece of bridge missing", Queensboro ramp).
// Heights: inline tail of the tag-20 vertex chapter after the XY stage, ported from GeoServices 24B156
// geo::codec::decodeVerticesAfterPreamble 0x192f91d94 (REA transit session, evidence claude-elev-vafter): 1 bit,
// byte-align, u8 flag (0 = no heights), f64 scale, LEB128 varint64 offset, then MSB bits: sign of offset, 6 bits
// first-width-1, 6 bits step-width-width-1; per shape 1 bit has-height, first (unsigned), step width, (count-1) signed
// steps; z = scale * (offset + value) metres above sea level. Present in style-66 road tiles (style 20 has flag 0).
// Host check /tmp/elev/z20.cpp: decode ends exactly at the chapter end (s66 15/9651/12314 3545/3545 bytes).
// Which roads rise: -[GEOFeatureStyleAttributes isBridge] 0x1914e562c = style attribute 14 == 2 (REA, verified); on
// the Queensboro tile every 14:2 shape is 20-41 m, every 14:0 street 14-20 m.
// OURS (not Apple's): our ground is flat at 0, so a bridge is raised by z minus the height of the street it starts
// from (min z of its end points shared with non-bridge roads, per connected group of bridge shapes; tile median of
// street heights if a group touches no street); strip width/deck thickness/colour come from the caller.
// Output: 12-byte building vertices (bldg142.hpp contract), tile units of THIS tile, y up; empty if no heights.
std::vector<std::uint8_t> bridge_mesh(const std::vector<std::uint8_t>& tile, float halfWidth, float deckMetres,
                                      std::uint32_t rgb, std::string* diag) {
    std::vector<std::uint8_t> out;
    if (tile.size() < 8 || le(tile, 0, 4) != 0x34504d56u) throw DecodeError("bridge tile magic");
    const auto count = le(tile, 6, 2);
    std::vector<std::uint8_t> c20, c31, c10;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t e = 8 + std::size_t(i) * 10;
        if (e + 10 > tile.size()) throw DecodeError("bridge chapter table");
        const auto tag = le(tile, e, 2), offset = le(tile, e + 2, 4), length = le(tile, e + 6, 4);
        if (offset > tile.size() || length > tile.size() - offset || length == 0) throw DecodeError("bridge chapter range");
        if (tag == 20 && c20.empty()) chapter_payload(tile, offset, length, c20);
        else if (tag == 31 && c31.empty()) chapter_payload(tile, offset, length, c31);
        else if (tag == 10 && c10.empty()) chapter_payload(tile, offset, length, c10);
    }
    if (c20.empty() || c31.empty()) { if (diag) *diag = "noRoads"; return out; }
    const XYPool pool = decode_xy_pool(c20.data(), c20.size());
    std::size_t bit = pool.end_bit_offset;
    auto bits = [&](unsigned w) {
        std::uint32_t v = 0;
        for (unsigned i = 0; i < w; ++i, ++bit) {
            if (bit / 8 >= c20.size()) throw DecodeError("bridge heights truncated");
            v = (v << 1) | ((c20[bit / 8] >> (7 - (bit & 7))) & 1u);
        }
        return v;
    };
    bits(1);
    std::size_t at = (bit + 7) / 8;
    if (at >= c20.size() || c20[at] == 0) { if (diag) *diag = "noHeights"; return out; }
    ++at;
    if (at + 8 > c20.size()) throw DecodeError("bridge height scale");
    double scale; std::memcpy(&scale, &c20[at], 8); at += 8;
    std::uint64_t magnitude = 0;
    for (unsigned shift = 0;; shift += 7) {
        if (at >= c20.size() || shift > 63) throw DecodeError("bridge height offset");
        const auto b = c20[at++]; magnitude |= std::uint64_t(b & 127u) << shift;
        if (b < 128) break;
    }
    bit = at * 8;
    std::int64_t offset = std::int64_t(magnitude);
    if (bits(1)) offset = -offset;
    const unsigned firstWidth = bits(6) + 1, stepWidthWidth = bits(6) + 1;
    std::vector<float> z(pool.vertices.size(), std::numeric_limits<float>::quiet_NaN());
    for (const auto& s : pool.shapes) {
        if (!bits(1)) continue;
        if (std::size_t(s.start) + s.count > z.size()) throw DecodeError("bridge height shape range");
        std::int64_t value = std::int32_t(bits(firstWidth));
        const unsigned w = bits(stepWidthWidth);
        if (w > 32) throw DecodeError("bridge height step width");
        for (std::uint32_t k = 0; k < s.count; ++k) {
            if (k && w) { const auto raw = bits(w); value += std::int32_t(raw << (32 - w)) >> (32 - w); }
            z[s.start + k] = static_cast<float>(scale * double(offset + value));
        }
    }
    const auto features = road_shape_attributes(c31, pool.shapes.size(), c10.empty() ? nullptr : &c10);
    auto isBridge = [&](std::size_t s) { auto it = features.attributes[s].find(14); return it != features.attributes[s].end() && it->second == 2; };
    auto keyOf = [&](const Vertex& v) { return (std::uint64_t(std::uint32_t(v.quantized_x)) << 32) | std::uint32_t(v.quantized_y); };
    std::unordered_map<std::uint64_t, float> street;
    std::vector<float> streetHeights;
    for (std::size_t s = 0; s < pool.shapes.size(); ++s) {
        if (isBridge(s)) continue;
        for (std::uint32_t k = 0; k < pool.shapes[s].count; ++k) {
            const auto i = pool.shapes[s].start + k;
            if (std::isnan(z[i])) continue;
            auto [it, fresh] = street.emplace(keyOf(pool.vertices[i]), z[i]);
            if (!fresh) it->second = std::min(it->second, z[i]);
            streetHeights.push_back(z[i]);
        }
    }
    float fallback = 0;
    if (!streetHeights.empty()) {
        std::nth_element(streetHeights.begin(), streetHeights.begin() + streetHeights.size() / 2, streetHeights.end());
        fallback = streetHeights[streetHeights.size() / 2];
    }
    // Connected groups of bridge shapes (shared end points), each anchored to the lowest street it touches.
    std::vector<std::size_t> bridges, parent;
    for (std::size_t s = 0; s < pool.shapes.size(); ++s)
        if (isBridge(s) && pool.shapes[s].count >= 2 && !std::isnan(z[pool.shapes[s].start])) bridges.push_back(s);
    parent.resize(bridges.size());
    for (std::size_t i = 0; i < parent.size(); ++i) parent[i] = i;
    std::function<std::size_t(std::size_t)> root = [&](std::size_t i) { return parent[i] == i ? i : parent[i] = root(parent[i]); };
    std::unordered_map<std::uint64_t, std::size_t> endOwner;
    for (std::size_t b = 0; b < bridges.size(); ++b) {
        const auto& s = pool.shapes[bridges[b]];
        for (auto i : {s.start, s.start + s.count - 1}) {
            auto [it, fresh] = endOwner.emplace(keyOf(pool.vertices[i]), b);
            if (!fresh) parent[root(b)] = root(it->second);
        }
    }
    std::vector<float> ground(bridges.size(), std::numeric_limits<float>::infinity());
    for (std::size_t b = 0; b < bridges.size(); ++b) {
        const auto& s = pool.shapes[bridges[b]];
        for (auto i : {s.start, s.start + s.count - 1}) {
            auto it = street.find(keyOf(pool.vertices[i]));
            if (it != street.end()) ground[root(b)] = std::min(ground[root(b)], it->second);
        }
    }
    const std::uint8_t colour[3] = {std::uint8_t(rgb >> 16), std::uint8_t(rgb >> 8), std::uint8_t(rgb)};
    auto put = [&](float x, float y, float h, std::uint8_t face, float shade) {
        auto q16 = [](double v) { return static_cast<std::int16_t>(std::lround(std::max(-32768.0, std::min(32767.0, v * 16384)))); };
        const std::int16_t qx = q16(x), qy = q16(y);
        const std::uint16_t dm = static_cast<std::uint16_t>(std::lround(std::max(0.f, std::min(6553.5f, h)) * 10));
        const std::size_t o = out.size(); out.resize(o + 12);
        std::memcpy(out.data() + o, &qx, 2); std::memcpy(out.data() + o + 2, &qy, 2); std::memcpy(out.data() + o + 4, &dm, 2);
        out[o + 6] = face; out[o + 7] = 0;
        for (int k = 0; k < 3; ++k) out[o + 8 + k] = static_cast<std::uint8_t>(std::min(255.f, colour[k] * shade + 0.5f));
        out[o + 11] = 0;
    };
    std::size_t segments = 0;
    for (std::size_t b = 0; b < bridges.size(); ++b) {
        const auto& s = pool.shapes[bridges[b]];
        const float base = std::isfinite(ground[root(b)]) ? ground[root(b)] : fallback;
        for (std::uint32_t k = 0; k + 1 < s.count; ++k) {
            const auto& p = pool.vertices[s.start + k]; const auto& q = pool.vertices[s.start + k + 1];
            const float h0 = std::max(0.f, z[s.start + k] - base), h1 = std::max(0.f, z[s.start + k + 1] - base);
            if (std::isnan(h0) || std::isnan(h1) || (h0 < 0.5f && h1 < 0.5f)) continue;   // on the street: flat road covers it
            const float dx = q.x - p.x, dy = q.y - p.y, len = std::sqrt(dx * dx + dy * dy);
            if (len <= 0) continue;
            const float nx = -dy / len * halfWidth, ny = dx / len * halfWidth;
            const float l0x = p.x + nx, l0y = p.y + ny, r0x = p.x - nx, r0y = p.y - ny;
            const float l1x = q.x + nx, l1y = q.y + ny, r1x = q.x - nx, r1y = q.y - ny;
            put(l0x, l0y, h0, 0, 1.f); put(r0x, r0y, h0, 0, 1.f); put(r1x, r1y, h1, 0, 1.f);   // deck top
            put(l0x, l0y, h0, 0, 1.f); put(r1x, r1y, h1, 0, 1.f); put(l1x, l1y, h1, 0, 1.f);
            const float b0 = std::max(0.f, h0 - deckMetres), b1 = std::max(0.f, h1 - deckMetres);
            for (int side = 0; side < 2; ++side) {                                                // deck edges
                const float ax = side ? r0x : l0x, ay = side ? r0y : l0y, bx = side ? r1x : l1x, by = side ? r1y : l1y;
                put(ax, ay, b0, 1, 0.82f); put(bx, by, b1, 1, 0.82f); put(bx, by, h1, 1, 0.82f);
                put(ax, ay, b0, 1, 0.82f); put(bx, by, h1, 1, 0.82f); put(ax, ay, h0, 1, 0.82f);
            }
            ++segments;
        }
    }
    if (diag) *diag = "shapes=" + std::to_string(bridges.size()) + " segments=" + std::to_string(segments);
    return out;
}
}  // namespace iosmaps
