// vmp4.cpp — see vmp4.hpp. Chapter and feature reading rules are the old app's verified ones (tile_wire.cpp
// polygon_shape_attributes / road_shape_attributes / chapter_payload); the output structures are new.
#include "vmp4.hpp"
#include <algorithm>
#include <cstring>
#include <zlib.h>

namespace iosmaps::core {
const std::uint32_t* attrValue(const AttrList& attrs, std::uint32_t key) {
    const auto it = std::lower_bound(attrs.begin(), attrs.end(), key,
                                     [](const auto& kv, std::uint32_t k) { return kv.first < k; });
    return it != attrs.end() && it->first == key ? &it->second : nullptr;
}

namespace {
struct Chapter { unsigned tag; std::size_t offset, length; };

std::uint32_t le(const std::uint8_t* d, std::size_t size, std::size_t p, unsigned n) {
    if (p > size || n > size - p) throw DecodeError("truncated tile header");
    std::uint32_t v = 0;
    for (unsigned i = 0; i < n; ++i) v |= std::uint32_t{d[p + i]} << (8 * i);
    return v;
}

// Chapter payload after its compression byte (0 = stored, 1 = u32 size + zlib). One chapter may use at most 32 MiB.
std::vector<std::uint8_t> payload(const std::uint8_t* tile, std::size_t size, const Chapter& c) {
    const std::uint8_t* p = tile + c.offset;
    if (p[0] == 0) return std::vector<std::uint8_t>(p + 1, p + c.length);
    if (p[0] != 1 || c.length < 5) throw DecodeError("unsupported chapter compression");
    const auto decoded = le(tile, size, c.offset + 1, 4);
    if (decoded > 32u * 1024u * 1024u) throw DecodeError("chapter exceeds memory budget");
    std::vector<std::uint8_t> out(decoded);
    std::uint8_t empty = 0;
    z_stream z{};
    z.next_in = const_cast<Bytef*>(p + 5);
    z.avail_in = static_cast<uInt>(c.length - 5);
    z.next_out = decoded ? out.data() : &empty;
    z.avail_out = decoded ? decoded : 1;
    if (inflateInit(&z) != Z_OK) throw DecodeError("cannot initialize decompressor");
    const int rc = inflate(&z, Z_FINISH);
    const auto produced = z.total_out, consumed = z.total_in;
    const int ended = inflateEnd(&z);
    if (rc != Z_STREAM_END || ended != Z_OK || produced != decoded || consumed != c.length - 5)
        throw DecodeError("invalid compressed chapter");
    return out;
}

// Running feature attributes: update an existing key or add while below 32 keys; removals after (accumulateStyleAttributes).
void addOrUpdate(AttrList& attrs, std::uint32_t key, std::uint32_t value) {
    auto it = std::lower_bound(attrs.begin(), attrs.end(), key, [](const auto& kv, std::uint32_t k) { return kv.first < k; });
    if (it != attrs.end() && it->first == key) it->second = value;
    else if (attrs.size() < 32) attrs.insert(it, {key, value});
}
void remove(AttrList& attrs, std::uint32_t key) {
    auto it = std::lower_bound(attrs.begin(), attrs.end(), key, [](const auto& kv, std::uint32_t k) { return kv.first < k; });
    if (it != attrs.end() && it->first == key) attrs.erase(it);
}
void readAttributeChanges(BitReader& r, AttrList& running) {
    const auto adds = r.varuint();
    for (std::uint32_t k = 0; k < adds; ++k) {
        const auto key = r.varuint();
        const auto value = r.varuint();
        addOrUpdate(running, key, value);
    }
    const auto removes = r.varuint();
    for (std::uint32_t k = 0; k < removes; ++k) remove(running, r.varuint());
}

// Shape geometry of one feature chapter: its first varuint names the tag-20 vertex chapter (by ordinal).
void readPool(const std::uint8_t* tile, std::size_t size, const std::vector<Chapter>& chapters,
              const std::vector<std::uint8_t>& feature, unsigned zoom, ShapeLayer& out) {
    BitReader r(feature.data(), feature.size());
    const auto index = r.varuint();
    if (index >= chapters.size() || chapters[index].tag != 20) throw DecodeError("feature references invalid vertex chapter");
    const auto bytes = payload(tile, size, chapters[index]);
    auto pool = readVertexChapter(bytes.data(), bytes.size(), zoom > 14);
    out.xy = std::move(pool.xy);
    out.shapes = std::move(pool.shapes);
    out.shapeAttrs.assign(out.shapes.size(), 0);
    out.attrs.assign(1, AttrList{});
}

// Assign feature attribute index to shapes [start, start + n).
void assign(ShapeLayer& layer, std::uint32_t start, std::uint32_t n, const AttrList& running) {
    if (std::size_t{start} + n > layer.shapes.size()) throw DecodeError("feature exceeds pool shapes");
    layer.attrs.push_back(running);
    const auto feature = static_cast<std::uint32_t>(layer.attrs.size() - 1);
    std::fill(layer.shapeAttrs.begin() + start, layer.shapeAttrs.begin() + start + n, feature);
}

// tag 32 (_readPolygonsofType): header vertex chapter, initial shape, label capacity, feature count; per feature labels
// (2 varuints each), flags byte: 0x80 shape count, 0x40 8 bytes, 0x20 varuint, 0x10 4 bytes, 0x08 attribute changes.
void readPolygonFeatures(const std::vector<std::uint8_t>& bytes, ShapeLayer& layer) {
    BitReader r(bytes.data(), bytes.size());
    r.varuint();
    std::uint32_t start = r.varuint();
    r.varuint();
    const auto count = r.varuint();
    AttrList running{{5, 2}};
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto labels = r.varuint();
        for (std::uint32_t l = 0; l < labels; ++l) { r.varuint(); r.varuint(); }
        const auto flags = r.bits(8);
        const std::uint32_t n = (flags & 0x80) ? r.varuint() : 1;
        if (flags & 0x40) { r.bits(32); r.bits(32); }
        if (flags & 0x20) r.varuint();
        if (flags & 0x10) r.bits(32);
        if (flags & 0x08) readAttributeChanges(r, running);
        assign(layer, start, n, running);
        start += n;
    }
}

// tag 31 (_readLines 0x1905a9b98): header vertex chapter, initial shape, label/shield/lane capacities, feature count; per
// feature one byte (labels high nibble, shields low nibble), labels 2 varuints, shields 2 varuints, flags byte: 0x80 shape
// count, 0x40 8 bytes, 0x20 2 bytes, 0x10 varuint, 0x08 4 bytes, 0x04 24 bytes lane geometry, 0x02 attribute changes.
// Purpose: resolve tile_wire.cpp's tag-10 contract, including offset zero.
// Invocation: line/point decoders. Contract: invalid offsets, absent tables and strings over 4096 bytes fail the tile;
// no text or locale is synthesized. Verification: malformed-reference and real-tile Actions fixtures.
std::string labelText(const std::vector<std::uint8_t>& strings, std::uint32_t offset) {
    if (offset >= strings.size()) throw DecodeError("label outside string table");
    std::size_t end = offset;
    while (end < strings.size() && strings[end] && end - offset <= 4096) ++end;
    if (end == strings.size() || end - offset > 4096) throw DecodeError("unterminated label");
    return {reinterpret_cast<const char*>(strings.data() + offset), end - offset};
}

// Purpose: port tile_wire.cpp::road_shape_attributes into the existing compact decoder.
// Invocation: decodeVectorTile. Contract: preserve every locale and inherited feature attrs, including invisible names;
// label visibility is a later style decision. Verification: real-tile reference comparison in Actions.
void readLineFeatures(const std::vector<std::uint8_t>& bytes, ShapeLayer& layer,
                      const std::vector<std::uint8_t>& strings, std::vector<VectorTile::Label>& labels) {
    BitReader r(bytes.data(), bytes.size());
    r.varuint();
    std::uint32_t start = r.varuint();
    r.varuint(); r.varuint(); r.varuint();
    const auto count = r.varuint();
    AttrList running{{5, 1}};
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto nibbles = r.bits(8);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> refs;
        std::vector<std::pair<std::uint32_t,std::uint64_t>> shields;
        for (std::uint32_t l = 0; l < (nibbles >> 4); ++l) {
            const auto offset = r.varuint();
            const auto language = r.varuint();
            refs.emplace_back(offset, language);
        }
        for (std::uint32_t s = 0; s < (nibbles & 15); ++s) {
            const auto offset=r.varuint();const auto kind=r.varuint64();shields.emplace_back(offset,kind);
        }
        const auto flags = r.bits(8);
        const std::uint32_t n = (flags & 0x80) ? r.varuint() : 1;
        if (flags & 0x40) { r.bits(32); r.bits(32); }
        if (flags & 0x20) r.bits(16);
        if (flags & 0x10) r.varuint();
        if (flags & 0x08) r.bits(32);
        if (flags & 0x04) for (int k = 0; k < 6; ++k) r.bits(32);
        if (flags & 0x02) readAttributeChanges(r, running);
        assign(layer, start, n, running);
        for (const auto& ref : refs) labels.push_back({start, n, ref.second, labelText(strings, ref.first)});
        for(const auto& ref:shields)labels.push_back({start,n,0,labelText(strings,ref.first),ref.second,true});
        start += n;
    }
}

