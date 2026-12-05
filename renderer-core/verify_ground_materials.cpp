// Purpose: reconcile real chapter100 mesh/material bindings and directional UVs.
// Invocation: verify_ground_materials decoded-chapter100. Contract: compares every
// legacy MAP XY/Z/attribute/mapping output against preserved decoder source; no
// synthetic geometry. Verification: host decoder only, not Android/native pixels.
#include "dv3d.hpp"
#include <fstream>
#include <iterator>
#include <iostream>
#include <cmath>
#include <stdexcept>
namespace iosmaps {
std::vector<SurfaceMesh> baseline_read_surface_meshes(const std::uint8_t*, std::size_t, TreeResult*);
}
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::ifstream input(argv[1], std::ios::binary);
    if (!input) throw std::runtime_error("Missing real chapter100 fixture");
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
    auto old = iosmaps::baseline_read_surface_meshes(bytes.data(), bytes.size(), nullptr);
    auto meshes = iosmaps::read_surface_meshes(bytes.data(), bytes.size());
    if (meshes.size() != 28 || old.size() != meshes.size()) throw std::runtime_error("28 primitive bindings required");
    int crosswalks = 0;
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        const auto& m = meshes[i]; const auto& b = old[i];
        if (m.triangles != b.triangles || m.triangle_z != b.triangle_z || m.lines != b.lines
            || m.line_z != b.line_z || m.attributes != b.attributes || m.mapping != b.mapping
            || m.has_mapping != b.has_mapping) throw std::runtime_error("MAP/source geometry changed");
        if (!m.material_id) throw std::runtime_error("Missing bound native material");
        if (m.material_id != 0x11020000000000fdULL) continue;
        ++crosswalks;
        if (m.triangle_uv.size() != m.triangles.size()) throw std::runtime_error("Incomplete crosswalk UVs");
        const float qx = m.triangles[0]-m.mapping[0], qy = m.triangles[1]-m.mapping[1];
        const float dx = m.mapping[2], dy = m.mapping[3], d = dx*dx+dy*dy;
        if (std::abs(m.triangle_uv[0]-(qx*dy-qy*dx)/d) > 1e-6f
            || std::abs(m.triangle_uv[1]-(qx*dx+qy*dy)/d) > 1e-6f) throw std::runtime_error("Directional UV mismatch");
        std::cout << "crosswalk primitive=" << i << " uv=" << m.triangle_uv[0] << ',' << m.triangle_uv[1] << '\n';
    }
    if (crosswalks != 14) throw std::runtime_error("14 crosswalk bindings required");
    std::cout << "PASS 28 bindings, 14 complete crosswalk UV streams, MAP/source geometry unchanged\n";
}
