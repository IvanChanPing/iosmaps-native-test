// dvmt.cpp — see dvmt.hpp. Each function names the Java method whose output it reproduces.
#include "dvmt.hpp"
#include <algorithm>
#include <climits>
#include <cstring>
#include <limits>

namespace iosmaps::dvmt {
namespace {
struct Reader {
    const std::uint8_t* d; std::size_t n, p;
    void need(std::size_t k) const { if (k > n - p) throw Error("Truncated DvMt material"); }
    std::uint8_t u8() { need(1); return d[p++]; }
    std::uint16_t u16() { need(2); const std::uint16_t v = static_cast<std::uint16_t>(d[p] | d[p + 1] << 8); p += 2; return v; }
    std::int32_t i32() {
        need(4);
        const std::uint32_t v = static_cast<std::uint32_t>(d[p]) | static_cast<std::uint32_t>(d[p + 1]) << 8 |
                                static_cast<std::uint32_t>(d[p + 2]) << 16 | static_cast<std::uint32_t>(d[p + 3]) << 24;
        p += 4;
        std::int32_t s; std::memcpy(&s, &v, 4); return s;
    }
    void skip(std::uint64_t k) { if (k > n - p) throw Error("Truncated DvMt material"); p += static_cast<std::size_t>(k); }
    // TreeAssets.varint: up to 10 bytes, 7 bits each.
    std::uint64_t varint() {
        std::uint64_t value = 0;
        for (int shift = 0; shift < 70; shift += 7) {
            const std::uint8_t b = u8();
            value |= static_cast<std::uint64_t>(b & 127) << shift;
            if (b < 128) return value;
        }
        throw Error("Unterminated varint");
    }
};

// TreeAssets.properties / scalars / value: one property block, every byte consumed the way the Java does.
std::vector<Property> block(Reader& in, std::int32_t version) {
    std::vector<Property> out;
    const int count = in.u16();
    for (int i = 0; i < count; ++i) {
        Property prop;
        prop.kind = in.u8();
        const std::uint64_t size = version >= 21 ? in.varint() : 0;
        if (prop.kind >= 10) { in.skip(size); continue; }
        prop.key = in.u8(); prop.flag = in.u8();
        const int ranges = prop.flag == 0 ? 1 : in.u8();
        for (int r = 0; r < ranges; ++r) {
            Range range;
            if (prop.flag != 0) { range.start = in.u8(); range.end = in.u8(); }
            switch (prop.kind) {
                case 0: for (int k = 0; k < 4; ++k) range.bytes[k] = in.u8(); break;
                case 7: for (int k = 0; k < 3; ++k) range.bytes[k] = in.u8(); break;
                case 1: case 4: in.skip(1); break;
                case 2: case 3: range.i32 = in.i32(); break;
                case 5: in.skip(8); break;
                case 9: in.skip(12); break;
                case 6: in.skip(static_cast<std::uint64_t>(in.u8()) * 8); break;
                case 8: in.skip(static_cast<std::uint64_t>(in.u8()) * 7); break;
                default: throw Error("Unknown DvMt property kind");   // unreachable: kinds 0..9 all handled
            }
            prop.ranges.push_back(range);
        }
        out.push_back(std::move(prop));
    }
    return out;
}

// TreeAssets.value for colour kinds: kind 0 bytes r,g,b,a -> ARGB; kind 7 r,g,b -> opaque ARGB.
std::uint32_t argb(int kind, const Range& r) {
    if (kind == 0) return static_cast<std::uint32_t>(r.bytes[3]) << 24 | static_cast<std::uint32_t>(r.bytes[0]) << 16 |
                          static_cast<std::uint32_t>(r.bytes[1]) << 8 | r.bytes[2];
    return 0xff000000u | static_cast<std::uint32_t>(r.bytes[0]) << 16 | static_cast<std::uint32_t>(r.bytes[1]) << 8 | r.bytes[2];
}
bool inRangeAt(int zoom, const Range& r, bool last, bool halfOpen) {
    return zoom >= r.start && (zoom < r.end || (zoom == r.end && (!halfOpen || last)));
}
// TreeAssets.properties(in, version, zoom, wantedKey, halfOpen): 0 = absent; the last matching property wins,
// even when it yields 0 (Java overwrite kept).
std::uint32_t colourOf(const std::vector<Property>& props, int zoom, int wantedKey, bool halfOpen) {
    std::uint32_t colour = 0;
    for (const auto& prop : props) {
        if (prop.key != wantedKey || (prop.kind != 0 && prop.kind != 7)) continue;
        std::uint32_t first = 0, inRange = 0;
        for (std::size_t r = 0; r < prop.ranges.size(); ++r) {
            const std::uint32_t value = argb(prop.kind, prop.ranges[r]);
            if (r == 0) first = value;
            if (inRange == 0 && inRangeAt(zoom, prop.ranges[r], r + 1 == prop.ranges.size(), halfOpen)) inRange = value;
        }
        colour = inRange != 0 ? inRange : first;
    }
    return colour;
}
// TreeAssets.scalars: {key 27 kind 7 RGB, key 26 kind 3 float bits, key 9 kind 2 int}; MISSING = absent.
constexpr std::int64_t MISSING = std::numeric_limits<std::int64_t>::min();
std::array<std::int64_t, 3> scalarsOf(const std::vector<Property>& props, int zoom) {
    std::array<std::int64_t, 3> out{MISSING, MISSING, MISSING};
    for (const auto& prop : props) {
        std::int64_t first = MISSING, inRange = MISSING;
        const bool raw = prop.kind == 7 || prop.kind == 2 || prop.kind == 3;
        if (raw) {
            for (std::size_t r = 0; r < prop.ranges.size(); ++r) {
                const Range& range = prop.ranges[r];
                const std::int64_t value = prop.kind == 7
                    ? static_cast<std::int64_t>(range.bytes[0]) << 16 | static_cast<std::int64_t>(range.bytes[1]) << 8 | range.bytes[2]
                    : static_cast<std::int64_t>(range.i32);
                if (r == 0) first = value;
                if (inRange == MISSING && inRangeAt(zoom, range, r + 1 == prop.ranges.size(), true)) inRange = value;
            }
        }
        const std::int64_t v = inRange != MISSING ? inRange : first;
        if (prop.key == 27 && prop.kind == 7) out[0] = v;
        else if (prop.key == 26 && prop.kind == 3) out[1] = v;
        else if (prop.key == 9 && prop.kind == 2) out[2] = v;
    }
    return out;
}
// Selection shared by nativeColour/nativeGround: day 0, emphasis 1, most specific matching material; also the Java's
// parent-index check over every material.
int chooseDaytime(const Sheet& sheet) {
    const int count = static_cast<int>(sheet.materials.size());
    int chosen = -1, specificity = -1;
    for (int m = 0; m < count; ++m) {
        const Material& mat = sheet.materials[m];
        if (mat.parent >= count) throw Error("DvMt parent index");
        bool matches = true;
        for (const auto& [key, value] : mat.selectors) {
            const int wanted = key == 1 || key == 0 ? 0 : key == 69 || key == 81 ? 1 : -1;
            if (wanted < 0 || wanted != value) matches = false;
        }
        const int pairs = static_cast<int>(mat.selectors.size());
        if (matches && pairs > specificity) { chosen = m; specificity = pairs; }
    }
    return chosen;
}
template <class T, class Absent>
T inherit(const std::vector<T>& values, const Sheet& sheet, int selected, T fromSheet, Absent absent) {
    for (std::size_t hops = 0; selected >= 0; ++hops, selected = sheet.materials[selected].parent) {
        if (hops >= values.size()) throw Error("DvMt parent cycle");
        if (!absent(values[selected])) return values[selected];
    }
    return fromSheet;
}
}  // namespace

Sheet parse(const std::uint8_t* data, std::size_t size) {
    if (!data || size < 20 || std::memcmp(data, "DvMt", 4) != 0) throw Error("Not a DvMt material");
    Reader in{data, size, 4};
    Sheet sheet;
    sheet.version = in.i32();
    in.skip(8); in.skip(2);
    sheet.props = block(in, sheet.version);
    const int count = in.u16();
    sheet.materials.reserve(static_cast<std::size_t>(count));
    for (int m = 0; m < count; ++m) {
        Material mat;
        mat.parent = sheet.version >= 19 ? static_cast<int>(in.u16()) - 1 : -1;
        const int pairs = in.u16();
        for (int p = 0; p < pairs; ++p) { const std::uint16_t key = in.u16(); mat.selectors.emplace_back(key, in.i32()); }
        mat.props = block(in, sheet.version);
        if (sheet.version >= 20) in.varint();
        sheet.materials.push_back(std::move(mat));
    }
    sheet.end = in.p;
    return sheet;
}

// TreeAssets.nativeColour
std::uint32_t nativeColour(const Sheet& sheet, int zoom) {
    const std::uint32_t sheetRgb = colourOf(sheet.props, zoom, 27, true), sheetRgba = colourOf(sheet.props, zoom, 8, true);
    std::vector<std::uint32_t> rgb, rgba;
    for (const auto& m : sheet.materials) { rgb.push_back(colourOf(m.props, zoom, 27, true)); rgba.push_back(colourOf(m.props, zoom, 8, true)); }
    const int chosen = chooseDaytime(sheet);
    auto zero = [](std::uint32_t v) { return v == 0; };
    const std::uint32_t colour = inherit(rgb, sheet, chosen, sheetRgb, zero);
    const std::uint32_t factor = inherit(rgba, sheet, chosen, sheetRgba, zero);
    return colour != 0 ? (colour & 0x00ffffffu) | (factor != 0 ? factor & 0xff000000u : 0xff000000u)
                       : factor != 0 ? factor : 0xffffffffu;
}

// TreeAssets.nativeGround
Ground nativeGround(const Sheet& sheet) {
    Ground out;
    const int chosen = chooseDaytime(sheet);
    for (int zoom = 0; zoom < 27; ++zoom) {
        const auto fromSheet = scalarsOf(sheet.props, zoom);
        std::vector<std::array<std::int64_t, 3>> values;
        for (const auto& m : sheet.materials) values.push_back(scalarsOf(m.props, zoom));
        std::int64_t got[3];
        for (int slot = 0; slot < 3; ++slot) {
            std::vector<std::int64_t> column;
            for (const auto& v : values) column.push_back(v[slot]);
            got[slot] = inherit(column, sheet, chosen, fromSheet[slot], [](std::int64_t v) { return v == MISSING; });
        }
        out.rgb[zoom] = got[0] != MISSING ? static_cast<std::uint32_t>(got[0]) | 0xff000000u : 0xffffffffu;
        if (got[1] != MISSING) { const auto bits = static_cast<std::uint32_t>(got[1]); std::memcpy(&out.alpha[zoom], &bits, 4); }
        else out.alpha[zoom] = 1.0f;
        out.z[zoom] = got[2] != MISSING ? static_cast<std::int32_t>(got[2]) : 0;
    }
    return out;
}

// TreeAssets.baseColour (inclusive range edges, variant by index, no selector/parent logic)
std::uint32_t baseColour(const Sheet& sheet, int variant, int zoom, std::uint32_t fallback) {
    const std::uint32_t fromSheet = colourOf(sheet.props, zoom, 8, false);
    std::uint32_t chosen = 0;
    for (std::size_t m = 0; m < sheet.materials.size(); ++m) {
        const std::uint32_t colour = colourOf(sheet.materials[m].props, zoom, 8, false);
        if (variant >= 0 && static_cast<std::size_t>(variant) == m) chosen = colour;
    }
    if (chosen != 0) return chosen;
    return fromSheet != 0 ? fromSheet : fallback;
}

// TreeAssets.firstTexture
std::vector<std::uint8_t> firstTexture(const std::uint8_t* data, std::size_t size) {
    try {
        return firstTexture(parse(data, size), data, size);
    } catch (const Error&) { return {}; }
}
std::vector<std::uint8_t> firstTexture(const Sheet& sheet, const std::uint8_t* data, std::size_t size) {
    try {
        Reader in{data, size, sheet.end};
        if (in.p >= in.n) return {};
        const int textures = in.u8();
        if (textures == 0) return {};
        in.i32();
        const int format = in.u8();
        in.u8();
        const std::uint64_t length = in.varint();
        if (format != 1 || length < 16 || length > in.n - in.p) return {};
        std::vector<std::uint8_t> payload(data + in.p, data + in.p + length);
        const bool astc8 = payload[0] == 0x13 && payload[1] == 0xab && payload[2] == 0xa1 && payload[3] == 0x5c &&
                           payload[4] == 8 && payload[5] == 8 && payload[6] == 1;
        return astc8 ? payload : std::vector<std::uint8_t>{};
    } catch (const Error&) {
        return {};
    }
}

// TreeAssets.atlas
Atlas atlas(std::vector<std::vector<std::uint8_t>>& textures) {
    auto le24 = [](const std::vector<std::uint8_t>& b, std::size_t o) { return b[o] | b[o + 1] << 8 | b[o + 2] << 16; };
    Atlas out;
    out.rects.assign(textures.size() * 4, 0.0f);
    int width = 0, height = 0;
    for (auto& t : textures) {
        if (t.empty()) continue;
        if (t.size() < 16) { t.clear(); continue; }
        const int w = le24(t, 7), h = le24(t, 10);
        const std::uint64_t expected = 16 + static_cast<std::uint64_t>(w / 8) * static_cast<std::uint64_t>(h / 8) * 16;
        if (w <= 0 || h <= 0 || w % 8 != 0 || h % 8 != 0 || t.size() != expected || height + h > 8192) { t.clear(); continue; }
        width = std::max(width, w); height += h;
    }
    if (height == 0) return out;
    const int bw = width / 8;
    out.astc.assign(16 + static_cast<std::size_t>(bw) * static_cast<std::size_t>(height / 8) * 16, 0);
    int y = 0;
    for (std::size_t i = 0; i < textures.size(); ++i) {
        const auto& t = textures[i];
        if (t.empty()) continue;
        if (y == 0) std::copy(t.begin(), t.begin() + 16, out.astc.begin());
        const int w = le24(t, 7), h = le24(t, 10), tw = w / 8;
        for (int r = 0; r < h / 8; ++r) {
            const std::size_t src = 16 + static_cast<std::size_t>(r) * tw * 16;
            const std::size_t dst = 16 + (static_cast<std::size_t>(y / 8 + r) * bw) * 16;
            std::copy(t.begin() + src, t.begin() + src + static_cast<std::size_t>(tw) * 16, out.astc.begin() + dst);
            for (int c = tw; c < bw; ++c)
                std::copy(t.begin() + src + static_cast<std::size_t>(tw - 1) * 16, t.begin() + src + static_cast<std::size_t>(tw) * 16,
                          out.astc.begin() + dst + static_cast<std::size_t>(c) * 16);
        }
        out.rects[i * 4] = 0.5f / static_cast<float>(width);
        out.rects[i * 4 + 1] = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
        out.rects[i * 4 + 2] = (static_cast<float>(w) - 1.0f) / static_cast<float>(width);
        out.rects[i * 4 + 3] = (static_cast<float>(h) - 1.0f) / static_cast<float>(height);
        y += h;
    }
    for (int k = 0; k < 3; ++k) {   // header dims: 24-bit LE width, height, depth 1
        const int v = k == 0 ? width : k == 1 ? height : 1;
        out.astc[7 + k * 3] = static_cast<std::uint8_t>(v);
        out.astc[8 + k * 3] = static_cast<std::uint8_t>(v >> 8);
        out.astc[9 + k * 3] = static_cast<std::uint8_t>(v >> 16);
    }
    return out;
}
}  // namespace iosmaps::dvmt
