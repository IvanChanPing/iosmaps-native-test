// dvas.cpp — Apple DVas v20 library model decoder (Claude 2026-12-04, iOS 3D trees in the native test app MODE_3D).
//
// What: decodes the generic library models (trees: asset ids 0x1108000000000{05e,11e,11f,120,14d,14f} in Central Park)
// that style-58 ch100 tiles place with renderable transforms (dv3d.cpp TreeInstance).
// How: container grammar of VectorKit geo::codec::AssetDecoder::decodeAssetV20 0x1b6b2fea4 as written up in
// lev/vmp4-mesh research/dvas_v20_spec.md (CC BY-NC; grammar only, no code copied), confirmed here by parsing all six
// Central Park tree models to their exact last byte (claude-review/rea-trees/dvas_obj.cpp, models.png). Compressed meshes
// (vertex format flag 1) are gcl tmesh blobs decoded by tmesh.cpp; raw meshes are MSB-first bit-packed. Node transforms
// (T*R*S, quaternion x,y,z,w) are applied from each LOD's roots so parts come out in model space.
// UVs: tmesh attribute chunks (tmesh.cpp decode_attributes) or raw bit-packed, dequantized as buildAssetMesh does
// (dvas_parse.py build_mesh: uv = offset + q * scale; scale = explicit f32 (flag 0x10) else 1/(2^bits-1)). Normals stay
// ours (computed below): Apple's normals are decoded but not used.
// Embedded materials (varint != 0) are rejected: none of the six tree files has one.
#include "dvas.hpp"
#include "native_tile.hpp"
#include "tmesh.hpp"
#include <cmath>
#include <array>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>
#include <functional>

