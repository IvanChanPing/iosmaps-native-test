// tmesh.cpp — C++ port (Claude 2026-11-30) of Apple GeoServices gcl::tmesh::DecoderImpl as called by
// geo::codec::decompressMeshData 0x192f93cc4: the arithmetic-coded triangle meshes of DaVinci3D (VMP4 tag 100) mesh list B,
// i.e. the PINE road bed / sidewalk / divider / terrain surfaces of style-58 tiles.
// What: header (0x20 bytes) -> optional xyz offset + raw-bit widths -> one adaptive binary arithmetic-coded stream that
// interleaves triangle-fan connectivity (decompressTFanConnectivity) and predicted+residual positions (decompressGeometry,
// decodeResidual modes 3/4), traversed in creation order (decompress) or by a 64-bucket vertex priority queue
// (decompressAdaptiveTraversal + decodeIndex). The second stream partitions triangles into named submeshes;
// stable grouping is required before DaVinci material references can select their geometry.
// Verification: the python twin /tmp/iosmaps-claude/tmesh_port.py reproduces Apple's own code (run under Unicorn,
// emu_tmesh.py) exactly on 36/36 real blobs (z17 38592/49264 + 38593/49264, z15 9648/12316: every position, every
// triangle); this C++ is checked against that python output (/tmp/iosmaps-claude/tmesh_check).
// Why: without it the iOS street surface (grey road bed, sidewalks) cannot be drawn from Apple data.
#include "tmesh.hpp"
#include "native_tile.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <limits>

namespace iosmaps {
namespace {
#include "tmesh_lut.inc"   // gcl::ArithmeticDecoder::probUpdateLutInterleaved 0x1932a4d08 (512 x int16, Apple bytes)

struct AC {  // gcl::ArithmeticDecoder (DecoderImpl+0xa90)
    const std::uint8_t* d = nullptr; std::size_t n = 0, pos = 3; std::uint32_t value = 0, range = 0xffff0000u; int left = 16;
    void init(const std::uint8_t* data, std::size_t size) {
        d = data; n = size; pos = 3; range = 0xffff0000u; left = 16; value = 0;
        for (std::size_t i = 0; i < 4; ++i) value = (value << 8) | (i < n ? d[i] : 0xffu);
    }
    std::uint32_t next() { ++pos; return pos < n ? d[pos] : 0xffu; }
    void renorm() {
        if (range > 0x40000000u) return;
        for (;;) {
            value <<= 1;
            if (--left == 0) { const auto hi = next() << 8; const auto lo = next(); value |= hi | lo; left = 16; }
            const auto r = range; range <<= 1;
            if (!(r < 0x20000001u)) break;
        }
    }
    int bit(std::uint16_t& p) {
        renorm();
        const std::uint32_t split = ((range >> 16) * p) & 0xffff0000u;
        const int b = split <= value;
        if (b) { value -= split; range -= split; } else range = split;
        p = static_cast<std::uint16_t>(p + kProbUpdateLut[((p >> 7) & 0x1fe) + b]);
        return b;
    }
    int bypass() {
        renorm();
        const std::uint32_t split = (range >> 1) & 0x7fff0000u;
        const int b = split <= value;
        if (b) { value -= split; range -= split; } else range = split;
        return b;
    }
    std::uint32_t expgolomb(int k, std::uint16_t& ctx) {  // ArithmeticDecoder::decodeExpGolomb
        std::uint32_t acc = 0;
        for (;;) {
            const int b = bit(ctx);
            if (!b || k > 0x1e) {
                std::uint32_t v = 0;
                while (k) { --k; v |= std::uint32_t(bypass()) << k; }
                return v + acc;
            }
            acc |= 1u << (k & 31); ++k;
        }
    }
    std::int32_t signed_expgolomb(std::uint16_t& sign, std::uint16_t& mag) {  // decodeSignedExpGolomb (k = 0)
        auto v = static_cast<std::int32_t>(expgolomb(0, mag));
        if (v && !bit(sign)) v = -v;
        return v;
    }
};

// gcl::tmesh::ACContext: separate heap vectors A zero flag, B sign, C 3x64 binary tree, D EG context, K EG order (init 6).
struct ACContext {
    std::uint16_t A[3], B[3], C[3][64], D[3]; int K[3];
    ACContext() {
        std::fill(&A[0], &A[0] + 3, std::uint16_t(0x8000)); std::fill(&B[0], &B[0] + 3, std::uint16_t(0x8000));
        std::fill(&C[0][0], &C[0][0] + 192, std::uint16_t(0x8000)); std::fill(&D[0], &D[0] + 3, std::uint16_t(0x8000));
        K[0] = K[1] = K[2] = 6;
    }
};

using V3 = std::array<std::int32_t, 3>;

struct Decoder {
    int nV = 0, nT = 0, ee0 = 0, ee4 = 0, adaptive = 0, ee9 = 0, eea = 0, eec = 0;
    int widths[3] = {0, 0, 0}; std::int32_t offset[3] = {0, 0, 0};
    AC ac;
    std::uint16_t ctx[0xd0];                 // DecoderImpl inline contexts at byte offsets 0x800..0x99f
    ACContext acc[2];                        // context sets at 0x978 (plain prediction) / 0x9f0 (extended prediction)
    std::vector<V3> pos, B0, C8, tri; std::vector<std::array<int, 4>> R; std::vector<int> val;
    std::vector<std::array<int, 3>> E; std::vector<int> buckets[64]; int count = 0, fc = -1;
    int tri_n = 0, next_v = 0;
    std::uint16_t& c(int off) { return ctx[(off - 0x800) / 2]; }
    int bitc(int off) { return ac.bit(c(off)); }

    V3 residual(int mode, int set) {  // DecoderImpl::decodeResidual 0x1905f21b8 (modes 3 and 4)
        V3 out{0, 0, 0};
        if (mode == 3) {
            for (int i = 0; i < 3; ++i) {
                std::uint32_t v = 0;
                for (int j = 0; j < widths[i]; ++j) v += std::uint32_t(ac.bypass()) << j;
                out[i] = std::int32_t(v);
            }
            return out;
        }
        if (mode != 4) throw DecodeError("tmesh residual mode not ported");
        ACContext& a = acc[set];
        for (int i = 0; i < 3; ++i) {
            if (!ac.bit(a.A[i])) continue;
            const int positive = ac.bit(a.B[i]);
            std::uint32_t v = 0; int node = 0;
            for (int lvl = 0; lvl < 6; ++lvl) {
                v = (v << 1) | std::uint32_t(ac.bit(a.C[i][node]));
                node = (1 << (lvl + 1)) - 1 + int(v);
            }
            if (v == 0x3f) {
                const int k = a.K[i];
                v = ac.expgolomb(k, a.D[i]) + 0x3f;
                const std::int32_t t = std::int32_t(v) >> (k & 31);
                if (k == 0 || t != 0) { if (t >= 2) a.K[i] = k + 1; } else a.K[i] = k - 1;
            }
            out[i] = positive ? std::int32_t(v + 1) : std::int32_t(~v);
        }
        return out;
    }

