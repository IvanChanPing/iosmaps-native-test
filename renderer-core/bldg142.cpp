// bldg142.cpp — Apple 3D buildings decoder (style 73 BUILDINGS_V2, VMP4 chapter 142) + extruded mesh builder.
// Claude 2026-12-01. C++ port of the Python port in claude-review/bldg/port/{gpcc_geom,gpcc_hls,bldg_topo,ch142}.py,
// each stage of which equals Apple's own code (GeoServices 24B156, run under Unicorn) on z15 tiles of Manhattan,
// SF, London and Tokyo. REA decompiles: claude-review/rea-gs/pseudo/bldg-*.c. Journal:
// docs/IOSMAPS_RENDERER_IOS_LOOK_PLAN_CLAUDE.md ("3D BUILDINGS ...").
//
// Stages (Apple function -> here):
//   _readDaVinciBuildingsChapter: u32 version 16..20, MercatorDequantizer::readInfo (24 B), varuint N, N-byte block:
//     byte0 flags + continuation bytes (bit7 clear), then gcl::gpcc TLV records (u8 type, u32 BE length).
//   gcl::gpcc::Impl::decode 0x19078e06c: type 0 SPS, 1 GPS, 2 geometry brick, 4 attribute brick (bit syntax MSB-first).
//   GeometryDecoderBasic::decodeSlice 0x19078a59c: octree occupancy via DualLutCoder<true> (== TMC13's) on Apple's
//     arithmetic decoder (range 0xffff0000 init, 16-bit refills, probUpdateLutInterleaved), DualLut reset at every
//     level start; per-leaf duplicate counts.
//   RawAttributeDecoder::decode 0x192f7d8xx: n * dims * bits, MSB-first.
//   BldgDecoderV1 lambda $_5 0x192f87b3c (TLV 254): building/part/ring topology with decEgk deltas.
// Not decoded: TLV 253 (muid feature ids). Roof triangulation ignores hole rings (courtyards):
// 7 of 1512 rings in the Manhattan sample are holes; their walls are still drawn.
#include "bldg142.hpp"
#include "native_tile.hpp"   // DecodeError
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <zlib.h>

