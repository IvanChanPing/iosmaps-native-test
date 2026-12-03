// dv3d.cpp — Apple "PINE" detailed street surface (VMP4 tag 100, DaVinci3D) reader (Claude 2026-11-30).
//
// What: decodes the road-bed / sidewalk / divider / crosswalk / lane-marking meshes of the style-58
// (VECTOR_SPR_MERCATOR) tileset and returns, per attributed mesh, its material style attributes and its
// triangles in tile units (0..1, y up) plus the per-mesh directional texture mapping (originX, originY,
// dirX, dirY) used by textured materials such as PINECrosswalk (stripe_1_to_1.png).
// How: port of GeoServices geo::codec::_readDaVinci3DData 0x1905f6da4 (REA decompile
// geoservices/evidence/native-vmp4-read-davinci3d.json), MercatorDequantizer::readInfo 0x19060fb34,
// DepthDequantizer::readInfo 0x192f8f3a4, BitstreamUnpack 0x192fd7cd8 (MSB-first) and _readMaterials
// 0x19060fd60. Mesh list A (uncompressed) and mesh list B (decompressMeshData blobs, decoded by tmesh.cpp) are emitted;
// the mgcl::polyline block (lane markings) is decoded by decode_polyline (tmesh.cpp) and emitted as SurfaceMesh::lines.
// List-B partitions expand the logical mesh table before material references are resolved. Invalid partitions
// fail explicitly: dropping them would renumber later meshes and apply materials to unrelated geometry.
// Why: crosswalks and lane surfaces exist only in this layer (verified: crosswalk meshes 2..15 of
// z17/38592/49264 are list-A meshes whose asset material is (5:19,100:11) = PINECrosswalk).
// Verification: python reference styl-decoder-claude/dv3dparse.py parses three real tiles end to end
// (z17 38592/49264, 38593/49264, z15 9648/12316); this C++ port is checked against it by host_render.
#include "dv3d.hpp"
#include "native_tile.hpp"
#include "tmesh.hpp"
#include <cstring>
#include <map>

