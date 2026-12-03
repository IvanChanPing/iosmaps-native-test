#include <cmath>
#include "native_tile.hpp"

#include <limits>

namespace iosmaps {

ChapterReader::ChapterReader(const std::uint8_t* data, std::size_t size)
    : data_(data), size_(size) {
    if ((data == nullptr && size != 0) ||
        size > (std::numeric_limits<std::size_t>::max() - 7) / 8) {
        throw DecodeError("invalid chapter span");
    }
}

std::uint32_t ChapterReader::bits(unsigned width) {
    if (width > 32 || width > size_ * 8 - bit_offset_) {
        throw DecodeError("bit field exceeds chapter or supported width");
    }
    std::uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i, ++bit_offset_) {
        value = (value << 1) |
                ((data_[bit_offset_ / 8] >> (7 - bit_offset_ % 8)) & 1U);
    }
    return value;
}

std::int64_t ChapterReader::signed_bits(unsigned width) {
    const auto value = bits(width);
    if (width == 0) {
        return 0;
    }
    return (value & (std::uint32_t{1} << (width - 1))) != 0
               ? std::int64_t{value} - (std::int64_t{1} << width)
               : std::int64_t{value};
}

std::uint32_t ChapterReader::varuint32() {
    if (bit_offset_ % 8 != 0) {
        throw DecodeError("chapter varuint requires byte alignment");
    }
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 10; ++i) {
        const auto byte = bits(8);
        if (i < 5) {
            value |= (byte & 127U) << (7 * i);
        }
        if (byte < 128) {
            return value;
        }
    }
    throw DecodeError("unterminated chapter varuint");
}

std::uint32_t ChapterReader::bit_varuint32() {
    const auto width = bits(5) + 1;
    return bits(width);
}

XYPool decode_xy_pool(const std::uint8_t* data, std::size_t size) {
    ChapterReader reader(data, size);
    const auto shape_count = reader.varuint32();
    const auto vertex_count = reader.varuint32();
    XYPool pool;
    pool.coordinate_bits = reader.bits(6);
    const auto length_bits = reader.bits(6);
    const auto delta_width_bits = reader.bits(4);
    pool.curves = reader.bits(1) != 0;
    if (shape_count == 0 || vertex_count == 0) {
        pool.end_bit_offset = reader.bit_offset();
        return pool;
    }
    if ((shape_count | vertex_count) >= (1U << 20) ||
        pool.coordinate_bits == 0 || pool.coordinate_bits > 32 || length_bits > 32) {
        throw DecodeError("unsupported vertex preamble");
    }
    pool.vertices.reserve(vertex_count);
    pool.shapes.reserve(shape_count);
    const float denominator = static_cast<float>(
        (std::uint64_t{1} << pool.coordinate_bits) - 1);
    while (pool.vertices.size() < vertex_count) {
        std::uint32_t x = reader.bits(pool.coordinate_bits);
        std::uint32_t y = reader.bits(pool.coordinate_bits);
        const auto additional = reader.bits(length_bits);
        const auto delta_bits = reader.bits(delta_width_bits);
        if (additional >= vertex_count - pool.vertices.size() ||
            pool.shapes.size() >= shape_count || delta_bits > 32 ||
            (additional != 0 && delta_bits == 0)) {
            throw DecodeError("invalid shape range or delta width");
        }
        pool.shapes.push_back({static_cast<std::uint32_t>(pool.vertices.size()), additional + 1});
        for (std::uint32_t i = 0; i <= additional; ++i) {
            bool curve = false;
            if (i != 0) {
                x += static_cast<std::uint32_t>(reader.signed_bits(delta_bits));
                y += static_cast<std::uint32_t>(reader.signed_bits(delta_bits));
                curve = pool.curves && reader.bits(1) != 0;
            }
            const auto signed_x = x <= 0x7fffffffU ? std::int64_t{x} : std::int64_t{x} - 0x100000000LL;
            const auto signed_y = y <= 0x7fffffffU ? std::int64_t{y} : std::int64_t{y} - 0x100000000LL;
            pool.vertices.push_back({signed_x, signed_y, static_cast<float>(signed_x) / denominator,
                                     static_cast<float>(signed_y) / denominator, curve});
        }
    }
    if (pool.shapes.size() != shape_count) {
        throw DecodeError("declared shape count does not match vertex stream");
    }
    pool.end_bit_offset = reader.bit_offset();
    return pool;
}

