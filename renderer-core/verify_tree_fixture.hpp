#pragma once
// "Tree fixture" for the host verifiers (Build 2 Step 7d, Claude 2026-12-10): real Central Park trees for verify_vulkan_tree and
// verify_vulkan_map_buildings. Include after verify_vulkan_flat.cpp (uses its require/read).
// Data: production tile_trees on a real Apple style-58 VMP4 tile (NXYP/9 records + Z trailer), grouped and packed exactly like
// NativeMapGeometry.TreeInstances (first-seen (asset, map) order, 28-byte native-order records); meshes from the production
// decode_dvas on the real DVas-<asset hex>.bin models, built like native_jni.cpp TreeAssets_buildMesh (LOD 0, untextured branch).
// OWN CHOICE (labelled): vertex colours = a fixed distinct palette per material index (the DvMt colour decode is Java only; every
// consumer gets identical bytes, so the colour source is not under test; distinct R/B so a channel swap shows).
#include "dvas.hpp"
#include "tile_wire.hpp"
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace iosmaps_tree_fixture {
using namespace iosmaps;
struct TreeGroup { uint64_t asset = 0, map = 0; std::vector<uint8_t> instances; size_t count = 0; float maxScaleZ = 0; };
struct TreeDraw { size_t group = 0; std::vector<uint8_t> mesh, swapped; float maxZ = 0; };

inline uint32_t be32(const std::vector<uint8_t>& d, size_t& p) {
    require(p + 4 <= d.size(), "tree_trailer_truncated");
    const uint32_t v = (uint32_t(d[p]) << 24) | (uint32_t(d[p + 1]) << 16) | (uint32_t(d[p + 2]) << 8) | d[p + 3];
    p += 4; return v;
}
inline float bef(const std::vector<uint8_t>& d, size_t& p) { const uint32_t raw = be32(d, p); float f; std::memcpy(&f, &raw, 4); return f; }
inline void putFloat(std::vector<uint8_t>& out, float f) { uint8_t raw[4]; std::memcpy(raw, &f, 4); out.insert(out.end(), raw, raw + 4); }

// tile_wire.cpp append_trees + append_tree_z, then NativeMapGeometry.TreeInstances grouping (LinkedHashMap first-seen order).
inline std::vector<TreeGroup> treeGroups(const std::vector<uint8_t>& out, size_t& total) {
    size_t p = 0;
    const uint32_t errorBytes = be32(out, p);
    require(p + errorBytes <= out.size(), "tree_error_truncated");
    if (errorBytes) throw std::runtime_error("tile_trees error: " + std::string(out.begin() + p, out.begin() + p + errorBytes));
    p += errorBytes; be32(out, p); be32(out, p);
    const uint32_t n = be32(out, p);
    struct Raw { uint64_t asset, map; float v[6]; };
    std::vector<Raw> raws(n);
    for (auto& r : raws) {
        r.asset = (uint64_t(be32(out, p)) << 32) | be32(out, p);
        r.map = (uint64_t(be32(out, p)) << 32) | be32(out, p);
        for (float& v : r.v) v = bef(out, p);
    }
    require(be32(out, p) == n, "tree_z_count");
    std::vector<float> z(n);
    for (float& v : z) v = bef(out, p);
    require(p == out.size(), "tree_trailer_extra_bytes");
    std::vector<TreeGroup> groups;
    for (uint32_t i = 0; i < n; ++i) {
        TreeGroup* g = nullptr;
        for (auto& candidate : groups) if (candidate.asset == raws[i].asset && candidate.map == raws[i].map) g = &candidate;
        if (!g) { groups.push_back({}); g = &groups.back(); g->asset = raws[i].asset; g->map = raws[i].map; }
        for (float v : raws[i].v) putFloat(g->instances, v);
        putFloat(g->instances, z[i]);
        g->count++; g->maxScaleZ = std::max(g->maxScaleZ, raws[i].v[5]);
    }
    total = n;
    return groups;
}

// native_jni.cpp TreeAssets_buildMesh, untextured branch (rect == nullptr: flag 0, uv 0); colour per material = OWN CHOICE.
inline std::vector<uint8_t> treeMesh(const DvasModel& m, uint64_t mapKey, float& maxZ) {
    static const uint32_t palette[]{0xff3c8c3cu, 0xff8c5a2au, 0xff2a6cb4u, 0xffc84a3au, 0xff9aa832u, 0xff6a3a8cu};
    int mi = -1;
    for (size_t i = 0; i < m.mapIds.size(); ++i) if (m.mapIds[i] == mapKey) mi = static_cast<int>(i);
    std::vector<uint8_t> out;
    if (mi < 0 || m.lods.empty()) return out;
    for (const auto& part : m.lods[0].parts) {
        int mat = -1;
        for (const auto& b : part.materials) if (b.first == mi) mat = b.second;
        if (mat < 0) continue;
        const uint32_t colour = palette[static_cast<size_t>(mat) % (sizeof(palette) / sizeof(palette[0]))];
        for (auto vi : part.indices) {
            const size_t v = vi;
            for (int k = 0; k < 3; ++k) putFloat(out, part.positions[v * 3 + k]);
            maxZ = std::max(maxZ, part.positions[v * 3 + 2]);
            for (int k = 0; k < 3; ++k)
                out.push_back(static_cast<uint8_t>(static_cast<int8_t>(std::lround(std::max(-1.f, std::min(1.f, part.normals[v * 3 + k])) * 127.f))));
            out.push_back(0);
            out.push_back(static_cast<uint8_t>(colour >> 16)); out.push_back(static_cast<uint8_t>(colour >> 8));
            out.push_back(static_cast<uint8_t>(colour)); out.push_back(255);
            putFloat(out, 0.f); putFloat(out, 0.f);
        }
    }
    return out;
}

// Every drawable group of the tile (models present in dvasDir and bound to the group's material map), R/B-swapped copies too.
struct Fixture {
    std::vector<TreeGroup> groups;
    std::vector<TreeDraw> draws;
    size_t total = 0, missingModels = 0, unbound = 0, drawnInstances = 0, largest = 0;
    float clampReach = 0;   // max(model z * instance sz) * 40: >= 0.9 means a lift-40 frame reaches the legacy 0.9 clamp
};
inline Fixture loadFixture(const std::string& tilePath, const std::string& dvasDir, uint32_t meshStride) {
    Fixture f;
    f.groups = treeGroups(tile_trees(read(tilePath)), f.total);
    for (size_t g = 0; g < f.groups.size(); ++g) {
        char name[64]; std::snprintf(name, sizeof(name), "/DVas-%016llx.bin", static_cast<unsigned long long>(f.groups[g].asset));
        std::ifstream probe(dvasDir + name, std::ios::binary);
        if (!probe) { ++f.missingModels; continue; }
        const auto bytes = read(dvasDir + name);
        TreeDraw draw; draw.group = g;
        draw.mesh = treeMesh(decode_dvas(bytes.data(), bytes.size()), f.groups[g].map, draw.maxZ);
        if (draw.mesh.empty()) { ++f.unbound; continue; }
        draw.swapped = draw.mesh;
        for (size_t v = 0; v < draw.swapped.size(); v += meshStride) std::swap(draw.swapped[v + 16], draw.swapped[v + 18]);
        f.clampReach = std::max(f.clampReach, draw.maxZ * f.groups[g].maxScaleZ * 40.f);
        f.drawnInstances += f.groups[g].count;
        f.draws.push_back(std::move(draw));
    }
    for (size_t i = 0; i < f.draws.size(); ++i)
        if (f.groups[f.draws[i].group].count > f.groups[f.draws[f.largest].group].count) f.largest = i;
    return f;
}
}