namespace iosmaps {
namespace {
struct Bytes {
    const std::uint8_t* d; std::size_t n; std::size_t p = 0;
    void need(std::size_t k) const { if (k > n || p > n - k) throw DecodeError("dv3d truncated"); }
    template <class T> T get() { need(sizeof(T)); T v; std::memcpy(&v, d + p, sizeof(T)); p += sizeof(T); return v; }
    std::uint64_t varint() {
        std::uint64_t v = 0; unsigned sh = 0;
        for (int i = 0; i < 10; ++i) { need(1); auto c = d[p++]; v |= std::uint64_t{c & 127U} << sh; sh += 7; if (c < 128) return v; }
        throw DecodeError("dv3d varint");
    }
    void skip(std::size_t k) { need(k); p += k; }
};
struct Bits {
    const std::uint8_t* d; std::size_t n; std::size_t bit;
    std::uint32_t get(unsigned w) {
        if (w > 32 || bit + w > n * 8) throw DecodeError("dv3d bitstream");
        std::uint32_t v = 0;
        for (unsigned i = 0; i < w; ++i, ++bit) v = (v << 1) | ((d[bit >> 3] >> (7 - (bit & 7))) & 1U);
        return v;
    }
};
}  // namespace

std::vector<SurfaceMesh> read_surface_meshes(const std::uint8_t* data, std::size_t size) {
    Bytes r{data, size};
    r.need(4);
    if (std::memcmp(data, "DVdv", 4) != 0) throw DecodeError("dv3d magic");
    r.p = 4;
    const auto version = r.get<std::uint32_t>();
    const auto flags = r.get<std::uint32_t>();
    const std::uint8_t ecef = version > 16 ? r.get<std::uint8_t>() : 0;
    if (ecef) throw DecodeError("dv3d ECEF branch not ported");
    const auto nA = r.get<std::uint32_t>();
    r.get<std::uint32_t>();  // vertices of the compressed lists (not decoded here)
    if (flags & 4) r.skip(12);  // DepthDequantizer::readInfo: 3 x u32
    const auto xyBits = r.get<std::uint16_t>(), xyScaleBits = r.get<std::uint16_t>();
    const auto xyOffset = r.get<std::int32_t>();
    r.get<std::int16_t>(); r.get<std::int16_t>(); r.get<float>();  // zMin, zMax, zDiv (z is not drawn in 2D)
    const auto zBits = r.get<std::uint16_t>(); r.get<std::uint16_t>(); r.get<std::int32_t>();
    const auto uvBits = r.get<std::uint16_t>(); r.get<std::uint16_t>(); r.get<std::int32_t>();
    if (xyScaleBits == 0 || xyScaleBits > 31) throw DecodeError("dv3d xy scale");
    const float xyScale = 1.0f / static_cast<float>(1u << (xyScaleBits - 1));
    Bits b{data, size, r.p * 8};
    std::vector<float> xy(std::size_t{nA} * 2);
    for (std::uint32_t i = 0; i < nA; ++i) {
        xy[i * 2] = (xyOffset + static_cast<std::int32_t>(b.get(xyBits))) * xyScale;
        xy[i * 2 + 1] = (xyOffset + static_cast<std::int32_t>(b.get(xyBits))) * xyScale;
    }
    for (std::uint32_t i = 0; i < nA; ++i) b.get(zBits);
    // texture mappings, keyed by the vertex start of the mesh they belong to
    std::vector<std::pair<std::uint32_t, std::array<float, 4>>> directional;
    const auto ntex = b.get(16);
    for (std::uint32_t t = 0; t < ntex; ++t) {
        const auto id = b.get(32); const auto cnt = b.get(16); const auto kind = b.get(8);
        if (kind == 0) { for (std::uint32_t k = 0; k < cnt * 2; ++k) b.get(uvBits); }
        else if (kind == 1) {
            std::array<float, 4> m{};
            for (auto& f : m) { auto raw = b.get(32); std::memcpy(&f, &raw, 4); }
            directional.emplace_back(id, m);
        } else throw DecodeError("dv3d texture mapping kind");
    }
    r.p = (b.bit + 7) / 8;
    const auto nIdxA = r.get<std::uint32_t>(); r.get<std::uint32_t>();
    if (version >= 0x16) r.get<std::uint32_t>();
    std::vector<std::uint16_t> idx(nIdxA);
    for (auto& v : idx) v = r.get<std::uint16_t>();
    // _readMaterials: u16 count; record u8 flags (bit0 = 8-byte id), u8 nAttr, nAttr x (u16 id, u32 value)
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> materials(r.get<std::uint16_t>());
    for (auto& m : materials) {
        if (!(r.get<std::uint8_t>() & 1)) throw DecodeError("dv3d material without id not ported");
        r.skip(8);
        const auto na = r.get<std::uint8_t>();
        for (unsigned k = 0; k < na; ++k) { auto id = r.get<std::uint16_t>(); m.emplace_back(id, r.get<std::uint32_t>()); }
    }
    const auto mA = r.get<std::uint16_t>(), mB = r.get<std::uint16_t>();
    const auto capacityC = r.get<std::uint16_t>();
    const auto capacityD = version >= 0x16 ? r.get<std::uint16_t>() : 0;
    const std::size_t meshCapacity = std::size_t(mA) + mB + capacityC + capacityD;
    struct MeshA { std::uint8_t type; std::uint32_t vstart, istart, icount; };
    std::vector<MeshA> meshes(mA);
    for (auto& m : meshes) {
        m.type = r.get<std::uint8_t>(); r.get<std::uint8_t>();
        m.vstart = r.get<std::uint32_t>(); m.istart = r.get<std::uint32_t>(); m.icount = r.get<std::uint32_t>();
        if (m.type > 3) throw DecodeError("dv3d mesh type");
    }
    std::vector<std::pair<std::size_t, std::size_t>> blobs(mB);   // mesh list B: u32, u32, varuint size, tmesh blob
    for (unsigned k = 0; k < mB; ++k) {
        r.get<std::uint32_t>(); r.get<std::uint32_t>();
        const auto len = static_cast<std::size_t>(r.varint());
        r.need(len); blobs[k] = {r.p, len}; r.skip(len);
    }
    std::pair<std::size_t, std::size_t> mgcl{0, 0};               // mgcl::polyline blob (lane markings), then u32 vertex start
    if (version > 0x15) {
        const auto s = static_cast<std::size_t>(r.varint());
        if (s) { r.need(s); mgcl = {r.p, s}; r.skip(s); r.get<std::uint32_t>(); }
    }
    const auto nDecals = r.get<std::uint16_t>();
    r.skip(std::size_t{nDecals} * (36 + (version < 16 ? 8 : 0) + 6));
    r.get<std::uint32_t>(); r.get<std::uint32_t>();
    r.skip(std::size_t{r.get<std::uint16_t>()} * 2);           // line loops
    r.skip(std::size_t{r.get<std::uint16_t>()} * 8);           // building sections
    r.skip(std::size_t{r.get<std::uint16_t>()} * 12);          // buildings
    for (unsigned n = r.get<std::uint16_t>(), i = 0; i < n; ++i) {
        r.skip(2); const auto k = r.get<std::uint32_t>(); if (k) r.skip(12 + (std::size_t{k} - 1) * 12);
    }
    if (r.get<std::uint16_t>() != 0) throw DecodeError("dv3d scenes not ported");
    std::vector<SurfaceMesh> out;
    // Purpose: resolve native logical submesh IDs before assigning material colours.
    // Invocation: before the attributed-assets table below, after all list-B records.
    // Contract: retain each whole-blob slot and append its contiguous group ranges,
    // as _readDaVinci3DData's local_378 expansion. Polyline IDs follow the expanded
    // table, not the compressed-blob count. The four header fields size the native
    // allocation; actual live slots are counted by the expansion, not that sum.
    // Real z12 input has capacity350 but199 expanded slots. Reject ID gaps and
    // overflow of the declared allocation, without equating capacity to live count.
    // Evidence: ev_2387a162... compressed stage and ev_645c1755... stable grouping.
    // Verification: captured yellow-tile area and detailed-tile regression checks.
    struct MeshRange { std::size_t blob, first, count; };
    std::vector<MeshRange> logicalB;
    std::map<std::size_t, TMesh> decodedB;
    for (std::size_t kb = 0; kb < blobs.size(); ++kb) {
        const auto& tm = decodedB.emplace(kb, decode_tmesh(data + blobs[kb].first, blobs[kb].second)).first->second;
        logicalB.push_back({kb, 0, tm.triangles.size()});
        for (std::size_t first = 0; first < tm.triangle_groups.size();) {
            std::size_t end = first + 1;
            while (end < tm.triangle_groups.size() && tm.triangle_groups[end] == tm.triangle_groups[first]) ++end;
            const auto id = static_cast<std::size_t>(tm.triangle_groups[first]);
            if (id != meshes.size() + logicalB.size() - 1) {
                if (id != meshes.size() + logicalB.size()) throw DecodeError("dv3d noncontiguous submesh ID");
                logicalB.push_back({kb, first, end - first});
            }
            first = end;
        }
    }
    if (meshes.size() + logicalB.size() > meshCapacity) throw DecodeError("dv3d submesh capacity exceeded");
    unsigned failed_tmesh = 0;
    Polyline poly; bool poly_tried = false; std::vector<std::size_t> poly_first;  // first strip of each polyline mesh
    for (unsigned na = r.get<std::uint16_t>(), a = 0; a < na; ++a) {
        for (unsigned nm = r.get<std::uint16_t>(), k = 0; k < nm; ++k) {
            const auto mesh = r.get<std::uint16_t>(); const auto mat = r.get<std::uint16_t>();
            if (mat >= materials.size()) throw DecodeError("dv3d material index");
            if (mesh >= meshes.size()) {
                const std::size_t kb = mesh - meshes.size();
                if (kb >= logicalB.size()) {                      // polyline follows expanded logical mesh table
                    if (!poly_tried) {
                        poly_tried = true;
                        if (mgcl.second) {
                            try { poly = decode_polyline(data + mgcl.first, mgcl.second); }
                            catch (const DecodeError&) { poly = Polyline{}; ++failed_tmesh; }
                        }
                        std::size_t first = 0;
                        for (int c3 : poly.strips_per_mesh) { poly_first.push_back(first); first += std::size_t(c3); }
                    }
                    const std::size_t km = kb - logicalB.size();
                    if (km >= poly_first.size()) continue;
                    std::size_t pstart = 0;
                    for (std::size_t sidx = 0; sidx < poly_first[km]; ++sidx) pstart += std::size_t(poly.strip_len[sidx]);
                    SurfaceMesh s; s.attributes = materials[mat];
                    for (int j = 0; j < poly.strips_per_mesh[km]; ++j) {
                        const std::size_t sidx = poly_first[km] + std::size_t(j);
                        if (sidx >= poly.strip_len.size()) break;
                        std::vector<float> line;
                        for (int q = 0; q < poly.strip_len[sidx] && pstart < poly.points.size(); ++q, ++pstart) {
                            const auto& p = poly.points[pstart];
                            line.push_back((xyOffset + p[0]) * xyScale); line.push_back((xyOffset + p[1]) * xyScale);
                        }
                        if (line.size() >= 4) s.lines.push_back(std::move(line));
                    }
                    out.push_back(std::move(s));
                    continue;
                }
                SurfaceMesh s; s.attributes = materials[mat];
                const auto& range = logicalB[kb];
                const auto& tm = decodedB.at(range.blob);
                for (std::size_t ti = range.first; ti < range.first + range.count; ++ti)
                    for (int c3 = 0; c3 < 3; ++c3) {
                        const auto& p = tm.positions[static_cast<std::size_t>(tm.triangles[ti][c3])];
                        s.triangles.push_back((xyOffset + p[0]) * xyScale); s.triangles.push_back((xyOffset + p[1]) * xyScale);
                    }
                out.push_back(std::move(s));
                continue;
            }
            const auto& m = meshes[mesh];
            if (m.type != 0) continue;  // only triangle lists observed in list A of real tiles
            if (std::size_t{m.istart} + m.icount > idx.size()) throw DecodeError("dv3d index range");
            SurfaceMesh s; s.attributes = materials[mat];
            for (std::uint32_t i = 0; i + 2 < m.icount; i += 3) {
                for (int c = 0; c < 3; ++c) {
                    const auto v = std::size_t{m.vstart} + idx[m.istart + i + c];
                    if (v >= nA) throw DecodeError("dv3d vertex range");
                    s.triangles.push_back(xy[v * 2]); s.triangles.push_back(xy[v * 2 + 1]);
                }
            }
            for (const auto& [id, mapping] : directional) if (id == m.vstart) { s.mapping = mapping; s.has_mapping = true; }
            out.push_back(std::move(s));
        }
    }
    return out;
}
}  // namespace iosmaps