namespace {
struct P2 { float x, y; };

// quadraticBezierFlatten 0x192f937c0: appends points AFTER p0 (p0 itself is already in out).
// Segments n = (int)sqrt(max(1, max|p0-2p1+p2| * (1/tol) * 0.35355338)); n > 64 splits at t=0.5
// (de Casteljau) and flattens the left half, then the right half. n <= 64 uses Apple's forward differences.
void quadratic_flatten(P2 p0, P2 p1, P2 p2, float tolerance, std::vector<P2>& out, int depth = 0) {
    float dd = std::fabs(p1.x * -2.0f + p2.x + p0.x);
    const float ddy = std::fabs(p1.y * -2.0f + p2.y + p0.y);
    if (dd <= ddy) dd = ddy;
    dd = dd * (1.0f / tolerance) * 0.35355338f;
    const int n = static_cast<int>(std::sqrt(dd < 1.0f ? 1.0f : dd));
    if (n < 0x41 || depth > 32) {
        const float h = 1.0f / static_cast<float>(n), h2 = h * h, twoh = h + h;
        const float ax = (p0.x + p1.x * -2.0f + p2.x) * h2, ay = (p0.y + p1.y * -2.0f + p2.y) * h2;
        float dx = ax + (p1.x - p0.x) * twoh, dy = ay + (p1.y - p0.y) * twoh;
        float x = p0.x, y = p0.y;
        for (int i = 0; i < n; ++i) {
            x = x + dx; y = y + dy;
            dx = dx + ax + ax; dy = dy + ay + ay;
            out.push_back({x, y});
        }
        return;
    }
    const float lx = (p0.x + p1.x) * 0.5f, ly = (p0.y + p1.y) * 0.5f;
    const float rx = (p1.x + p2.x) * 0.5f, ry = (p1.y + p2.y) * 0.5f;
    const P2 m{(lx + rx) * 0.5f, (ly + ry) * 0.5f};
    quadratic_flatten(p0, {lx, ly}, m, tolerance, out, depth + 1);
    quadratic_flatten(m, {rx, ry}, p2, tolerance, out, depth + 1);
}

// lineArcSplineFlatten 0x192f933b8 (points only; Apple's height and index-map outputs are not used here).
// Returns false where Apple returns 0 points (a control vertex with no following vertex).
bool line_arc_spline_flatten(const Vertex* v, std::size_t n, float tolerance, std::vector<P2>& out) {
    out.clear();
    if (n == 0) return false;
    out.push_back({v[0].x, v[0].y});
    for (std::size_t i = 1; i < n; ++i) {
        const Vertex& c = v[i];
        if (!c.curve) { out.push_back({c.x, c.y}); continue; }
        if (i + 1 >= n) return false;
        const Vertex& e = v[i + 1];
        const P2 p0 = out.back();
        out.pop_back();                     // quadratic flatten re-emits from p0's slot
        if (!e.curve) {                     // line-arc: corner arc of equal tangent length, then straight to e
            float d0x = c.x - p0.x, d0y = c.y - p0.y;
            const float d0 = d0x * d0x + d0y * d0y;
            const float d1x = c.x - e.x, d1y = c.y - e.y;
            const float d1 = d1x * d1x + d1y * d1y;
            out.push_back(p0);
            if (std::fabs(d0) <= 1e-20f || std::fabs(d1) <= 1e-20f) {
                out.push_back({c.x, c.y});
            } else {
                const float t = std::sqrt((d1 <= d0 ? d1 : d0) / d1);
                const P2 end{c.x + (e.x - c.x) * t, c.y + (e.y - c.y) * t};
                quadratic_flatten(p0, {c.x, c.y}, end, tolerance, out);
            }
            out.push_back({e.x, e.y});
            ++i;                            // e consumed
        } else {                            // spline: consecutive controls meet at their midpoint
            const P2 m{(e.x + c.x) * 0.5f, (e.y + c.y) * 0.5f};
            out.push_back(p0);
            quadratic_flatten(p0, {c.x, c.y}, m, tolerance, out);
        }
    }
    return true;
}
}  // namespace

XYPool flatten_curve_pool(const XYPool& pool, bool fine) {
    if (!pool.curves) return pool;
    const float tolerance = fine ? 0.00024414062f : 0.0009765625f;   // _createLOD: 1/4096 vs 1/1024
    XYPool out;
    out.coordinate_bits = pool.coordinate_bits;
    out.end_bit_offset = pool.end_bit_offset;
    out.shapes.reserve(pool.shapes.size());
    out.vertices.reserve(pool.vertices.size() * 2);
    std::vector<P2> flat;
    for (const auto& shape : pool.shapes) {
        const auto start = static_cast<std::uint32_t>(out.vertices.size());
        if (!line_arc_spline_flatten(pool.vertices.data() + shape.start, shape.count, tolerance, flat)) {
            const Vertex& first = pool.vertices[shape.start];
            out.vertices.push_back({first.quantized_x, first.quantized_y, first.x, first.y, false});
            out.shapes.push_back({start, 1});
            continue;
        }
        // _createLOD dedupe: keep the first point of each run closer than dist^2 < 9.9999994e-11.
        for (std::size_t j = 0; j < flat.size();) {
            const P2 p = flat[j];
            std::size_t k = j + 1;
            while (k < flat.size()) {
                const float dx = p.x - flat[k].x, dy = p.y - flat[k].y;
                if (9.9999994e-11f <= dx * dx + dy * dy) break;
                ++k;
            }
            out.vertices.push_back({0, 0, p.x, p.y, false});
            j = k;
        }
        out.shapes.push_back({start, static_cast<std::uint32_t>(out.vertices.size()) - start});
    }
    if (out.vertices.size() >= (1U << 20)) throw DecodeError("flattened curve pool exceeds vertex limit");
    return out;
}

}  // namespace iosmaps
