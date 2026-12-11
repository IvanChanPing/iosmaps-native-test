// vertex_pool.cpp — see vertex_pool.hpp. Float expressions keep Apple's operation order (bracketing noted where it
// matters); the build uses -ffp-contract=off so no fused multiply-add changes a result.
#include "vertex_pool.hpp"
#include <cmath>
#include <utility>

namespace iosmaps::core {
namespace {
constexpr std::uint32_t kPointLimit = 1u << 20;
// Budget for one shape's points while it is being flattened (before near-duplicates are dropped): 4 x the pool limit,
// 32 MiB of floats. Bounds the work and memory of a hostile or broken curve (Astra review F1); real tiles are far below.
constexpr std::size_t kShapeFlattenBudget = 4u * kPointLimit;

std::int32_t asSigned(std::uint32_t v) { return v <= 0x7FFFFFFFu ? static_cast<std::int32_t>(v) : -static_cast<std::int32_t>(~v) - 1; }

// Two's-complement field of `width` bits (0 bits = 0).
std::int64_t signedBits(BitReader& in, unsigned width) {
    const std::uint32_t raw = in.bits(width);
    if (width == 0) return 0;
    const std::uint64_t sign = std::uint64_t{1} << (width - 1);
    return (raw & sign) ? static_cast<std::int64_t>(raw) - static_cast<std::int64_t>(sign << 1) : static_cast<std::int64_t>(raw);
}

struct Pt { float x, y; };

// Points of the quadratic curve a -> (control b) -> c after a, appended to out.
void quadratic(Pt a, Pt b, Pt c, float tolerance, std::vector<Pt>& out, int depth) {
    // Curvature estimate: largest |(b*-2 + c) + a| over x and y.
    const float ex = std::fabs(b.x * -2.0f + c.x + a.x);
    const float ey = std::fabs(b.y * -2.0f + c.y + a.y);
    float e = ex;
    if (e <= ey) e = ey;
    e = e * (1.0f / tolerance) * 0.35355338f;
    const int steps = static_cast<int>(std::sqrt(e < 1.0f ? 1.0f : e));
    if (steps > 64 && depth <= 32) {
        const Pt ab{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
        const Pt bc{(b.x + c.x) * 0.5f, (b.y + c.y) * 0.5f};
        const Pt mid{(ab.x + bc.x) * 0.5f, (ab.y + bc.y) * 0.5f};
        quadratic(a, ab, mid, tolerance, out, depth + 1);
        quadratic(mid, bc, c, tolerance, out, depth + 1);
        return;
    }
    // Forward differences: second difference is constant. Note the bracketing differs from the estimate above.
    const float h = 1.0f / static_cast<float>(steps);
    const float h2 = h * h, twoH = h + h;
    const float accX = (a.x + b.x * -2.0f + c.x) * h2, accY = (a.y + b.y * -2.0f + c.y) * h2;
    float stepX = accX + (b.x - a.x) * twoH, stepY = accY + (b.y - a.y) * twoH;
    Pt p = a;
    for (int i = 0; i < steps; ++i) {
        p.x = p.x + stepX;
        p.y = p.y + stepY;
        stepX = stepX + accX + accX;
        stepY = stepY + accY + accY;
        if (out.size() >= kShapeFlattenBudget) throw DecodeError("vertex chapter: curve expands past the point budget");
        out.push_back(p);
    }
}

// One shape of a curves pool -> plain points. False when the shape ends on a control point (Apple gives no points).
bool flattenShape(const float* xy, const std::uint8_t* control, std::uint32_t count, float tolerance, std::vector<Pt>& out) {
    out.clear();
    out.push_back({xy[0], xy[1]});
    for (std::uint32_t i = 1; i < count; ++i) {
        const Pt c{xy[2 * i], xy[2 * i + 1]};
        if (!control[i]) { out.push_back(c); continue; }
        if (i + 1 == count) return false;
        const Pt e{xy[2 * i + 2], xy[2 * i + 3]};
        const Pt from = out.back();
        if (!control[i + 1]) {
            // Corner arc: equal tangent length on both sides of c, then straight on to e.
            const float inX = c.x - from.x, inY = c.y - from.y;
            const float inLen2 = inX * inX + inY * inY;
            const float outX = c.x - e.x, outY = c.y - e.y;
            const float outLen2 = outX * outX + outY * outY;
            if (std::fabs(inLen2) <= 1e-20f || std::fabs(outLen2) <= 1e-20f) {
                out.push_back(c);
            } else {
                const float t = std::sqrt((outLen2 <= inLen2 ? outLen2 : inLen2) / outLen2);
                quadratic(from, c, {c.x + (e.x - c.x) * t, c.y + (e.y - c.y) * t}, tolerance, out, 0);
            }
            out.push_back(e);
            ++i;
        } else {
            // Consecutive control points: the curve passes through their midpoint.
            quadratic(from, c, {(e.x + c.x) * 0.5f, (e.y + c.y) * 0.5f}, tolerance, out, 0);
        }
    }
    return true;
}
}  // namespace

BitReader::BitReader(const std::uint8_t* data, std::size_t size) : data_(data), bitCount_(size * 8) {
    if ((data == nullptr && size != 0) || size > static_cast<std::size_t>(-1) / 8) throw DecodeError("chapter: bad buffer");
}

std::uint32_t BitReader::bits(unsigned width) {
    if (width > 32 || width > bitCount_ - at_) throw DecodeError("chapter: read past its end");
    std::uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i, ++at_) value = (value << 1) | ((data_[at_ >> 3] >> (7 - (at_ & 7))) & 1u);
    return value;
}

std::uint32_t BitReader::varuint() {
    if ((at_ & 7) != 0) throw DecodeError("chapter: varuint not byte aligned");
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 10; ++i) {
        const std::uint32_t byte = bits(8);
        if (i < 5) value |= (byte & 0x7Fu) << (7 * i);
        if (byte < 0x80) return value;
    }
    throw DecodeError("chapter: varuint longer than 10 bytes");
}