namespace iosmaps {
namespace {
struct R {
    const std::uint8_t* d; std::size_t n, p = 0;
    void need(std::size_t k) const { if (k > n || p > n - k) throw DecodeError("dvas truncated"); }
    template <class T> T get() { need(sizeof(T)); T v; std::memcpy(&v, d + p, sizeof(T)); p += sizeof(T); return v; }
    std::uint64_t varint() {
        std::uint64_t v = 0; unsigned s = 0;
        for (int i = 0; i < 10; ++i) { need(1); const auto c = d[p++]; v |= std::uint64_t(c & 127u) << s; s += 7; if (c < 128) return v; }
        throw DecodeError("dvas varint");
    }
};
struct Bt {
    const std::uint8_t* d; std::size_t n, bit;
    std::uint32_t get(unsigned w) {
        if (w > 32) throw DecodeError("dvas bit width");
        std::uint32_t v = 0;
        for (unsigned i = 0; i < w; ++i, ++bit) { if ((bit >> 3) >= n) throw DecodeError("dvas bits"); v = (v << 1) | ((d[bit >> 3] >> (7 - (bit & 7))) & 1u); }
        return v;
    }
};
struct VF { std::uint16_t fl = 0; std::uint8_t pb[3]{}, nb = 0, ub[2]{}; };
struct Mesh { std::vector<float> pos, uv; std::vector<std::uint16_t> idx; };
}  // namespace

DvasModel decode_dvas(const std::uint8_t* data, std::size_t size) {
    R r{data, size};
    r.need(8);
    if (std::memcmp(data, "DVas", 4) != 0) throw DecodeError("dvas magic");
    r.p = 4;
    if (r.get<std::uint32_t>() != 20) throw DecodeError("dvas version");
    DvasModel m;
    const unsigned lc = r.get<std::uint8_t>();
    if (lc == 0) throw DecodeError("dvas lod count");
    m.lods.resize(lc);
    for (auto& l : m.lods) { l.id = r.get<std::uint8_t>(); l.threshold = r.get<std::uint16_t>(); }
    for (auto& v : m.bboxMin) v = r.get<float>();
    for (auto& v : m.bboxSize) v = r.get<float>();
    std::vector<VF> vfs(r.get<std::uint8_t>());
    for (auto& v : vfs) {
        v.fl = r.get<std::uint16_t>();
        for (auto& b : v.pb) b = r.get<std::uint8_t>();
        if (v.fl & 2) v.nb = r.get<std::uint8_t>();
        if (v.fl & 4) { v.ub[0] = r.get<std::uint8_t>(); v.ub[1] = r.get<std::uint8_t>(); }
    }
    std::vector<Mesh> meshes(r.get<std::uint16_t>());
    for (auto& me : meshes) {
        const auto vi = r.get<std::uint8_t>();
        if (vi >= vfs.size()) throw DecodeError("dvas vertex format index");
        const VF& vf = vfs[vi];
        r.get<std::uint8_t>();
        float off[3], sc[3];
        for (auto& v : off) v = r.get<float>();
        for (auto& v : sc) v = r.get<float>();
        if (vf.fl & 8) { r.get<float>(); r.get<float>(); }   // normal min, scale (normals are ours)
        float uo[2] = {0, 0}, us[2] = {1, 1};
        if (vf.fl & 16) { uo[0] = r.get<float>(); uo[1] = r.get<float>(); us[0] = r.get<float>(); us[1] = r.get<float>(); }
        else if (vf.fl & 4) for (int k = 0; k < 2; ++k) us[k] = vf.ub[k] ? 1.f / float((1u << vf.ub[k]) - 1) : 0.f;
        if (vf.fl & 1) {
            const auto len = static_cast<std::size_t>(r.varint());
            r.need(len);
            const TMesh t = decode_tmesh(data + r.p, len);
            r.p += len;
            for (const auto& q : t.positions) for (int k = 0; k < 3; ++k) me.pos.push_back(off[k] + q[k] * sc[k]);
            for (const auto& tr : t.triangles) for (int c = 0; c < 3; ++c) me.idx.push_back(static_cast<std::uint16_t>(tr[c]));
            for (const auto& at : t.attributes)
                if (at.geo_type == 1 && at.components == 2 && at.values.size() == t.positions.size() * 2) {
                    me.uv.resize(at.values.size());
                    for (std::size_t i = 0; i < at.values.size(); ++i) me.uv[i] = uo[i & 1] + float(at.values[i]) * us[i & 1];
                }
        } else {
            Bt b{data, size, r.p * 8};
            const std::uint32_t nv = b.get(16);
            if (nv == 0) throw DecodeError("dvas mesh has 0 vertex");
            for (std::uint32_t i = 0; i < nv; ++i) for (int k = 0; k < 3; ++k) me.pos.push_back(off[k] + b.get(vf.pb[k]) * sc[k]);
            if (vf.fl & 2) for (std::uint32_t i = 0; i < nv * 3; ++i) b.get(vf.nb);
            if (vf.fl & 4) for (std::uint32_t i = 0; i < nv; ++i) for (int k = 0; k < 2; ++k) me.uv.push_back(uo[k] + float(b.get(vf.ub[k])) * us[k]);
            const unsigned ib = b.get(8); const std::uint32_t ni = b.get(32);
            if (ni == 0 || ni % 3 != 0) throw DecodeError("dvas index count");
            for (std::uint32_t i = 0; i < ni; ++i) { const auto x = b.get(ib); if (x >= nv) throw DecodeError("dvas index range"); me.idx.push_back(static_cast<std::uint16_t>(x)); }
            r.p = (b.bit + 7) / 8;
        }
    }
    m.materialIds.resize(r.get<std::uint16_t>());
    for (auto& id : m.materialIds) { id = r.get<std::uint64_t>(); if (r.varint() != 0) throw DecodeError("dvas embedded material not ported"); }
    m.mapIds.resize(r.get<std::uint8_t>());
    for (auto& id : m.mapIds) id = r.get<std::uint64_t>();
    for (auto& lod : m.lods) {
        std::vector<std::vector<std::uint16_t>> groups(r.get<std::uint16_t>());
        for (auto& g : groups) { g.resize(r.get<std::uint8_t>()); for (auto& x : g) x = r.get<std::uint16_t>(); }
        // Bindings are per GROUP: a material map binds its own groups (e.g. tree 05e map 4 -> groups 5 and 7 only), so a
        // renderable using that map draws exactly the parts whose group it binds; the 6 maps x 2 groups are duplicates
        // of one canopy + one trunk mesh at identical transforms.
        std::vector<std::vector<std::pair<std::uint8_t, std::uint16_t>>> groupMaterials(groups.size());
        for (unsigned nb = r.get<std::uint8_t>(), b = 0; b < nb; ++b) {
            const auto mapIndex = r.get<std::uint8_t>();
            if (mapIndex >= m.mapIds.size()) throw DecodeError("dvas material map index");
            for (unsigned k = r.get<std::uint8_t>(), j = 0; j < k; ++j) {
                const auto g = r.get<std::uint16_t>(), mat = r.get<std::uint16_t>();
                if (g >= groups.size() || mat >= m.materialIds.size()) throw DecodeError("dvas binding index");
                groupMaterials[g].push_back({mapIndex, mat});
            }
        }
        struct Node { std::vector<std::uint16_t> g, c; float M[12]; };
        std::vector<Node> nodes(r.get<std::uint16_t>());
        for (auto& nd : nodes) {
            nd.g.resize(r.get<std::uint8_t>()); for (auto& x : nd.g) x = r.get<std::uint16_t>();
            nd.c.resize(r.get<std::uint8_t>()); for (auto& x : nd.c) x = r.get<std::uint16_t>();
            const auto fl = r.get<std::uint8_t>();
            float t[3] = {0, 0, 0}, q[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1};
            if (fl & 1) for (auto& v : t) v = r.get<float>();
            if (fl & 2) for (auto& v : q) v = r.get<float>();
            if (fl & 4) for (auto& v : s) v = r.get<float>();
            if (fl & 8) r.get<std::uint16_t>();
            const float x = q[0], y = q[1], z = q[2], w = q[3];
            const float Rm[9] = {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w),
                                 2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
                                 2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)};
            for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) nd.M[i * 4 + j] = Rm[i * 3 + j] * s[j]; nd.M[i * 4 + 3] = t[i]; }
        }
        std::vector<std::uint16_t> roots(r.get<std::uint8_t>());
        for (auto& x : roots) x = r.get<std::uint16_t>();
        int depth = 0;
        std::function<void(std::uint16_t, const float*)> walk = [&](std::uint16_t ni, const float* P) {
            if (ni >= nodes.size() || ++depth > 64) throw DecodeError("dvas node");
            const Node& nd = nodes[ni];
            float Wm[12];
            for (int i = 0; i < 3; ++i) for (int j = 0; j < 4; ++j) {
                float v = 0; for (int k = 0; k < 3; ++k) v += P[i * 4 + k] * nd.M[k * 4 + j];
                Wm[i * 4 + j] = v + (j == 3 ? P[i * 4 + 3] : 0.f);
            }
            for (auto gi : nd.g) {
                if (gi >= groups.size()) throw DecodeError("dvas node group");
                for (auto me : groups[gi]) {
                    if (me >= meshes.size()) throw DecodeError("dvas group mesh");
                    const Mesh& src = meshes[me];
                    DvasPart part; part.mesh = me; part.group = gi; part.materials = groupMaterials[gi]; part.indices = src.idx;
                    const std::size_t nv = src.pos.size() / 3;
                    part.positions.resize(nv * 3); part.normals.assign(nv * 3, 0.f);
                    if (src.uv.size() == nv * 2) part.uvs = src.uv;
                    for (std::size_t v = 0; v < nv; ++v) for (int i = 0; i < 3; ++i)
                        part.positions[v * 3 + i] = Wm[i * 4] * src.pos[v * 3] + Wm[i * 4 + 1] * src.pos[v * 3 + 1] + Wm[i * 4 + 2] * src.pos[v * 3 + 2] + Wm[i * 4 + 3];
                    for (std::size_t t = 0; t + 2 < part.indices.size(); t += 3) {
                        const std::size_t a = part.indices[t], b = part.indices[t + 1], c = part.indices[t + 2];
                        if (a >= nv || b >= nv || c >= nv) throw DecodeError("dvas triangle index");
                        const float* A = &part.positions[a * 3]; const float* B = &part.positions[b * 3]; const float* C = &part.positions[c * 3];
                        const float u[3] = {B[0] - A[0], B[1] - A[1], B[2] - A[2]}, w[3] = {C[0] - A[0], C[1] - A[1], C[2] - A[2]};
                        const float nrm[3] = {u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]};
                        for (auto vi : {a, b, c}) for (int k = 0; k < 3; ++k) part.normals[vi * 3 + k] += nrm[k];
                    }
                    // DVas faces do not share vertices (11e lod0: 1168 verts, 287 positions), so per-index
                    // normals were flat per face (faceted trees). Weld: sum normals of all vertices at the
                    // same position (1 mm grid) whose face normals are within 60 degrees, so tree canopies shade smooth
                    // while hard edges of landmark models (s73 ch147, e.g. CN Tower) stay sharp.
                    {
                        std::vector<std::array<float, 3>> unit(nv);
                        for (std::size_t v = 0; v < nv; ++v) {
                            const float* n = &part.normals[v * 3];
                            const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                            for (int k = 0; k < 3; ++k) unit[v][k] = len > 0 ? n[k] / len : 0.f;
                        }
                        std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> at; at.reserve(nv);
                        for (std::size_t v = 0; v < nv; ++v) {
                            std::uint64_t key = 1469598103934665603ull;
                            for (int k = 0; k < 3; ++k) key = (key ^ static_cast<std::uint64_t>(static_cast<std::int64_t>(std::lround(part.positions[v * 3 + k] * 1000.f)))) * 1099511628211ull;
                            at[key].push_back(static_cast<std::uint32_t>(v));
                        }
                        std::vector<float> welded(part.normals.size(), 0.f);
                        for (const auto& [key, group] : at)
                            for (auto v : group)
                                for (auto u : group)
                                    if (unit[v][0] * unit[u][0] + unit[v][1] * unit[u][1] + unit[v][2] * unit[u][2] > 0.5f)
                                        for (int k = 0; k < 3; ++k) welded[v * 3 + k] += part.normals[u * 3 + k];
                        part.normals.swap(welded);
                    }
                    for (std::size_t v = 0; v < nv; ++v) {
                        float* nn = &part.normals[v * 3];
                        const float len = std::sqrt(nn[0] * nn[0] + nn[1] * nn[1] + nn[2] * nn[2]);
                        if (len > 0) { nn[0] /= len; nn[1] /= len; nn[2] /= len; } else nn[2] = 1.f;
                    }
                    lod.parts.push_back(std::move(part));
                }
            }
            for (auto c : nd.c) walk(c, Wm);
            --depth;
        };
        const float I[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        for (auto rt : roots) walk(rt, I);
    }
    if (r.p != size) throw DecodeError("dvas trailing bytes");
    return m;
}
}  // namespace iosmaps