    void geometry(int v) {  // DecoderImpl::decompressGeometry 0x1905598f8
        const int a = B0[v][0], b = B0[v][1], cc = B0[v][2];
        std::array<std::int64_t, 3> pred{0, 0, 0}; int set = 0;
        if (ee4 == 2 && C8[v][2] != -1) {
            const int a2 = C8[v][0], b2 = C8[v][1], c2 = C8[v][2];
            const int t0 = bitc(0x970), t1 = bitc(0x970 + 2 * (t0 ? 2 : 1)), sel = (t1 << 1) | t0;
            for (int i = 0; i < 3; ++i) {
                const std::int64_t pa = pos[a][i], pb = pos[b][i], pc = pos[cc][i], qa = pos[a2][i], qb = pos[b2][i], qc = pos[c2][i];
                if (sel == 0) pred[i] = pa + pb - pc;
                else if (sel == 1) pred[i] = qa + qb - qc;
                else if (sel == 2) pred[i] = (pb + qb) - (pa + qa) / 2;
                else pred[i] = ((pb + qb) * 2 + (pa + qa) / 2 - (pc + qc)) / 3;
            }
            set = 1;
        } else if ((ee4 == 1 || ee4 == 2) && cc != -1) {
            for (int i = 0; i < 3; ++i) pred[i] = std::int64_t(pos[a][i]) + pos[b][i] - pos[cc][i];
        } else if (b != -1) {
            for (int i = 0; i < 3; ++i) pred[i] = (std::int64_t(pos[a][i]) + pos[b][i]) / 2;
        } else if (a != -1) {
            for (int i = 0; i < 3; ++i) pred[i] = pos[a][i];
        } else if (eec) {
            pos[v] = residual(3, 0);
            return;
        }
        const V3 r = residual(ee0, set);
        for (int i = 0; i < 3; ++i) pos[v][i] = std::int32_t(std::uint32_t(std::uint64_t(pred[i] + r[i])));
    }

    int decode_index(int ref) {  // DecoderImpl::decodeIndex (adaptive traversal)
        if (!bitc(0x8be)) return ref + ac.signed_expgolomb(c(0x8e0), c(0x8e2));
        int b = 0;
        for (int lvl = 0; lvl < 6; ++lvl) b |= bitc(0x8e8 + 2 * ((1 << lvl) - 1 + b)) << lvl;
        const int s0 = bitc(0x968), s1 = bitc(0x968 + 2 * (s0 ? 2 : 1));
        std::uint32_t slot = std::uint32_t((s1 << 1) | s0);
        if (slot == 3) slot = ac.expgolomb(0, c(0x96e)) + 3;
        if (slot >= buckets[b].size()) throw DecodeError("tmesh decodeIndex slot");
        return buckets[b][slot];
    }

    int state(int u) const {
        const int a = R[u][0], b = R[u][1];
        return (b != -1 ? 2 : 0) + (a != -1 ? 1 : 0) + ((a != -1 && a == b) ? 1 : 0);
    }

    // DecoderImpl::decompressTFanConnectivity 0x1905f364c: returns fan size; fills L (fan vertices), F (new flags), typ
    int tfan(int f, int st, std::vector<int>& L, std::vector<char>& F, int& typ) {
        const int C = 0x80c + st * 0x10;
        if (bitc(C)) typ = 0;
        else {
            const int b1 = bitc(C + 2), b2 = bitc(C + (b1 ? 6 : 4)), t = (b2 << 1) | b1, b3 = bitc(C + (t | 4) * 2);
            typ = b3 ? t + 5 : t + 1;
        }
        static const bool kFlags[9][4] = {{1, 0, 0, 1}, {1, 0, 1, 0}, {1, 0, 0, 0}, {0, 1, 0, 1}, {0, 1, 0, 0},
                                          {0, 0, 0, 1}, {0, 0, 1, 0}, {0, 1, 1, 0}, {0, 0, 0, 0}};
        const bool firstKnown = kFlags[typ][0], firstNew = kFlags[typ][1], lastNew = kFlags[typ][2], lastIsA8 = kFlags[typ][3];
        int vi;
        if (ee9 && adaptive) { const int pr = E[f][0]; vi = pr > 0x30 ? 15 : (std::max(pr, 19) - 19) >> 1; }
        else vi = val[f] <= 6 ? val[f] : 7;
        const int base = 0x85c + vi * 6;
        const int c1 = bitc(base), c2 = bitc(base + (c1 ? 4 : 2));
        int n = (c2 << 1) | c1;
        if (n == 3) n = int(ac.expgolomb(0, c(0x8bc))) + 3;
        if (n < 0 || nT - tri_n <= n) throw DecodeError("tmesh tfan triangle overflow");
        const int last = n + 1;
        L.assign(std::size_t(n) + 2, -2); F.assign(std::size_t(n) + 2, 0);
        F[0] = firstNew; F[last] = lastNew;
        const int a8 = R[f][0];
        if (firstKnown) L[0] = R[f][1];
        else if (!firstNew) L[0] = adaptive ? decode_index(f - 1) : f - 1 + ac.signed_expgolomb(c(0x8e0), c(0x8e2));
        if (n != 0) {
            if (bitc(0x8e4)) {
                for (int j = 1; j < std::max(last, 2); ++j) F[j] = 1;
            } else if (last == 2) {
                F[1] = 0;
                L[1] = adaptive ? decode_index(nV) : nV - int(ac.expgolomb(0, c(0x8e2)));
            } else {
                for (int j = 1; j < std::max(last, 2); ++j) {
                    F[j] = char(bitc(0x8e6));
                    if (!F[j]) L[j] = adaptive ? decode_index(nV) : nV - int(ac.expgolomb(0, c(0x8e2)));
                }
            }
        }
        if (lastIsA8) L[last] = a8;
        else if (!lastNew) L[last] = adaptive ? decode_index(f + 1) : f + 1 + ac.signed_expgolomb(c(0x8e0), c(0x8e2));
        if (typ == 3 || typ == 5) { for (int j = last; j >= 0; --j) if (F[j]) L[j] = next_v++; }
        else for (int j = 0; j <= last; ++j) if (F[j]) L[j] = next_v++;
        for (int j = 0; j <= last; ++j) if (L[j] < 0 || L[j] >= nV) throw DecodeError("tmesh tfan index");
        const auto Rf = R[f];
        if (typ < 3) {
            int prev = Rf[1], opp = Rf[2];
            for (int j = 1; j <= last; ++j) { const int p2 = prev; prev = L[j]; if (F[j]) B0[L[j]] = {f, p2, opp}; opp = p2; }
            if (typ == 0 && F[n]) C8[L[n]] = {f, Rf[0], Rf[3]};
        } else if (typ == 3 || typ == 5) {
            int i13 = Rf[3], i14 = Rf[0];
            for (int j = n; j >= 0; --j) { const int i20 = L[j]; if (F[j]) B0[i20] = {f, i14, i13}; i13 = i14; i14 = i20; }
        } else {
            int i13 = -1, i14 = -1;
            for (int j = 0; j <= last; ++j) { const int i20 = L[j]; if (F[j]) B0[i20] = {f, i14, i13}; i13 = i14; i14 = i20; }
        }
        if (nT < tri_n + last) throw DecodeError("tmesh tfan triangles exceed nT");
        for (int j = 1; j <= last; ++j) {
            const int a = L[j - 1], b = L[j];
            tri[tri_n++] = {f, a, b};
            R[b][1] = a; R[b][2] = f; R[a][0] = b; R[a][3] = f;
            if (!(adaptive && ee9)) { ++val[a]; ++val[b]; }
        }
        return n + 2;
    }