// Purpose: retain the complete original shield-kind word, not the low32 bits used by geometry counts.
// Invocation: tag31 feature reader; contract: byte alignment/64-bit overflow checked, original bits preserved.
// Verification: Actions actual road refs and durable shield roundtrip.
std::uint64_t BitReader::varuint64() {
    if((at_&7)!=0)throw DecodeError("chapter: varuint64 not byte aligned");
    std::uint64_t value=0;
    for(unsigned i=0;i<10;++i){const auto byte=bits(8);if(i==9&&byte>1)throw DecodeError("chapter: varuint64 overflow");
        value|=std::uint64_t{byte&127}<<(7*i);if(byte<128)return value;}
    throw DecodeError("chapter: varuint64 longer than 10 bytes");
}

ShapePool readVertexChapter(const std::uint8_t* data, std::size_t size, bool fine) {
    BitReader in(data, size);
    const std::uint32_t shapeCount = in.varuint();
    const std::uint32_t pointCount = in.varuint();
    const unsigned coordBits = in.bits(6), runBits = in.bits(6), deltaWidthBits = in.bits(4);
    const bool curves = in.bits(1) != 0;
    ShapePool pool;
    if (shapeCount == 0 || pointCount == 0) return pool;
    if (shapeCount >= kPointLimit || pointCount >= kPointLimit || coordBits == 0 || coordBits > 32 || runBits > 32)
        throw DecodeError("vertex chapter: unsupported header");

    const float scale = static_cast<float>((std::uint64_t{1} << coordBits) - 1);
    std::vector<float> xy;
    std::vector<std::uint8_t> control;
    xy.reserve(2 * std::size_t{pointCount});
    if (curves) control.reserve(pointCount);
    pool.shapes.reserve(shapeCount);
    std::uint32_t read = 0;
    while (read < pointCount) {
        std::uint32_t x = in.bits(coordBits), y = in.bits(coordBits);
        const std::uint32_t extra = in.bits(runBits);
        const unsigned deltaBits = in.bits(deltaWidthBits);
        if (extra >= pointCount - read || pool.shapes.size() >= shapeCount || (extra != 0 && deltaBits == 0))
            throw DecodeError("vertex chapter: shape does not fit the declared counts");
        pool.shapes.push_back({read, extra + 1});
        for (std::uint32_t i = 0; i <= extra; ++i) {
            bool isControl = false;
            if (i != 0) {
                x += static_cast<std::uint32_t>(signedBits(in, deltaBits));
                y += static_cast<std::uint32_t>(signedBits(in, deltaBits));
                isControl = curves && in.bits(1) != 0;
            }
            xy.push_back(static_cast<float>(asSigned(x)) / scale);
            xy.push_back(static_cast<float>(asSigned(y)) / scale);
            if (curves) control.push_back(isControl ? 1 : 0);
        }
        read += extra + 1;
    }
    if (pool.shapes.size() != shapeCount) throw DecodeError("vertex chapter: fewer shapes than declared");
    if (!curves) { pool.xy = std::move(xy); return pool; }

    // Curves pool: every shape is flattened, then near-duplicate points are dropped.
    const float tolerance = fine ? 0.00024414062f : 0.0009765625f;   // 1/4096 or 1/1024 of the tile
    std::vector<ShapeRange> shapes = std::move(pool.shapes);
    pool.shapes.clear();
    pool.shapes.reserve(shapes.size());
    pool.xy.reserve(xy.size() * 2);
    std::vector<Pt> flat;
    for (const ShapeRange& s : shapes) {
        const auto start = static_cast<std::uint32_t>(pool.xy.size() / 2);
        if (!flattenShape(xy.data() + 2 * std::size_t{s.start}, control.data() + s.start, s.count, tolerance, flat)) {
            pool.xy.push_back(xy[2 * std::size_t{s.start}]);
            pool.xy.push_back(xy[2 * std::size_t{s.start} + 1]);
            pool.shapes.push_back({start, 1});
            continue;
        }
        for (std::size_t j = 0; j < flat.size();) {
            const Pt keep = flat[j];
            std::size_t k = j + 1;
            for (; k < flat.size(); ++k) {
                const float dx = keep.x - flat[k].x, dy = keep.y - flat[k].y;
                if (dx * dx + dy * dy >= 9.9999994e-11f) break;
            }
            pool.xy.push_back(keep.x);
            pool.xy.push_back(keep.y);
            j = k;
        }
        pool.shapes.push_back({start, static_cast<std::uint32_t>(pool.xy.size() / 2) - start});
        if (pool.xy.size() / 2 >= kPointLimit) throw DecodeError("vertex chapter: too many points after flattening");
    }
    return pool;
}
}  // namespace iosmaps::core