// Purpose: port tile_wire.cpp::place_labels framing without its app-owned zoom overrides.
// Invocation: decodeVectorTile for tag30. Contract: one source point per feature; full locales, rank, category and zoom
// remain available to placement. Point categories are filtered by the consumer, never replaced with other data.
// Verification: Actions real point-label comparisons and malformed range/reference cases.
void readPointFeatures(const std::vector<std::uint8_t>& bytes, ShapeLayer& layer,
                       const std::vector<std::uint8_t>& strings, std::vector<VectorTile::Label>& labels) {
    BitReader r(bytes.data(), bytes.size());
    r.varuint();
    const auto first = r.varuint();
    r.varuint();
    const auto count = r.varuint();
    if (std::uint64_t{first} + count > layer.shapes.size()) throw DecodeError("point feature exceeds pool");
    AttrList running{{5, 3}};
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto n = r.varuint();
        if (n > 255) throw DecodeError("too many point labels");
        std::vector<std::pair<std::uint32_t, std::uint32_t>> refs;
        for (std::uint32_t j = 0; j < n; ++j) {
            const auto offset = r.varuint();
            const auto language = r.varuint();
            refs.emplace_back(offset, language);
        }
        const auto flags = r.bits(8);
        if (flags & 0x80) { r.bits(32); r.bits(32); }
        if (flags & 0x40) { r.bits(32); r.bits(32); }
        if (flags & 0x20) r.bits(32);
        if (flags & 0x10) r.varuint();
        if (flags & 0x08) r.varuint();
        if (flags & 0x04) readAttributeChanges(r, running);
        assign(layer, first + i, 1, running);
        // Source unnamed points still own an icon; retain their anchor/attrs without manufacturing a caption.
        // Invocation: tag30 worker decode; verification: Actions real POI counts and compact cache roundtrip.
        if(refs.empty())labels.push_back({first+i,1,0,{}});
        for (const auto& ref : refs) labels.push_back({first + i, 1, ref.second, labelText(strings, ref.first)});
    }
}
// Purpose: share the existing envelope validation across vector and detailed content readers.
// Invocation: decodeVectorTile/readTileChapter. Contract: every declared extent is checked before any payload access.
// Verification: unchanged real/synthetic vector comparisons plus detail host captures in Actions.
std::vector<Chapter> readChapters(const std::uint8_t* data, std::size_t size) {
    if (size < 8 || std::memcmp(data, "VMP4", 4) != 0) throw DecodeError("native tile is not VMP4");
    const auto count = le(data, size, 6, 2);
    if (8 + std::size_t{count} * 10 > size) throw DecodeError("invalid chapter table");
    std::vector<Chapter> chapters(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t entry = 8 + std::size_t{i} * 10;
        Chapter c{le(data, size, entry, 2), le(data, size, entry + 2, 4), le(data, size, entry + 6, 4)};
        if (c.offset > size || c.length == 0 || c.length > size - c.offset) throw DecodeError("invalid chapter extent");
        chapters[i] = c;
    }
    return chapters;
}
}  // namespace