namespace iosmaps {
namespace {

const std::int16_t kLut[512] = {
#include "bldg142_lut.inc"
};

class Arith {
public:
    Arith(const std::uint8_t* b, std::size_t n) : b_(b), n_(n) {
        for (int i = 0; i < 4; ++i) value_ = (value_ << 8) | byte(i);
    }
    int bin(std::uint16_t* ctx, int i) {
        renorm();
        const std::uint32_t p = ctx[i];
        const std::uint32_t split = ((range_ >> 16) * p) & 0xffff0000u;
        const int bit = value_ >= split ? 1 : 0;
        if (bit) { value_ -= split; range_ -= split; } else range_ = split;
        ctx[i] = static_cast<std::uint16_t>(p + kLut[((p >> 7) & 0x1fe) + bit]);
        return bit;
    }
    int bypass() {
        renorm();
        const std::uint32_t split = (range_ >> 1) & 0x7fff0000u;
        const int bit = value_ >= split ? 1 : 0;
        if (bit) { value_ -= split; range_ -= split; } else range_ = split;
        return bit;
    }
private:
    std::uint32_t byte(std::size_t i) const { return i < n_ ? b_[i] : 0xffu; }
    void renorm() {
        while (range_ <= 0x40000000u) {
            value_ <<= 1; range_ <<= 1;
            if (--left_ == 0) { value_ |= (byte(pos_ + 1) << 8) | byte(pos_ + 2); pos_ += 2; left_ = 16; }
        }
    }
    const std::uint8_t* b_; std::size_t n_;
    std::uint32_t range_ = 0xffff0000u, value_ = 0;
    std::size_t pos_ = 3; int left_ = 16;
};

// TMC13 DualLutCoder<true> state + decode (cache 16, LUT 32, maxHist/maxPeriod 1024, period 16 -> min(5p>>2, max)).
class DualLut {
public:
    bool reset = false;
    DualLut() {
        for (int i = 0; i < 256; ++i) {
            cacheToIndex_[i] = i < 16 ? i : -1; hist_[i] = i < 32 ? 1 : 0; lutToIndex_[i] = i < 32 ? i : -1;
        }
        for (int i = 0; i < 16; ++i) cacheToSymbol_[i] = i;
        for (int i = 0; i < 32; ++i) lutToSymbol_[i] = i;
        ctx_.fill(0x8000); ctxIdx_.fill(0x8000);
    }
    int decode(Arith& a) {
        int sym;
        if (a.bin(ctx_.data(), 0)) {
            std::uint16_t* c = ctxIdx_.data();
            int b0 = a.bin(c, 0), b1, b2, b3, b4;
            if (b0) { b1 = a.bypass(); b2 = a.bypass(); b3 = a.bypass(); b4 = a.bypass(); }
            else {
                b1 = a.bin(c, 1);
                if (b1) { b2 = a.bypass(); b3 = a.bypass(); b4 = a.bypass(); }
                else {
                    b2 = a.bin(c, 2);
                    if (b2) { b3 = a.bypass(); b4 = a.bypass(); }
                    else { b3 = a.bin(c, 3); b4 = a.bin(c, 4); }
                }
            }
            sym = lutToSymbol_[(b0 << 4) | (b1 << 3) | (b2 << 2) | (b3 << 1) | b4];
        } else {
            if (a.bin(ctx_.data(), 1)) {
                int idx = 0;
                for (int i = 0; i < 4; ++i) idx |= a.bypass() << i;
                sym = cacheToSymbol_[idx];
            } else {
                sym = 0;
                for (int i = 0; i < 8; ++i) sym |= a.bin(ctx_.data(), 2) << i;
            }
            cachePush(sym);
        }
        lutPush(sym);
        return sym;
    }
private:
    void lutPush(int sym) {
        if (++hist_[sym] == kMax) for (auto& h : hist_) h >>= 1;
        if (--until_ == 0) update();
    }
    void update() {
        period_ = std::min((5 * period_) >> 2, kMax); until_ = period_;
        std::array<std::uint32_t, 256> keys;
        for (int k = 0; k < 256; ++k) keys[k] = ((~static_cast<std::uint32_t>(hist_[k]) & 0xffffffu) << 8) + k;
        std::partial_sort(keys.begin(), keys.begin() + 32, keys.end());
        for (int k = 0; k < 32; ++k) lutToIndex_[lutToSymbol_[k]] = -1;
        for (int k = 0; k < 32; ++k) { const int s = keys[k] & 255; lutToSymbol_[k] = s; lutToIndex_[s] = k; }
        if (reset) {
            reset = false; hist_.fill(0);
            for (int k = 0; k < 32; ++k) hist_[lutToSymbol_[k]] = 1;
        }
    }
    void cachePush(int sym) {
        const int index = cacheToIndex_[sym];
        const int i0 = static_cast<int>(cacheLast_ % 16); cacheLast_++;
        const int sym0 = cacheToSymbol_[i0];
        std::swap(cacheToIndex_[sym], cacheToIndex_[sym0]);
        if (index == -1) cacheToSymbol_[i0] = sym;
        else std::swap(cacheToSymbol_[i0], cacheToSymbol_[index]);
    }
    static constexpr int kMax = 1024;
    std::array<int, 256> cacheToIndex_{}, hist_{}, lutToIndex_{};
    std::array<int, 16> cacheToSymbol_{};
    std::array<int, 32> lutToSymbol_{};
    std::uint64_t cacheLast_ = 0;
    int period_ = 16, until_ = 16;
    std::array<std::uint16_t, 3> ctx_{};     // lutHit, cacheHit, symbolBit
    std::array<std::uint16_t, 5> ctxIdx_{};  // lutIndex[5]
};

struct Point { std::int32_t x, y, z; };

std::vector<Point> decode_slice(const std::uint8_t* data, std::size_t size, unsigned depth, std::uint32_t count, bool dup) {
    if (depth == 0 || depth > 31) throw DecodeError("bldg octree depth");
    Arith a(data, size); DualLut dl; std::uint16_t dupCtx[2] = {0x8000, 0x8000};
    std::vector<Point> nodes{{0, 0, 0}}, next;
    for (unsigned level = 0; level + 1 < depth; ++level) {
        dl.reset = true;
        next.clear();
        for (const auto& n : nodes) {
            const int occ = dl.decode(a);
            for (int i = 0; i < 8; ++i)
                if (occ >> i & 1) next.push_back({(n.x << 1) | (i >> 2 & 1), (n.y << 1) | (i >> 1 & 1), (n.z << 1) | (i & 1)});
        }
        if (next.size() > count) throw DecodeError("bldg octree exceeds point count");
        nodes.swap(next);
    }
    std::vector<Point> out;
    std::int64_t budget = count;
    dl.reset = true;
    for (const auto& n : nodes) {
        const int occ = dl.decode(a);
        for (int i = 0; i < 8; ++i) {
            if (!(occ >> i & 1)) continue;
            std::int64_t repeat = 0;
            if (dup && !a.bin(dupCtx, 0)) {
                int k = 0; std::int64_t pre = 0;
                while (a.bin(dupCtx, 1) && k <= 0x1e) { pre |= std::int64_t{1} << k; ++k; }
                std::int64_t suf = 0;
                for (int j = k - 1; j >= 0; --j) suf |= std::int64_t{a.bypass()} << j;
                repeat = pre + suf + 1;
            }
            budget -= repeat + 1;
            if (budget < 0) throw DecodeError("bldg point budget exceeded");
            const Point p{(n.x << 1) | (i >> 2 & 1), (n.y << 1) | (i >> 1 & 1), (n.z << 1) | (i & 1)};
            out.insert(out.end(), static_cast<std::size_t>(repeat + 1), p);
        }
    }
    return out;
}

// MSB-first bit reader with Exp-Golomb ue/se (gcl::gpcc HlsIo).
class Bits {
public:
    Bits(const std::uint8_t* b, std::size_t n) : b_(b), n_(n) {}
    std::uint32_t u(unsigned width) {
        std::uint64_t v = 0;
        for (unsigned i = 0; i < width; ++i) {
            if ((p_ >> 3) >= n_) throw DecodeError("bldg bits exhausted");
            v = (v << 1) | ((b_[p_ >> 3] >> (7 - (p_ & 7))) & 1); ++p_;
        }
        return static_cast<std::uint32_t>(v);
    }
    std::uint32_t ue() {
        unsigned zeros = 0;
        while (u(1) == 0) if (++zeros > 31) throw DecodeError("bldg ue overflow");
        return static_cast<std::uint32_t>(((std::uint64_t{1} << zeros) | u(zeros)) - 1);
    }
    std::int32_t se() {
        const std::uint32_t k = ue();
        return (k & 1) ? static_cast<std::int32_t>((k + 1) / 2) : -static_cast<std::int32_t>(k / 2);
    }
    std::size_t alignedBytes() const { return (p_ + 7) >> 3; }
private:
    const std::uint8_t* b_; std::size_t n_; std::size_t p_ = 0;
};

struct AttrDesc { std::uint32_t dims, bits, label; };
struct Sps { std::int32_t origin[3]{}; std::vector<AttrDesc> attrs; };

Sps parse_sps(const std::uint8_t* b, std::size_t n) {
    Bits r(b, n); Sps s;
    r.u(24); r.u(8);
    // Bounding-box flag (Impl +0x34): when 0 the origin and the 4 box fields are absent and the origin stays 0.
    // Verified 2026-12-04 by running iOS GeoServices gpcc Impl::decode (emu_gpcc_hdr.py) on s73 z15 9652/12303.
    if (r.u(1)) {
        for (auto& o : s.origin) o = r.se();
        r.ue(); r.ue(); r.ue(); r.ue();
    }
    r.u(32); r.ue();
    const std::uint32_t count = r.ue();
    if (count > 64) throw DecodeError("bldg attribute count");
    for (std::uint32_t i = 0; i < count; ++i) {
        AttrDesc d{};
        d.dims = r.ue(); r.ue(); d.bits = r.ue(); r.ue(); r.ue(); r.ue(); r.u(1);
        const bool known = r.u(1) != 0;
        d.label = known ? r.ue() : r.u(32);
        if (d.dims == 0 || d.dims > 4 || d.bits > 32) throw DecodeError("bldg attribute shape");
        s.attrs.push_back(d);
    }
    return s;
}

std::uint32_t le32(const std::uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (std::uint32_t{p[3]} << 24); }

// lambda $_5 (TLV 254). records: point + spr01/02/03 per building, in point order.
struct Record { Point p; std::uint32_t a1, a2, a3; };

std::uint32_t egk_bypass(Arith& a, int k) {
    std::uint32_t v = 0;
    while (a.bypass()) { v += 1u << k; if (++k > 30) throw DecodeError("bldg egk overflow"); }
    std::uint32_t s = 0;
    for (int j = k - 1; j >= 0; --j) s |= static_cast<std::uint32_t>(a.bypass()) << j;
    return v + s;
}
std::uint32_t egk_ctx(Arith& a, int prefix, int k, std::uint16_t* ctx) {
    std::uint32_t v = 0; int i = prefix;
    while (true) {
        i = i != 0 ? i - 1 : 0;
        if (!a.bin(ctx, i)) break;
        v += 1u << k; if (++k > 30) throw DecodeError("bldg egk overflow");
    }
    std::uint32_t s = 0;
    for (int j = k - 1; j >= 0; --j) s |= static_cast<std::uint32_t>(a.bypass()) << j;
    return v + s;
}
std::int64_t signed_delta(Arith& a, std::uint32_t v) { return v == 0 ? 0 : (a.bypass() ? std::int64_t{v} : -std::int64_t{v}); }

std::vector<std::uint32_t> decode_topology(const std::uint8_t* payload, std::size_t size, const std::vector<Record>& records,
                                           const std::int32_t origin[3], std::uint8_t byte0) {
    const int shift = (byte0 >> 4) & 3;
    const bool f47e = (byte0 >> 3) & 1, f47f = (byte0 >> 2) & 1, f480 = ((byte0 & 0x40) == 0) && ((byte0 >> 1) & 1);
    Arith a(payload, size);
    std::uint16_t c[9]; std::fill(std::begin(c), std::end(c), 0x8000);   // ctx @0x440..0x450
    std::uint16_t cxy[8], cz[5];
    std::fill(std::begin(cxy), std::end(cxy), 0x8000); std::fill(std::begin(cz), std::end(cz), 0x8000);
    auto bin = [&](int k) { return a.bin(c, k); };   // k: 0=0x440 1=0x442 2=0x444 3=0x446 4=0x448 .. 8=0x450
    const std::int64_t ox = origin[0], oy = origin[1], oz = origin[2];
    std::vector<std::uint32_t> out;
    for (const auto& r : records) {
        bool first = true;
        std::uint32_t parts = 1 + bin(1);
        if (parts > 1) parts += egk_bypass(a, 1);
        if (parts > 4096) throw DecodeError("bldg part count");
        out.insert(out.end(), {parts, 0, 0, 0, r.a1 & 0xffffu, 0});
        std::int64_t lo = 0; bool firstPart = true;
        for (std::uint32_t part = 0; part < parts; ++part) {
            const std::size_t pidx = out.size();
            out.insert(out.end(), {0, 0, static_cast<std::uint32_t>(r.a2 + r.p.z + oz), static_cast<std::uint32_t>(lo)});
            if (!first) {
                if (f47f) out[pidx + 2] = static_cast<std::uint32_t>(out[pidx + 2] + signed_delta(a, egk_bypass(a, 1)));
                if (f480) out[pidx + 3] = static_cast<std::uint32_t>(out[pidx + 3] + signed_delta(a, egk_bypass(a, 1)));
            }
            if (f47e) out[pidx + 1] = static_cast<std::uint32_t>(bin(0));
            const std::uint32_t rings = bin(2) ? 1 + egk_bypass(a, 1) : 0;
            if (rings > 4096) throw DecodeError("bldg ring count");
            out[pidx] = rings;
            std::int64_t zmax = 0;
            for (std::uint32_t ring = 0; ring <= rings; ++ring) {
                std::int64_t px = ox + r.p.x, py = oy + r.p.y, pz = oz + r.p.z;
                std::uint32_t extra;
                if (bin(4)) extra = 0 + bin(3);
                else if (bin(5)) extra = 2 + bin(3);
                else if (bin(6)) extra = 4 + bin(3);
                else if (bin(7)) extra = 6 + bin(3);
                else if (bin(8)) extra = 8 + bin(3);
                else extra = 8 + egk_bypass(a, 2);
                const std::uint32_t nv = 3 + extra;
                if (nv > 65536) throw DecodeError("bldg ring size");
                out.push_back(nv);
                for (std::uint32_t v = 0; v < nv; ++v) {
                    std::int64_t vx, vy, vz;
                    if (first) { first = false; vx = px; vy = py; vz = pz; }
                    else {
                        const std::int64_t dx = signed_delta(a, egk_ctx(a, 8, 2, cxy));
                        const std::int64_t dy = signed_delta(a, egk_ctx(a, 8, 2, cxy));
                        const std::int64_t dz = signed_delta(a, egk_ctx(a, 5, 1, cz));
                        px += dx; py += dy; pz += dz; vx = px; vy = py; vz = pz;
                    }
                    out.insert(out.end(), {static_cast<std::uint32_t>(vx << shift), static_cast<std::uint32_t>(vy << shift),
                                           static_cast<std::uint32_t>(vz)});
                    const std::int64_t zs = static_cast<std::int32_t>(static_cast<std::uint32_t>(vz));
                    if (zmax <= zs) zmax = zs;
                }
            }
            if (firstPart) { lo = zmax - r.a3; out[pidx + 3] = static_cast<std::uint32_t>(lo); firstPart = false; }
        }
    }
    return out;
}

std::vector<std::uint8_t> inflate_chapter(const std::uint8_t* b, std::size_t n) {
    // Byte 0 is the chapter's compression flag: 1 = zlib (size + stream follow), 0 = stored as-is. Seen 2026-12-04 on
    // z15 9659/12311 (1981-byte chapter, flag 0, payload starts with the same header as inflated chapters).
    if (n >= 1 && b[0] == 0) return std::vector<std::uint8_t>(b + 1, b + n);
    if (n < 5) throw DecodeError("bldg chapter prefix");
    if (b[0] != 1) throw DecodeError("bldg chapter compression");
    std::size_t capacity = std::max<std::size_t>(le32(b + 1), 4096);
    if (capacity > (64u << 20)) capacity = 64u << 20;
    for (int attempt = 0; attempt < 6; ++attempt) {
        std::vector<std::uint8_t> out(capacity);
        uLongf len = static_cast<uLongf>(out.size());
        const int rc = uncompress(out.data(), &len, b + 5, static_cast<uLong>(n - 5));
        if (rc == Z_OK) { out.resize(len); return out; }
        if (rc != Z_BUF_ERROR) throw DecodeError("bldg chapter inflate");
        capacity *= 4;
    }
    throw DecodeError("bldg chapter too large");
}

}  // namespace

PointCloud decode_point_cloud(const std::uint8_t* data, std::size_t size) {
    PointCloud pc; Sps sps; bool haveSps = false, dup = true; std::size_t at = 0;
    std::vector<Point> points;
    while (at + 5 <= size) {
        const std::uint8_t type = data[at];
        const std::uint32_t len = (std::uint32_t{data[at + 1]} << 24) | (data[at + 2] << 16) | (data[at + 3] << 8) | data[at + 4];
        at += 5;
        if (len > size - at) throw DecodeError("gpcc tlv length");
        const std::uint8_t* pl = data + at; at += len;
        if (type == 0) { sps = parse_sps(pl, len); haveSps = true; pc.attrs.clear(); for (const auto& d : sps.attrs) pc.attrs.push_back({d.dims, d.bits, d.label, {}}); }
        else if (type == 1) { Bits r(pl, len); r.ue(); r.ue(); r.u(1); r.u(1); dup = r.u(1) == 0; }
        else if (type == 2) {
            Bits r(pl, len);
            for (int i = 0; i < 7; ++i) r.ue();
            const std::uint32_t depth = r.ue(), count = r.ue();
            const std::size_t hdr = r.alignedBytes();
            if (count > (1u << 22)) throw DecodeError("gpcc point count");
            points = decode_slice(pl + hdr, len - hdr, depth, count, dup);
        } else if (type == 4) {
            if (!haveSps) throw DecodeError("gpcc attribute before SPS");
            Bits r(pl, len); r.ue(); const std::uint32_t idx = r.ue(); r.ue();
            if (idx >= pc.attrs.size()) throw DecodeError("gpcc attribute index");
            auto& a = pc.attrs[idx];
            Bits v(pl + r.alignedBytes(), len - r.alignedBytes());
            a.values.clear(); a.values.reserve(points.size() * a.dims);
            for (std::size_t i = 0; i < points.size() * a.dims; ++i) a.values.push_back(v.u(a.bits));
        }
    }
    pc.points.reserve(points.size());
    for (const auto& p : points) pc.points.push_back({p.x, p.y, p.z});
    return pc;
}

BuildingTopology building_topology(const std::uint8_t* raw, std::size_t size) {
    BuildingTopology t;
    if (size < 29) throw DecodeError("bldg chapter header");
    const std::uint32_t version = le32(raw);
    if (version < 0x10 || version > 0x14) throw DecodeError("bldg chapter version");
    const std::uint8_t* q = raw + 4;
    std::uint16_t xyBits; std::memcpy(&xyBits, q, 2);
    std::memcpy(&t.xyScaleBits, q + 2, 2); std::memcpy(&t.xyOffset, q + 4, 4);
    std::memcpy(&t.zMin, q + 8, 2); std::memcpy(&t.zMax, q + 10, 2); std::memcpy(&t.zDiv, q + 12, 4);
    std::uint16_t zBits; std::memcpy(&zBits, q + 16, 2);
    std::memcpy(&t.zScaleBits, q + 18, 2); std::memcpy(&t.zOffset, q + 20, 4);
    if (t.xyScaleBits == 0 || t.xyScaleBits > 31 || t.zScaleBits == 0 || t.zScaleBits > 31) throw DecodeError("bldg dequant");
    std::size_t p = 28; std::uint64_t n = 0; int s = 0;
    while (true) {
        if (p >= size || s > 28) throw DecodeError("bldg block length");
        const std::uint8_t b = raw[p++]; n |= std::uint64_t{b & 0x7fu} << s; s += 7;
        if (b < 0x80) break;
    }
    if (n == 0 || n > size - p) throw DecodeError("bldg block size");
    // Purpose: decode _readMaterials(..., true), whose records OMIT the flags byte
    // used by chapter 100. Invocation: after the exact G-PCC span. Contract: u16
    // count, then u64 ID, u8 attribute count and (u16,u32) pairs; reject truncated
    // tables before indexing. MAP topology/colour/mesh bytes remain unchanged.
    // Verification: sample tail is 44 bytes, two IDs and two attributes per ID.
    std::size_t materialAt = p + static_cast<std::size_t>(n);
    auto materialNeed = [&](std::size_t bytes) {
        if (bytes > size - materialAt) throw DecodeError("bldg material table truncated");
    };
    materialNeed(2);
    const unsigned materialCount = raw[materialAt] | (unsigned(raw[materialAt + 1]) << 8);
    materialAt += 2;
    for (unsigned m = 0; m < materialCount; ++m) {
        materialNeed(9);
        std::uint64_t id = 0;
        for (unsigned k = 0; k < 8; ++k) id |= std::uint64_t(raw[materialAt++]) << (8 * k);
        const unsigned attributes = raw[materialAt++];
        materialNeed(attributes * 6);
        BuildingMaterialBinding binding;binding.id=id;
        for(unsigned a=0;a<attributes;a++) {
            const auto key=std::uint32_t(raw[materialAt])|(std::uint32_t(raw[materialAt+1])<<8);
            const auto value=le32(raw+materialAt+2);materialAt+=6;
            binding.attributes[key]=value;
        }
        t.materialBindings.push_back(std::move(binding));
        t.materialIds.push_back(id);
    }
    if (materialAt != size) throw DecodeError("bldg material table trailing bytes");
    const std::uint8_t* blk = raw + p;
    const std::uint8_t byte0 = blk[0];
    std::size_t at = 0;
    while (at < n && blk[at] < 0x80) ++at;
    ++at;
    Sps sps; bool haveSps = false, dup = true;
    std::vector<Point> points;
    std::vector<std::uint32_t> a1, a2, a3, hasColour;
    const std::uint8_t* topo = nullptr; std::size_t topoSize = 0;
    while (at + 5 <= n) {
        const std::uint8_t type = blk[at];
        const std::uint32_t len = (std::uint32_t{blk[at + 1]} << 24) | (blk[at + 2] << 16) | (blk[at + 3] << 8) | blk[at + 4];
        at += 5;
        if (len > n - at) throw DecodeError("bldg tlv length");
        const std::uint8_t* pl = blk + at; at += len;
        if (type == 0) { sps = parse_sps(pl, len); haveSps = true; }
        else if (type == 1) {
            Bits r(pl, len); r.ue(); r.ue(); r.u(1); r.u(1);
            dup = r.u(1) == 0;   // GPS +0x14: set = duplicate counts off
        } else if (type == 2) {
            Bits r(pl, len);
            for (int i = 0; i < 7; ++i) r.ue();
            const std::uint32_t depth = r.ue(), count = r.ue();
            const std::size_t hdr = r.alignedBytes();
            if (count > (1u << 22)) throw DecodeError("bldg point count");
            points = decode_slice(pl + hdr, len - hdr, depth, count, dup);
        } else if (type == 4) {
            if (!haveSps) throw DecodeError("bldg attribute before SPS");
            Bits r(pl, len); r.ue(); const std::uint32_t idx = r.ue(); r.ue();
            if (idx >= sps.attrs.size()) throw DecodeError("bldg attribute index");
            const AttrDesc d = sps.attrs[idx];
            Bits v(pl + r.alignedBytes(), len - r.alignedBytes());
            std::vector<std::uint32_t>* dst = d.label == 0x73707201u ? &a1 : d.label == 0x73707202u ? &a2
                                             : d.label == 0x73707203u ? &a3 : d.label == 0x73707216u ? &hasColour : nullptr;
            const bool colour = d.label == 0x73707214u && d.dims == 3;
            for (std::size_t i = 0; i < points.size(); ++i)
                for (std::uint32_t k = 0; k < d.dims; ++k) {
                    const std::uint32_t value = v.u(d.bits);
                    if (dst && k == 0) dst->push_back(value);
                    if (colour) t.rgb.push_back(static_cast<std::uint8_t>(value));
                }
        } else if (type == 254) { topo = pl; topoSize = len; }
    }
    if (!haveSps || topo == nullptr) return t;
    std::vector<Record> records(points.size());
    for (std::size_t i = 0; i < points.size(); ++i)
        records[i] = {points[i], i < a1.size() ? a1[i] : 0, i < a2.size() ? a2[i] : 0, i < a3.size() ? a3[i] : 0};
    t.stream = decode_topology(topo, topoSize, records, sps.origin, byte0);
    for (const auto& record : records) {
        const auto index = record.a1 & 0xffffu;
        if (index >= t.materialIds.size()) throw DecodeError("bldg material index");
        t.buildingMaterials.push_back(t.materialIds[index]);
    }
    if (t.rgb.size() != points.size() * 3) t.rgb.clear();
    // spr16 (1 bit) = colour present. On 4 tiles every building with spr16 == 0 had spr14 == 0,0,0 (153 of 3873),
    // so those keep no colour of their own: mark them with the reserved value 0,0,1 for the mesh's default colour.
    if (!t.rgb.empty() && hasColour.size() == points.size())
        for (std::size_t i = 0; i < points.size(); ++i)
            if (hasColour[i] == 0) { t.rgb[i * 3] = 0; t.rgb[i * 3 + 1] = 0; t.rgb[i * 3 + 2] = 1; }
    return t;
}

namespace {
struct V2 { float x, y, z = 0; };   // XY tile units, y up; optional absolute Z in destination tile units
float cross(V2 a, V2 b, V2 c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }
bool inside(V2 p, V2 a, V2 b, V2 c) { return cross(a, b, p) >= 0 && cross(b, c, p) >= 0 && cross(c, a, p) >= 0; }

// Ear clipping of one simple ring (any winding); appends index triples into ring. O(n^2), rings are small.
void triangulate(const std::vector<V2>& ring, std::vector<std::uint32_t>& tris) {
    const std::size_t n = ring.size();
    if (n < 3) return;
    double area = 0;
    for (std::size_t i = 0; i < n; ++i) { const V2 a = ring[i], b = ring[(i + 1) % n]; area += double(a.x) * b.y - double(b.x) * a.y; }
    std::vector<std::uint32_t> idx(n);
    for (std::size_t i = 0; i < n; ++i) idx[i] = static_cast<std::uint32_t>(area >= 0 ? i : n - 1 - i);   // CCW
    std::size_t guard = 0;
    while (idx.size() > 3 && guard++ < n * n) {
        bool clipped = false;
        for (std::size_t i = 0; i < idx.size(); ++i) {
            const std::uint32_t ia = idx[(i + idx.size() - 1) % idx.size()], ib = idx[i], ic = idx[(i + 1) % idx.size()];
            const V2 a = ring[ia], b = ring[ib], c = ring[ic];
            if (cross(a, b, c) <= 0) continue;
            bool ear = true;
            for (std::uint32_t j : idx)
                if (j != ia && j != ib && j != ic && inside(ring[j], a, b, c)) { ear = false; break; }
            if (!ear) continue;
            tris.insert(tris.end(), {ia, ib, ic});
            idx.erase(idx.begin() + static_cast<long>(i));
            clipped = true; break;
        }
        if (!clipped) break;   // degenerate/self-touching ring: leave the rest unfilled rather than draw wrong triangles
    }
    if (idx.size() == 3) tris.insert(tris.end(), {idx[0], idx[1], idx[2]});
}

// 12-byte vertex (see bldg142.hpp): int16 x, y = tile units * 16384 (range -2..2), uint16 height in decimetres,
// u8 face, u8 pad, u8 r, g, b, u8 pad. Little-endian, uploaded to GL as is.
void put(std::vector<std::uint8_t>& out, const V2& p, float h, const std::uint8_t* rgb, float shade, std::uint8_t face,
         const MeshPlacement& at) {
    auto q16 = [](double v) { return static_cast<std::int16_t>(std::lround(std::max(-32768.0, std::min(32767.0, v * 16384)))); };
    const std::int16_t x = q16(at.offsetX + p.x * at.scale), y = q16(at.offsetY + p.y * at.scale);
    const std::uint16_t dm = static_cast<std::uint16_t>(std::lround(std::max(0.f, std::min(6553.5f, h)) * 10));
    const std::size_t o = out.size(); out.resize(o + 12);
    std::memcpy(out.data() + o, &x, 2); std::memcpy(out.data() + o + 2, &y, 2); std::memcpy(out.data() + o + 4, &dm, 2);
    out[o + 6] = face; out[o + 7] = 0;
    for (int k = 0; k < 3; ++k) out[o + 8 + k] = static_cast<std::uint8_t>(std::min(255.f, rgb[k] * shade + 0.5f));
    out[o + 11] = 0;
}
}  // namespace

void building_mesh(const std::vector<std::uint8_t>& tile, const MeshPlacement& placement, std::vector<std::uint8_t>& out,
                   std::vector<std::uint8_t>* terrain) {
    building_mesh_bound(tile,placement,out,terrain,nullptr);
}
void building_mesh_bound(const std::vector<std::uint8_t>& tile,const MeshPlacement& placement,
                         std::vector<std::uint8_t>& out,std::vector<std::uint8_t>* terrain,
                         std::vector<BuildingMaterialBinding>* bindings) {
    if (tile.size() < 8) throw DecodeError("bldg tile header");
    const unsigned count = tile[6] | (tile[7] << 8);
    const std::uint8_t* chapter = nullptr; std::size_t chapterSize = 0;
    for (unsigned i = 0; i < count; ++i) {
        const std::size_t e = 8 + std::size_t{i} * 10;
        if (e + 10 > tile.size()) throw DecodeError("bldg tile directory");
        const unsigned tag = tile[e] | (tile[e + 1] << 8);
        const std::uint32_t off = le32(&tile[e + 2]), size = le32(&tile[e + 6]);
        if (off > tile.size() || size > tile.size() - off) throw DecodeError("bldg tile chapter range");
        if (tag == 142) { chapter = tile.data() + off; chapterSize = size; }
    }
    if (chapter == nullptr) return;
    const auto raw = inflate_chapter(chapter, chapterSize);
    const BuildingTopology t = building_topology(raw.data(), raw.size());
    const std::uint64_t bindingBase=bindings?bindings->size():0;
    if(bindings)bindings->insert(bindings->end(),t.materialBindings.begin(),t.materialBindings.end());
    const double xyScale = 1.0 / double(std::uint64_t{1} << (t.xyScaleBits - 1));
    const double metresPerRaw = double(t.zMax - t.zMin) / double(std::uint64_t{1} << (t.zScaleBits - 1));
    // Purpose: one shared absolute datum for roofs and each ring vertex, not a
    // sampled ground clamp. Invocation: optional terrain output on the tile worker.
    // Contract: header metres -> destination tile units using zDiv and placement;
    // legacy output/footprints stay byte-identical. Verification: real-tile host gate.
    if (terrain && (!std::isfinite(t.zDiv) || t.zDiv <= 0)) throw DecodeError("bldg z divisor");
    auto absolute = [&](std::int32_t raw) {
        return static_cast<float>((t.zMin + (double(t.zOffset) + raw) * metresPerRaw) / t.zDiv * placement.scale);
    };
    // Default building colour (no spr14, or spr16 == 0): OUR neutral grey, not read from Apple's STYL.
    const std::uint8_t grey[3] = {216, 213, 207};
    const auto& s = t.stream;
    std::size_t i = 0, building = 0;
    std::vector<V2> ring; std::vector<std::uint32_t> tris;
    auto need = [&](std::size_t words) { if (words > s.size() - i) throw DecodeError("bldg stream truncated"); };
    while (i < s.size()) {
        need(6);
        const std::uint32_t parts = s[i], materialIndex=s[i+4]; i += 6;
        const std::uint8_t* rgb = t.rgb.size() >= (building + 1) * 3 ? &t.rgb[building * 3] : grey;
        if (rgb[0] == 0 && rgb[1] == 0 && rgb[2] == 1) rgb = grey;
        ++building;
        for (std::uint32_t part = 0; part < parts; ++part) {
            need(4);
            const std::uint32_t rings = s[i]; const std::int32_t roofRaw = static_cast<std::int32_t>(s[i + 2]); i += 4;
            // Ground = lowest ring vertex of the part (vertex z follows terrain); roof = h0. Pass 1 finds the ground.
            std::size_t scan = i; std::int32_t ground = INT32_MAX, base = INT32_MIN; bool anyZ = false;
            for (std::uint32_t r = 0; r <= rings; ++r) {
                if (scan >= s.size()) throw DecodeError("bldg stream truncated");
                const std::uint32_t nv = s[scan++];
                if (std::size_t{nv} * 3 > s.size() - scan) throw DecodeError("bldg stream truncated");
                for (std::uint32_t v = 0; v < nv; ++v) {
                    ground = std::min(ground, static_cast<std::int32_t>(s[scan + v * 3 + 2]));
                    base = std::max(base, static_cast<std::int32_t>(s[scan + v * 3 + 2]));
                    if (s[scan + v * 3 + 2] != 0) anyZ = true;
                }
                scan += std::size_t{nv} * 3;
            }
            // Parts whose ring vertices ALL have raw z 0 (no terrain height) are skipped (Claude 2026-12-04, user: tall thin
            // grey "stick" in Central Park 3D, nothing in Flyover). Host scan: they are 3-vertex ~1 m triangles on exact 1/8-tile
            // grid points with roof ~61 m (CP z15 9651/12312: 5 of 577; CN Tower tile: 4 of 107; 9651/12313: 0 of 1260); every
            // real building carries terrain z. OUR filter from that evidence - iOS's own rule for them is NOT REA-confirmed.
            if (!anyZ && !terrain) { i = scan; continue; }
            const float roof = static_cast<float>(std::max(0.0, double(roofRaw - ground) * metresPerRaw));
            const float roofZ = terrain ? absolute(roofRaw) : 0;
            // Purpose: carry DaVinci albedo identity, AO reference and outward normal
            // only in the 3D stream. Contract: 32 bytes = legacy12, Z4, base4, ID8,
            // snorm8 normal3 + pad. MAP's original put() output stays byte-identical.
            // Invocation: terrain mesh emission. Verification: real-tile byte probe.
            V2 normal{0, 0, 1};
            auto emit = [&](const V2& p, float h, float z, float shade, std::uint8_t face) {
                const auto before = out.size();
                put(out, p, h, rgb, shade, face, placement);
                if (terrain) {
                    terrain->insert(terrain->end(), out.begin() + before, out.end());
                    const auto at = terrain->size(); terrain->resize(at + 20, 0);
                    std::memcpy(terrain->data() + at, &z, 4);
                    const float elevation = absolute(base);
                    std::memcpy(terrain->data() + at + 4, &elevation, 4);
                    const auto material = bindings?bindingBase+materialIndex:t.buildingMaterials[building - 1];
                    std::memcpy(terrain->data() + at + 8, &material, 8);
                    const float components[] = {normal.x, normal.y, normal.z};
                    for (int k = 0; k < 3; ++k)
                        (*terrain)[at + 16 + k] = static_cast<std::uint8_t>(static_cast<std::int8_t>(std::lround(components[k] * 127)));
                }
                if (!anyZ || roof <= 0) out.resize(before);
            };
            for (std::uint32_t r = 0; r <= rings; ++r) {
                const std::uint32_t nv = s[i++];
                ring.clear();
                for (std::uint32_t v = 0; v < nv; ++v, i += 3)
                    ring.push_back({static_cast<float>((t.xyOffset + double(static_cast<std::int32_t>(s[i]))) * xyScale),
                                    static_cast<float>((t.xyOffset + double(static_cast<std::int32_t>(s[i + 1]))) * xyScale),
                                    terrain ? absolute(static_cast<std::int32_t>(s[i + 2])) : 0});
                if (ring.size() > 1 && ring.front().x == ring.back().x && ring.front().y == ring.back().y) ring.pop_back();
                if ((!terrain && roof <= 0) || ring.size() < 2) continue;
                double area = 0;
                for (std::size_t e = 0; e < ring.size(); ++e) {
                    const auto a = ring[e], b = ring[(e + 1) % ring.size()];
                    area += double(a.x) * b.y - double(b.x) * a.y;
                }
                // Walls: one quad per edge, ground (0 m) to roof. Shade by edge direction (fixed light, NOT Apple's).
                for (std::size_t e = 0; e < ring.size(); ++e) {
                    const V2 a = ring[e], b = ring[(e + 1) % ring.size()];
                    const float dx = b.x - a.x, dy = b.y - a.y, len = std::sqrt(dx * dx + dy * dy);
                    if (len <= 0) continue;
                    const float outward = (area >= 0 ? 1.f : -1.f) * (r == 0 ? 1.f : -1.f);
                    normal = {outward * dy / len, -outward * dx / len, 0};
                    const float shade = 0.62f + 0.22f * std::fabs(dx / len) + 0.08f * (dy / len);
                    emit(a, 0, a.z, shade, 1); emit(b, 0, b.z, shade, 1);
                    emit(b, roof, roofZ, shade, 1); emit(a, 0, a.z, shade, 1);
                    emit(b, roof, roofZ, shade, 1); emit(a, roof, roofZ, shade, 1);
                }
                if (r != 0) continue;   // roof from the outer ring only (holes not cut, see header)
                tris.clear(); triangulate(ring, tris);
                normal = {0, 0, 1};
                for (std::uint32_t k : tris) emit(ring[k], roof, roofZ, 1.08f, 0);
            }
        }
    }
}

}  // namespace iosmaps