    void alloc() {
        pos.assign(nV, V3{0, 0, 0}); B0.assign(nV, V3{-1, -1, -1}); C8.assign(nV, V3{-1, -1, -1});
        R.assign(nV, {-1, -1, -1, -1}); val.assign(nV, 0); tri.assign(nT, V3{0, 0, 0}); E.assign(nV, {0, -1, -1});
        for (auto& b : buckets) b.clear();
    }

    void geometry_fan(int size, int typ, const std::vector<int>& L, const std::vector<char>& F) {
        if (typ == 3 || typ == 5) { for (int j = size - 1; j >= 0; --j) if (F[j]) geometry(L[j]); }
        else for (int j = 0; j < size; ++j) if (F[j]) geometry(L[j]);
    }

    void decompress() {  // DecoderImpl::decompress 0x192f78d50
        alloc();
        int head = 0, last_center = -1;
        std::vector<int> L; std::vector<char> F;
        for (int v = 0; v < nV; ++v) {
            if (v != next_v) continue;
            ++next_v;
            B0[v][0] = eec ? -1 : last_center;
            geometry(v);
            while (head < next_v) {
                const int u = head; last_center = u;
                int st = state(u);
                if (bitc(0x800 + 2 * st)) for (;;) {
                    int typ; const int size = tfan(u, st, L, F, typ);
                    geometry_fan(size, typ, L, F);
                    st = state(u);
                    if (!bitc(0x80a)) break;
                }
                head = u + 1;
            }
        }
    }

    void push(int v) {
        const int b = std::min(E[v][0], 0x3f);
        fc = std::max(fc, b);
        E[v][1] = b; E[v][2] = int(buckets[b].size()); buckets[b].push_back(v); ++count;
    }
    void fix_top() { while (fc >= 0 && buckets[fc].empty()) --fc; }
    int pop() {
        const int u = buckets[fc].back(); buckets[fc].pop_back(); E[u][2] = -1;
        if (--count == 0) fc = -1; else fix_top();
        return u;
    }
    void remove(int x) {
        auto& lst = buckets[E[x][1]]; const int i = E[x][2];
        if (i != int(lst.size()) - 1) { std::swap(lst[i], lst.back()); E[lst[i]][2] = i; }
        lst.pop_back(); E[x][2] = -1;
        if (--count == 0) fc = -1; else fix_top();
    }
    // priority increment of one fan-edge endpoint (flag eea): d2 = centre - endpoint, d1 = edge direction away from it
    static std::int64_t angle_inc(const std::int64_t d2[3], const std::int64_t d1[3]) {
        const std::int64_t dot = d2[0] * d1[0] + d2[1] * d1[1] + d2[2] * d1[2];
        if (dot == 0) return 0x10;
        const std::int64_t c1 = std::llabs(d2[2] * d1[1] - d2[1] * d1[2]), c2 = std::llabs(d2[0] * d1[2] - d2[2] * d1[0]),
                           c3 = std::llabs(d2[1] * d1[0] - d2[0] * d1[1]);
        const std::int64_t norm = (c2 <= c1 && c3 <= c1) ? c1 + ((c2 + c3) >> 2) : std::max(c2, c3) + ((c1 + std::min(c2, c3)) >> 2);
        if (dot < 0) { const std::int64_t den = norm - dot; return (den ? (-dot * 16) / den : 0) + 0x10; }
        const std::int64_t den = norm + dot;
        return den ? (norm * 16) / den : 0;
    }