std::vector<std::uint8_t> readTileChapter(const std::uint8_t* data, std::size_t size, unsigned tag) {
    const auto chapters = readChapters(data, size);
    for (const auto& c : chapters) if (c.tag == tag) return payload(data, size, c);
    return {};
}

VectorTile decodeVectorTile(const std::uint8_t* data, std::size_t size, unsigned zoom) {
    const auto chapters = readChapters(data, size);
    VectorTile tile;
    std::vector<std::uint8_t> strings;
    for (const auto& c : chapters) if (c.tag == 10) { strings = payload(data, size, c); break; }
    // The first chapter of each kind is used (same as the old app and the source it was ported from).
    for (const auto& c : chapters) {
        if (c.tag != 31) continue;
        const auto bytes = payload(data, size, c);
        readPool(data, size, chapters, bytes, zoom, tile.lines);
        readLineFeatures(bytes, tile.lines, strings, tile.roadLabels);
        break;
    }
    for (const auto& c : chapters) {
        if (c.tag != 32) continue;
        const auto bytes = payload(data, size, c);
        readPool(data, size, chapters, bytes, zoom, tile.polygons);
        readPolygonFeatures(bytes, tile.polygons);
        break;
    }
    for (const auto& c : chapters) if (c.tag == 30) {
        const auto bytes = payload(data, size, c);
        readPool(data, size, chapters, bytes, zoom, tile.points);
        readPointFeatures(bytes, tile.points, strings, tile.placeLabels);
        break;
    }
    return tile;
}
}  // namespace iosmaps::core
