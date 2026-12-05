// Purpose: prove detailed-surface source elevation using actual tag-100 captures.
// Invocation: verify_surface_z c100_x_y.bin [...]. Contract: no synthetic data;
// every XY vertex must have finite Z; bridge ranges must be non-flat per tile.
// Verification: prints per-material triangle and lane metre ranges and counts.
#include "dv3d.hpp"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <stdexcept>
struct Range {
    std::size_t n = 0;
    double lo = std::numeric_limits<double>::infinity(), hi = -lo;
    void add(float z, float div) {
        if (!std::isfinite(z)) throw std::runtime_error("nonfinite Z");
        const double metres = double(z) * div;
        ++n; lo = std::min(lo, metres); hi = std::max(hi, metres);
    }
};
int main(int argc, char** argv) {
    if (argc < 2) return 2;
    for (int a = 1; a < argc; ++a) {
        std::ifstream in(argv[a], std::ios::binary);
        if (!in) throw std::runtime_error("capture unavailable");
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), {});
        auto meshes = iosmaps::read_surface_meshes(bytes.data(), bytes.size());
        std::map<int, std::pair<Range, Range>> ranges;
        for (const auto& m : meshes) {
            int material = -1;
            for (auto [key, value] : m.attributes) if (key == 100) material = int(value);
            auto& r = ranges[material];
            if (m.triangles.size() != m.triangle_z.size() * 2 || m.lines.size() != m.line_z.size())
                throw std::runtime_error("XYZ count mismatch");
            for (float z : m.triangle_z) r.first.add(z, m.z_div);
            for (std::size_t i = 0; i < m.lines.size(); ++i) {
                if (m.lines[i].size() != m.line_z[i].size() * 2) throw std::runtime_error("lane XYZ mismatch");
                for (float z : m.line_z[i]) r.second.add(z, m.z_div);
            }
        }
        std::cout << argv[a] << " meshes=" << meshes.size() << '\n' << std::fixed << std::setprecision(6);
        for (const auto& [material, r] : ranges) {
            std::cout << "  material100=" << material;
            if (r.first.n) std::cout << " triangles=" << r.first.n / 3 << " Zm=" << r.first.lo << ".." << r.first.hi;
            if (r.second.n) std::cout << " laneVertices=" << r.second.n << " Zm=" << r.second.lo << ".." << r.second.hi;
            std::cout << '\n';
        }
        const auto bridge = ranges.find(12);
        if (bridge == ranges.end() || bridge->second.first.n == 0 || bridge->second.first.hi <= bridge->second.first.lo)
            throw std::runtime_error("PINEBridge absent or flat: stop rendering port");
    }
}