    void decompress_adaptive() {  // DecoderImpl::decompressAdaptiveTraversal 0x192f78014
        alloc(); count = 0; fc = -1;
        int last_center = -1;
        std::vector<int> L; std::vector<char> F;
        for (int v = 0; v < nV; ++v) {
            if (v != next_v) continue;
            ++next_v;
            B0[v][0] = eec ? -1 : last_center;
            geometry(v);
            push(v);
            while (count) {
                const int u = pop(); last_center = u;
                int st = state(u);
                if (!bitc(0x800 + 2 * st)) continue;
                for (;;) {
                    int typ; const int size = tfan(u, st, L, F, typ);
                    geometry_fan(size, typ, L, F);
                    for (int j = 1; j < size; ++j) {
                        const int x = L[j - 1], y = L[j];
                        std::int64_t ia = 8, ib = 8;
                        if (eea) {
                            std::int64_t d1[3], d2[3], e[3], nd1[3];
                            for (int k = 0; k < 3; ++k) {
                                d1[k] = std::int64_t(pos[y][k]) - pos[x][k]; d2[k] = std::int64_t(pos[u][k]) - pos[x][k];
                                e[k] = std::int64_t(pos[u][k]) - pos[y][k]; nd1[k] = -d1[k];
                            }
                            ia = angle_inc(d2, d1); ib = angle_inc(e, nd1);
                        }
                        E[x][0] += int(ia); E[y][0] += int(ib);
                        if (E[x][0] < 0 || E[y][0] < 0) throw DecodeError("tmesh negative priority");
                    }
                    for (int j = 0; j < size; ++j) {
                        const int x = L[j];
                        if (!F[j]) { if (E[x][2] >= 0) { remove(x); push(x); } }
                        else push(x);
                    }
                    st = state(u);
                    if (!bitc(0x80a)) break;
                }
            }
        }
    }
};

std::uint32_t le32(const std::uint8_t* p) { std::uint32_t v; std::memcpy(&v, p, 4); return v; }

// mgcl::polyline::Decoder::decompressPositions 0x19078cea0 -> gcl::polyline::DecoderImpl::decompressPositions 0x192f7b140
// (position mode 3) + DecoderImpl::decodeResidual 0x19078d268 (binarization 1 = tmesh mode-4 tree + escape, 2 = signed
// Exp-Golomb per component with adaptive order). Same arithmetic decoder and LUT as tmesh. Python twin
// /tmp/iosmaps-claude/polyline_port.py == Apple's own code under Unicorn (emu_poly.py) on 3/3 real blobs (z17 x2, z15:
// every point, strip length and mesh count).
struct PolyDecoder {
    AC ac; int binar = 0; ACContext acc[2]; std::uint16_t scale_ctx[31]; std::uint16_t cm = 0x8000, cs = 0x8000;
    PolyDecoder() { std::fill(std::begin(scale_ctx), std::end(scale_ctx), std::uint16_t(0x8000)); }
    std::int32_t sexpgolomb(int k, std::uint16_t& sign, std::uint16_t& mag) {
        auto v = static_cast<std::int32_t>(ac.expgolomb(k, mag));
        if (v && !ac.bit(sign)) v = -v;
        return v;
    }
    V3 residual(int set) {
        V3 out{0, 0, 0};
        ACContext& a = acc[set];
        if (binar == 2) {
            for (int i = 0; i < 3; ++i) {
                const int k = a.K[i];
                const std::int32_t v = sexpgolomb(k, a.B[i], a.D[i]);
                const std::uint32_t t = std::uint32_t(std::abs(v)) >> (k & 31);
                if (k == 0 || t != 0) { if (t > 1) a.K[i] = k + 1; } else a.K[i] = k - 1;
                out[i] = v;
            }
            return out;
        }
        if (binar != 1) throw DecodeError("polyline residual binarization not ported");
        for (int i = 0; i < 3; ++i) {
            if (!ac.bit(a.A[i])) continue;
            const int positive = ac.bit(a.B[i]);
            std::uint32_t v = 0; int node = 0;
            for (int lvl = 0; lvl < 6; ++lvl) {
                v = (v << 1) | std::uint32_t(ac.bit(a.C[i][node]));
                node = (1 << (lvl + 1)) - 1 + int(v);
            }
            if (v == 0x3f) {
                const int k = a.K[i];
                v = ac.expgolomb(k, a.D[i]) + 0x3f;
                const std::int32_t t = std::int32_t(v) >> (k & 31);
                if (k == 0 || t != 0) { if (t >= 2) a.K[i] = k + 1; } else a.K[i] = k - 1;
            }
            out[i] = positive ? std::int32_t(v + 1) : std::int32_t(~v);
        }
        return out;
    }
    std::vector<int> counts(int n, int k, std::uint16_t& ctx) {  // strips per mesh (k0 0) / points per strip (k0 6)
        std::vector<int> out;
        for (int i = 0; i < n; ++i) {
            const std::int32_t v = static_cast<std::int32_t>(ac.expgolomb(k, ctx));
            out.push_back(v + 1);
            const std::uint32_t t = std::uint32_t(std::abs(v)) >> (k & 31);
            k += t > 1 ? 1 : ((t == 0 && k != 0) ? -1 : 0);
        }
        return out;
    }
};
}  // namespace

Polyline decode_polyline(const std::uint8_t* data, std::size_t size) {
    static const int kScales[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                                    19, 23, 27, 31, 35, 39, 43, 47, 51, 55, 59, 63, 67, 71, 75, 79};  // 0x1932b7ec8
    if (size < 0x2f || le32(data) != 0xEE79C389u) throw DecodeError("polyline magic");
    if (data[8] != 0 || (data[9] != 1 && data[9] != 2)) throw DecodeError("polyline header variant");
    const std::uint32_t total = le32(data + 0xc);
    if (total > size || total < 0x2f) throw DecodeError("polyline size");
    const int nP = int(le32(data + 0x10) & 0x7fffffffu), nS = int(le32(data + 0x14) & 0x7fffffffu),
              nM = int(le32(data + 0x18) & 0x7fffffffu);
    if (nP > (1 << 20) || nS > nP || nM > nS) throw DecodeError("polyline counts");
    if (data[0x1d] != 3) throw DecodeError("polyline position mode not ported");
    std::int32_t offset[3];
    std::memcpy(offset, data + 0x20, 12);
    const std::uint8_t* s = data + 0x2f; std::size_t n = total - 0x2f;
    if (data[9] == 1) {
        if (n < 4) throw DecodeError("polyline stream");
        const std::uint32_t len = le32(s);
        if (len > n - 4) throw DecodeError("polyline stream length");
        s += 4; n = len;
    }
    auto dec = std::make_unique<PolyDecoder>();
    PolyDecoder& d = *dec;
    d.binar = data[0x1c];
    d.ac.init(s, n);
    Polyline out;
    out.strips_per_mesh = d.counts(nM, 0, d.cm);
    out.strip_len = d.counts(nS, 6, d.cs);
    std::vector<V3> P(std::size_t(nP), V3{0, 0, 0});
    int strip = 0, inner = 0;
    for (int i = 0; i < nP; ++i) {
        if (i == 0) P[0] = d.residual(1);
        else {
            const V3 prev = P[std::size_t(i - 1)];
            if (i - 1 != 0 && inner != 0 && prev != P[std::size_t(i - 2)]) {
                const V3 prev2 = P[std::size_t(i - 2)];
                int v = 0, node = 0;
                for (int lvl = 0; lvl < 5; ++lvl) { v = (v << 1) | d.ac.bit(d.scale_ctx[node]); node = (1 << (lvl + 1)) - 1 + v; }
                const int sc = kScales[v];
                const V3 r = d.residual(0);
                for (int k = 0; k < 3; ++k) {
                    const std::int32_t dd = std::int32_t(std::uint32_t(prev[k] - prev2[k]) * std::uint32_t(sc));
                    const std::int32_t ext = dd >= 0 ? (dd + 4) >> 3 : -((4 - dd) >> 3);
                    P[std::size_t(i)][k] = std::int32_t(std::uint32_t(prev[k]) + std::uint32_t(ext) + std::uint32_t(r[k]));
                }
            } else {
                const V3 r = d.residual(inner == 0 ? 1 : 0);
                for (int k = 0; k < 3; ++k) P[std::size_t(i)][k] = std::int32_t(std::uint32_t(prev[k]) + std::uint32_t(r[k]));
            }
        }
        if (strip >= nS) throw DecodeError("polyline strip overflow");
        if (++inner == out.strip_len[std::size_t(strip)]) { ++strip; inner = 0; }
    }
    out.points.resize(std::size_t(nP));
    for (int i = 0; i < nP; ++i)
        for (int k = 0; k < 3; ++k) out.points[std::size_t(i)][k] = std::int32_t(std::uint32_t(P[std::size_t(i)][k]) + std::uint32_t(offset[k]));
    return out;
}

// Vertex attribute chunks (UVs / normals) that follow the positions chunk in one mesh blob.
// Port of decompressVertexAttributes 0x1bfbd58bc + decodeVertexAttributesAC 0x1bfbd616c (prediction mode 2) and
// decodeResidual 0x1bfbdbc1c (n components), from the Python twin dvas_parse.py decode_attribute, which Codex session
// 01a242fb checked against GeoServices run under Unicorn (emu_tmesh.py): statue 1108ef63941704e8 and CN Tower, every
// UV and normal integer equal. Predictions reuse the connectivity predictor tables (B0 = pred, C8 = pred2).
// Any unsupported variant (pred mode != 2, flag, >3 components, bad CRC) stops attribute decoding; positions still stand.
static std::uint32_t crc32_msb(const std::uint8_t* d, std::size_t n) {
    std::uint32_t c = 0xffffffffu;
    for (std::size_t i = 0; i < n; ++i) {
        c ^= std::uint32_t(d[i]) << 24;
        for (int k = 0; k < 8; ++k) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : (c << 1);
    }
    return c;
}

static std::array<std::int32_t, 3> attr_residual(AC& ac, int binz, ACContext* acc, const std::uint8_t* bits, int nc) {
    std::array<std::int32_t, 3> out{0, 0, 0};
    if (binz == 3) {
        for (int i = 0; i < nc; ++i) {
            std::uint32_t v = 0;
            for (int j = 0; j < bits[i]; ++j) v += std::uint32_t(ac.bypass()) << j;
            out[i] = std::int32_t(v);
        }
        return out;
    }
    ACContext& a = *acc;
    if (binz == 2) {
        for (int i = 0; i < nc; ++i) {
            const int k = a.K[i];
            std::int32_t v = std::int32_t(ac.expgolomb(k, a.D[i]));
            if (v && !ac.bit(a.B[i])) v = -v;
            const std::int32_t t = std::abs(v) >> k;
            if (k == 0 || t != 0) { if (t >= 2) a.K[i] = k + 1; } else a.K[i] = k - 1;
            out[i] = v;
        }
        return out;
    }
    if (binz != 0 && binz != 4) throw DecodeError("tmesh attribute binarization");
    for (int i = 0; i < nc; ++i) {
        if (!ac.bit(a.A[i])) continue;
        const int positive = ac.bit(a.B[i]);
        std::uint32_t m = 0;
        if (binz == 4) {
            int node = 0;
            for (int l = 0; l < 6; ++l) node = node * 2 + 1 + ac.bit(a.C[i][node]);
            m = std::uint32_t(node - 63);
            if (m == 63) {
                const int k = a.K[i];
                m = 63 + ac.expgolomb(k, a.D[i]);
                const std::uint32_t t = m >> (k & 31);
                if (k == 0 || t != 0) { if (t >= 2) a.K[i] = k + 1; } else a.K[i] = k - 1;
            }
        } else {
            for (int dd = 0; dd < 6; ++dd) m |= std::uint32_t(ac.bit(a.C[i][(1 << dd) - 1 + int(m)])) << dd;
            if (m == 63) m = 63 + ac.expgolomb(a.K[i], a.D[i]);
        }
        out[i] = positive ? std::int32_t(m + 1) : -std::int32_t(m + 1);
    }
    return out;
}

static void decode_attributes(const Decoder& d, const std::uint8_t* data, std::size_t off, std::size_t size, TMesh& out) {
    const int nv = d.nV;
    while (off + 0x20 <= size) {
        const std::uint8_t* h = data + off;
        if (le32(h) != 0xEEB6CC7Fu) return;
        const std::uint32_t csize = le32(h + 0xc);
        if (csize < 0x20 || csize > size - off) return;
        if (crc32_msb(h + 8, csize - 8) != le32(h + 4)) return;
        if (h[8] != 0 || h[9] < 5 || h[9] > 7) return;
        if (int(le32(h + 0x10) & 0x7fffffffu) != nv) return;
        static const int kGeo[18] = {1, 2, 3, 4, 5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 6, 7, 8};
        const int t = h[0x14], nc = h[0x16], binz = h[0x17], pm = h[0x18], flag = h[0x1a];
        if (nc < 1 || nc > 3 || pm != 2 || flag || binz == 0xff) return;
        std::size_t p = off + 0x20;
        if (p + 5 * std::size_t(nc) + 4 > off + csize) return;
        std::int32_t offs[3] = {0, 0, 0};
        for (int i = 0; i < nc; ++i) std::memcpy(&offs[i], data + p + 4 * i, 4);
        p += 4 * nc;
        const std::uint8_t* bits = data + p; p += nc;
        for (int i = 0; i < nc; ++i) if (bits[i] > 28) return;
        const std::uint32_t n = le32(data + p); p += 4;
        if (n > off + csize - p) return;
        AC ac; ac.init(data + p, n);
        auto accs = std::make_unique<ACContext[]>(3);
        std::uint16_t sel[3] = {0x8000, 0x8000, 0x8000};
        std::vector<std::array<std::int32_t, 3>> A(std::size_t(nv), {0, 0, 0});
        for (int v = 0; v < nv; ++v) {
            const int a = d.B0[v][0], b = d.B0[v][1], c = d.B0[v][2];
            const int dd = d.C8[v][0], e = d.C8[v][1], f = d.C8[v][2];
            std::array<std::int64_t, 3> pr{0, 0, 0}; ACContext* acc;
            if (f != -1) {
                const int b0 = ac.bit(sel[0]); const int b1 = ac.bit(sel[1 + b0]); const int s = b0 | (b1 << 1);
                for (int i = 0; i < nc; ++i) {
                    const std::int64_t Aa = A[a][i], Ab = A[b][i], Ac = A[c][i], Ad = A[dd][i], Ae = A[e][i], Af = A[f][i];
                    if (s == 0) pr[i] = Aa + Ab - Ac;
                    else if (s == 1) pr[i] = Ad + Ae - Af;
                    else if (s == 2) pr[i] = Ab + Ae - (Aa + Ad) / 2;
                    else pr[i] = ((Ab + Ae) * 2 + (Aa + Ad) / 2 - (Ac + Af)) / 3;
                }
                acc = &accs[2];
            } else if (c != -1) {
                for (int i = 0; i < nc; ++i) pr[i] = std::int64_t(A[a][i]) + A[b][i] - A[c][i];
                acc = &accs[2];
            } else if (b != -1) {
                for (int i = 0; i < nc; ++i) pr[i] = (std::int64_t(A[a][i]) + A[b][i]) / 2;
                acc = &accs[1];
            } else if (a != -1) {
                for (int i = 0; i < nc; ++i) pr[i] = A[a][i];
                acc = &accs[0];
            } else {
                A[v] = attr_residual(ac, 3, nullptr, bits, nc);
                continue;
            }
            const auto r = attr_residual(ac, binz, acc, bits, nc);
            for (int i = 0; i < nc; ++i) A[v][i] = std::int32_t(pr[i] + r[i]);
        }
        TMesh::Attribute at; at.geo_type = (t >= 1 && t <= 18) ? kGeo[t - 1] : 0; at.components = nc;
        at.values.reserve(std::size_t(nv) * nc);
        for (int v = 0; v < nv; ++v) for (int i = 0; i < nc; ++i) at.values.push_back(A[v][i] + offs[i]);
        out.attributes.push_back(std::move(at));
        off += csize;
    }
}

TMesh decode_tmesh(const std::uint8_t* data, std::size_t size) {
    if (size < 0x20 || le32(data) != 0xFAA28E71u) throw DecodeError("tmesh magic");
    if (data[8] != 0 || (data[9] & 0xfc) != 4) throw DecodeError("tmesh header variant");
    const std::uint32_t total = le32(data + 0xc);
    if (total > size || total < 0x20) throw DecodeError("tmesh size");
    auto dec = std::make_unique<Decoder>();
    Decoder& d = *dec;
    d.nV = int(le32(data + 0x10) & 0x7fffffffu); d.nT = int(le32(data + 0x14) & 0x7fffffffu);
    if (d.nV > (1 << 20) || d.nT > (1 << 21)) throw DecodeError("tmesh counts");
    d.ee0 = data[0x18]; d.ee4 = data[0x19];
    const int f = data[0x1a];
    d.adaptive = (f >> 1) & 1; d.ee9 = (f >> 2) & 1; d.eea = (f >> 3) & 1; d.eec = (f >> 5) & 1;
    std::size_t p = 0x20;
    if (total - p >= 12) for (int i = 0; i < 3; ++i) { std::int32_t o; std::memcpy(&o, data + p + 4 * i, 4); d.offset[i] = o; }
    p += 12;
    if (d.eec) {
        if (p + 3 > total) throw DecodeError("tmesh widths");
        for (int i = 0; i < 3; ++i) d.widths[i] = data[p + i];
        p += 3;
    }
    if (p + 4 > total) throw DecodeError("tmesh stream");
    const std::uint32_t n = le32(data + p);
    if (n > total - p - 4) throw DecodeError("tmesh stream length");
    d.ac.init(data + p + 4, n);
    std::fill(std::begin(d.ctx), std::end(d.ctx), std::uint16_t(0x8000));
    if (d.adaptive) d.decompress_adaptive(); else d.decompress();
    if (d.tri_n != d.nT || d.next_v != d.nV) throw DecodeError("tmesh incomplete");
    TMesh out;
    out.positions.resize(std::size_t(d.nV));
    for (int v = 0; v < d.nV; ++v)
        for (int i = 0; i < 3; ++i) out.positions[v][i] = std::int32_t(std::uint32_t(d.pos[v][i]) + std::uint32_t(d.offset[i]));
    out.triangles = std::move(d.tri);
    try { decode_attributes(d, data, total, size, out); } catch (const DecodeError&) { out.attributes.clear(); }
    // Purpose: preserve native submesh ownership instead of colouring a whole compressed mesh.
    // Invocation: positions/connectivity stream flag bit0, before material assignment.
    // Contract: cumulative signed IDs and stable counting-sort match retained native
    // decompressTriangleOrder/updateMappingInformation; each AC stream has its own length.
    // Pattern16 at0x1932ace70 was read: all eight uint16 entries are0x8000.
    // Evidence: ev_ec662114..., ev_645c1755..., ev_82b15bb6....
    // Verification: captured low/detail-zoom tile regressions; no new decompilation.
    if ((f & 1) != 0 && d.nT != 0) {
        p += 4 + n;
        if (p + 4 > total) throw DecodeError("tmesh missing partition stream");
        const auto length = le32(data + p);
        if (length > total - p - 4) throw DecodeError("tmesh partition stream length");
        AC order;
        order.init(data + p + 4, length);
        std::uint16_t nonzero = 0x8000, sign = 0x8000, escape = 0x8000, tree[64];
        std::fill(std::begin(tree), std::end(tree), std::uint16_t(0x8000));
        int k = 6;
        std::int64_t previous = 0;
        std::vector<std::int32_t> labels(static_cast<std::size_t>(d.nT));
        for (auto& label : labels) {
            if (order.bit(nonzero)) {
                const bool positive = order.bit(sign) != 0;
                std::uint32_t magnitude = 0;
                for (int level = 0; level < 6; ++level) {
                    const int index = (1 << level) - 1 + int(magnitude);
                    const auto bit = static_cast<std::uint32_t>(order.bit(tree[index]));
                    if (d.ee0 == 0) magnitude |= bit << level;
                    else magnitude = (magnitude << 1) | bit;
                }
                if (magnitude == 63) {
                    magnitude = order.expgolomb(k, escape) + 63;
                    if (d.ee0 != 0) {
                        const auto scaled = magnitude >> (k & 31);
                        if (k == 0 || scaled != 0) { if (scaled > 1) ++k; }
                        else --k;
                    }
                }
                previous += positive ? std::int64_t(magnitude) + 1 : -std::int64_t(magnitude) - 1;
            }
            if (previous < 0 || previous > std::numeric_limits<std::int32_t>::max()) {
                throw DecodeError("tmesh invalid submesh ID");
            }
            label = static_cast<std::int32_t>(previous);
        }
        const auto bounds = std::minmax_element(labels.begin(), labels.end());
        const auto low = *bounds.first, high = *bounds.second;
        if (std::int64_t(high) - low > d.nT) throw DecodeError("tmesh submesh range exceeds triangles");
        std::vector<std::size_t> offsets(static_cast<std::size_t>(high - low) + 2, 0);
        for (auto label : labels) ++offsets[static_cast<std::size_t>(label - low) + 1];
        for (std::size_t i = 1; i < offsets.size(); ++i) offsets[i] += offsets[i - 1];
        std::vector<V3> grouped(out.triangles.size());
        out.triangle_groups.resize(labels.size());
        for (std::size_t i = 0; i < labels.size(); ++i) {
            const auto destination = offsets[static_cast<std::size_t>(labels[i] - low)]++;
            grouped[destination] = out.triangles[i];
            out.triangle_groups[destination] = labels[i];
        }
        out.triangles = std::move(grouped);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// iOS DaVinci ground material raster (style-58 VMP4 chapter 155) — Claude 2026-12-07.
// What: mgcl::ints::IntDecompressor (GeoServices 0x1981304a4) with its four stage modes — 1 = gcl attribute stream
// (iarray bool for 1-bit stages, polyline attribute residuals otherwise), 2 = mgcl::muid, 3 = varints, 4 = bit-level
// fixed/Rice — and mgcl::raster::PolygonRasterDecoder<uint8_t>::decode (0x198132e68): region start + value + chain
// codes, then row-major fill. Line-for-line port of the python references /tmp/spr-re/intcodec.py + mraster.py
// (lev/vmp4-mesh ground spec), reusing this file's AC / ACContext / attr_residual (identical to tmesh_ref.py).
// Why: iOS colours the 3D ground (PINETerrain) per pixel from this raster -> material stack -> DvMt colours
// (md::MaterialRaster::updateStyleTextureIfNecessary 0x1b64d36bc; shader DaVinci::ground_fragment). Without it parks
// and cemeteries in Kittyhawk regions draw as the flat terrain colour (white).
// Verification: decode_material_raster == mraster.decode_chapter on real tiles (/tmp/cem host check); device UNVERIFIED.
namespace {
struct RasterBytes {
    const std::uint8_t* d; std::size_t n, p = 0;
    std::uint8_t u8() { if (p >= n) throw DecodeError("ground raster truncated"); return d[p++]; }
    std::uint64_t varint() {
        std::uint64_t v = 0;
        for (unsigned s = 0; s < 70; s += 7) { const auto c = u8(); v |= std::uint64_t(c & 0x7fu) << s; if (c < 0x80) return v; }
        throw DecodeError("ground raster varint");
    }
    std::pair<const std::uint8_t*, std::size_t> blob() {
        const auto len = varint();
        if (len > n - p) throw DecodeError("ground raster blob extent");
        const std::pair<const std::uint8_t*, std::size_t> out{d + p, std::size_t(len)};
        p += std::size_t(len);
        return out;
    }
};

std::uint32_t le32u(const std::uint8_t* b) { return std::uint32_t(b[0]) | std::uint32_t(b[1]) << 8 | std::uint32_t(b[2]) << 16 | std::uint32_t(b[3]) << 24; }

// mgcl::muid::Decoder::decEgk: EG0 whose unary prefix walks ctx[4], ctx[3], .., ctx[0], ctx[0], ...
std::uint64_t muid_egk(AC& ac, std::uint16_t* ctx) {
    int n = 0, ci = 5; std::uint64_t v = 0;
    for (;;) {
        ci = std::max(ci - 1, 0);
        if (!ac.bit(ctx[ci]) || n == 31) break;
        v += std::uint64_t(1) << n; ++n;
    }
    std::uint64_t s = 0;
    while (n) { --n; s |= std::uint64_t(ac.bypass()) << n; }
    return v + s;
}

std::vector<std::uint64_t> muid_decompress(const std::uint8_t* b, std::size_t n, std::size_t count) {
    if (n == 0) throw DecodeError("ground raster muid empty");
    const bool flag = b[0] & 1;
    AC ac; ac.init(b + 1, n - 1);
    std::uint16_t cIdx[5], cLen[5], tree[64], pz[2] = {0x8000, 0x10};
    std::fill(cIdx, cIdx + 5, std::uint16_t(0x8000)); std::fill(cLen, cLen + 5, std::uint16_t(0x8000));
    std::fill(tree, tree + 64, std::uint16_t(0x8000));
    std::vector<std::uint64_t> out(count, 0);
    std::int64_t idx = -1; std::uint64_t val = 0;
    for (std::size_t k = 0; k < count; ++k) {
        const auto d = muid_egk(ac, cIdx);
        idx += ac.bit(pz[0]) == 0 ? std::int64_t(d + 1) : -std::int64_t(d + 1);
        if (idx < 0 || std::uint64_t(idx) >= count) throw DecodeError("ground raster muid index");
        std::uint64_t v = 0;
        if (ac.bit(pz[1]) != 0) {
            const int len = int(muid_egk(ac, cLen) & 0x3f);
            v = 1;
            for (int j = len - 1; j >= 0; --j) v = v * 2 + std::uint64_t(ac.bit(tree[j]));
        }
        if (flag && (v & ~std::uint64_t(0xfffff))) val &= ~std::uint64_t(0xfffff);
        val += v;
        out[std::size_t(idx)] = val;
    }
    return out;
}

std::vector<std::uint64_t> iarray_bool(const std::uint8_t* b, std::size_t n, std::size_t count, int binz, int pred, int B) {
    if (pred != 0) throw DecodeError("ground raster iarray prediction");
    if (binz > 3) binz = 1;
    if (B == 1) {
        if (n < 4) throw DecodeError("ground raster iarray length");
        const auto len = le32u(b);
        if (len > n - 4) throw DecodeError("ground raster iarray extent");
        b += 4; n = len;
    }
    AC ac; ac.init(b, n);
    std::vector<std::uint64_t> out(count, 0);
    if (binz == 1) {
        std::uint16_t ctx = 0x8000;
        for (auto& v : out) v = std::uint64_t(ac.bit(ctx));
        return out;
    }
    if (binz != 3) throw DecodeError("ground raster iarray binarization");
    std::uint16_t ctx[2] = {0x8000, 0x8000}; int k[2] = {0, 0};
    std::int64_t run = -1; int cur = 1; bool first = true;
    for (auto& o : out) {
        if (run < 0) {
            if (first) { cur = ac.bypass(); first = false; } else cur ^= 1;
            const int kk = k[cur]; int len = kk; std::uint64_t v = 0;
            for (;;) {
                if (!ac.bit(ctx[cur]) || len > 30) break;
                v |= std::uint64_t(1) << len; ++len;
            }
            std::uint64_t s = 0;
            while (len) { --len; s |= std::uint64_t(ac.bypass()) << len; }
            const std::uint64_t value = v + s, t = value >> kk;
            if (kk == 0 || t != 0) { if (t > 1) k[cur] = kk + 1; } else k[cur] = kk - 1;
            run = std::int64_t(value);
        }
        o = std::uint64_t(cur); --run;
    }
    return out;
}

std::vector<std::int64_t> poly_attr1(const std::uint8_t* b, std::size_t n, std::size_t count, int binz, int pred, int A, int B) {
    if (pred != 0 && pred != 1) throw DecodeError("ground raster attribute prediction");
    if (n < 5) throw DecodeError("ground raster attribute header");
    const std::int32_t off = std::int32_t(le32u(b));
    const std::uint8_t width = b[4];
    const std::uint8_t* data = b + 5; std::size_t dn = n - 5;
    if (A == 0 && B == 1) {
        if (dn < 4) throw DecodeError("ground raster attribute length");
        const auto len = le32u(data);
        if (len > dn - 4) throw DecodeError("ground raster attribute extent");
        data += 4; dn = len;
    }
    AC ac; ac.init(data, dn);
    ACContext acc;
    const int rb = binz == 0 ? 0 : binz == 1 ? 4 : binz == 2 ? 2 : -1;
    if (rb < 0) throw DecodeError("ground raster attribute binarization");
    std::vector<std::int64_t> out(count);
    std::int64_t prev = 0;
    for (auto& o : out) {
        std::int64_t r = attr_residual(ac, rb, &acc, &width, 1)[0];
        if (pred == 1) { r = prev + r; prev = r; }
        o = r + off;
    }
    return out;
}

std::uint64_t stage_merge(std::uint64_t acc, std::uint64_t v, int code) {
    if (code >= 0x40) return v;
    const std::uint64_t mask = (std::uint64_t(1) << code) - 1;
    return (acc << code) | (v & mask);
}

// Bit-level stage (mode 4): MSB-first reader, sub 0 fixed width, 1 Rice, 2 two-Rice pair. Returns bytes consumed.
std::size_t bit_stage(const std::uint8_t* b, std::size_t n, std::size_t count, std::uint64_t off, int code, std::vector<std::uint64_t>& out) {
    std::size_t p = 0; const std::size_t total = n * 8;
    auto bit = [&]() -> std::uint64_t { if (p >= total) return 0; const auto v = (b[p >> 3] >> (7 - (p & 7))) & 1u; ++p; return v; };
    auto bits = [&](int k) { std::uint64_t v = 0; for (int i = 0; i < k; ++i) v = (v << 1) | bit(); return v; };
    auto unary = [&]() { std::uint64_t q = 0; while (p < total && bit() == 1) ++q; return q; };
    const auto sub = bits(3);
    if (sub == 0) {
        const int w = int(bits(5)) + 1;
        for (auto& o : out) o = stage_merge(o, off + bits(w), code);
    } else if (sub == 1) {
        const int k = int(bits(5));
        for (auto& o : out) { const auto q = unary(); o = stage_merge(o, off + ((q << k) | bits(k)), code); }
    } else if (sub == 2) {
        const int s = int(bits(5)), k1 = int(bits(5)), k2 = int(bits(5));
        for (auto& o : out) {
            auto q = unary(); const auto a = (q << k1) | bits(k1);
            q = unary(); const auto c = (q << k2) | bits(k2);
            o = stage_merge(o, off + ((a << s) + c), code);
        }
    } else throw DecodeError("ground raster bit stage");
    (void)count;
    return (p + 7) / 8;
}

std::vector<std::uint64_t> int_decompress(std::pair<const std::uint8_t*, std::size_t> in, std::size_t count, int A, int B) {
    RasterBytes r{in.first, in.second};
    const int stages = r.u8();
    if (stages < 1 || stages > 0x41) throw DecodeError("ground raster stage count");
    std::vector<int> codes(static_cast<std::size_t>(stages));
    for (auto& c : codes) c = r.u8();
    std::vector<std::uint64_t> out(count, 0);
    for (const int code : codes) {
        const int mode = r.u8();
        if (code == 0) throw DecodeError("ground raster sign stage not ported");
        // Every mode carries offset + length varints first (intcodec.py); modes 3/4 then consume their own bytes.
        const auto off = r.varint();
        const auto len = r.varint();
        if (mode == 4) {
            r.p += bit_stage(r.d + r.p, r.n - r.p, count, off, code, out);
            continue;
        }
        if (mode == 3) {
            for (auto& o : out) o = stage_merge(o, r.varint() + off, code);
            continue;
        }
        if (len > r.n - r.p) throw DecodeError("ground raster stage extent");
        const std::uint8_t* pay = r.d + r.p; r.p += std::size_t(len);
        if (mode == 1) {
            if (len < 2) throw DecodeError("ground raster stage header");
            const int binz = pay[0], pred = pay[1];
            if (code == 1) {
                const auto vals = iarray_bool(pay + 2, std::size_t(len) - 2, count, binz, pred, B);
                for (std::size_t i = 0; i < count; ++i) out[i] = (out[i] << 1) | ((off + vals[i]) & 1u);
            } else {
                const auto vals = poly_attr1(pay + 2, std::size_t(len) - 2, count, binz, pred, A, B);
                for (std::size_t i = 0; i < count; ++i) out[i] = stage_merge(out[i], off + std::uint64_t(vals[i]), code);
            }
        } else if (mode == 2) {
            const auto vals = muid_decompress(pay, std::size_t(len), count);
            for (std::size_t i = 0; i < count; ++i) out[i] = stage_merge(out[i], off + vals[i], code);
        } else throw DecodeError("ground raster stage mode");
    }
    return out;
}
}  // namespace

MaterialRaster decode_material_raster(const std::uint8_t* data, std::size_t size) {
    RasterBytes r{data, size};
    const int A = int(r.varint()), B = int(r.varint());
    MaterialRaster out;
    out.kind = r.u8();
    const auto nCounts = r.varint(), nIdsDeclared = r.varint(), nIds = r.varint(), nList = r.varint();
    (void)nIdsDeclared;
    if (nCounts > 256 || nIds > 65535 || nList > (1u << 20)) throw DecodeError("ground raster table size");
    const auto blobIds = r.blob(), blobCounts = r.blob(), blobList = r.blob();
    if (r.u8() != 2) throw DecodeError("ground raster encoding not ported");   // 2 = PolygonRasterDecoder
    const auto raster = r.blob();
    const auto ids = int_decompress(blobIds, std::size_t(nIds), A, B);
    const auto counts = int_decompress(blobCounts, std::size_t(nCounts), A, B);
    const auto list = int_decompress(blobList, std::size_t(nList), A, B);
    out.material_ids = ids;
    std::size_t at = 0;
    for (const auto c : counts) {
        if (c > list.size() - at) throw DecodeError("ground raster stack extent");
        std::vector<std::uint16_t> stack;
        for (std::uint64_t i = 0; i < c; ++i, ++at) {
            if (list[at] >= ids.size()) throw DecodeError("ground raster stack material index");
            stack.push_back(std::uint16_t(list[at]));
        }
        out.stacks.push_back(std::move(stack));
    }
    // PolygonRasterDecoder<uint8_t>::decode: header varints version, A, B, rows, stride, bits; regions; codes; 3 blobs.
    RasterBytes h{raster.first, raster.second};
    h.varint();
    const int rA = int(h.varint()), rB = int(h.varint());
    const auto H = h.varint(), W = h.varint(), bits = h.varint();
    const auto nReg = h.varint(), nCode = h.varint();
    if (W == 0 || H == 0 || W > 4096 || H > 4096 || bits != 8) throw DecodeError("ground raster dimensions");
    if (nReg > W * H || nCode > W * H * 4) throw DecodeError("ground raster region count");
    const auto sStarts = h.blob(), sVals = h.blob(), sCodes = h.blob();
    const auto starts = int_decompress(sStarts, std::size_t(nReg), rA, rB);
    const auto vals = int_decompress(sVals, std::size_t(nReg), rA, rB);
    const auto codes = int_decompress(sCodes, std::size_t(nCode), rA, rB);
    const std::size_t w = std::size_t(W), hgt = std::size_t(H), area = w * hgt;
    std::vector<std::uint8_t> img(area, 0), mark(area, 0);
    const std::int64_t step[8] = {0, std::int64_t(w), std::int64_t(w) - 1, std::int64_t(w) + 1,
                                  std::int64_t(w) - 2, std::int64_t(w) + 2, std::int64_t(w) - 3, std::int64_t(w) + 3};
    std::size_t ci = 0;
    for (std::size_t k = 0; k < starts.size(); ++k) {
        std::uint64_t pos = starts[k];
        for (;;) {
            if (pos >= area) throw DecodeError("ground raster chain position");
            img[pos] = std::uint8_t(vals[k] & 0xffu); mark[pos] = 1;
            if (ci >= codes.size()) throw DecodeError("ground raster chain codes");
            const auto c = codes[ci++];
            if (c == 0) break;
            if (c > 7) throw DecodeError("ground raster chain code");
            pos = std::uint64_t(std::int64_t(pos) + step[c]);
        }
    }
    for (std::size_t y = 0; y < hgt; ++y) {
        const std::size_t row = y * w;
        if (!mark[row] && y > 0) img[row] = img[row - w];
        std::uint8_t cur = img[row];
        for (std::size_t x = 1; x < w; ++x) {
            if (mark[row + x]) cur = img[row + x]; else img[row + x] = cur;
        }
    }
    for (const auto v : img) if (v >= out.stacks.size()) throw DecodeError("ground raster value without stack");
    out.width = int(w); out.height = int(hgt); out.pixels = std::move(img);
    return out;
}
}  // namespace iosmaps
