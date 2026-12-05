// Purpose: compare real building ring elevations with detailed ground before terrain edits.
// Invocation: verify_building_datum building.vmp4 bx by ground.bin gx gy
// Contract: building z15 and surface z16; production decoders, materials 3/10 only;
// sample ring vertices without extrapolation, report both raw-scaled and header-based Z.
// Verification: host-only evidence; no renderer or MAP behavior is changed.
// Section gate: retain every section of building 1194, compare each elevated base
// with every lower section's roof within 2 m, and fail if most have no match.
#include "bldg142.hpp"
#include "dv3d.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <zlib.h>

static std::vector<std::uint8_t> load(const char* path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("input unavailable");
    return {(std::istreambuf_iterator<char>(in)), {}};
}
static std::uint32_t u32(const std::vector<std::uint8_t>& b, std::size_t p) {
    if (p + 4 > b.size()) throw std::runtime_error("truncated header");
    std::uint32_t v; std::memcpy(&v, b.data() + p, 4); return v;
}
int main(int argc, char** argv) {
    if (argc != 7) return 2;
    const auto tile = load(argv[1]), ground = load(argv[4]);
    if (tile.size() < 8) throw std::runtime_error("tile header");
    std::vector<std::uint8_t> raw;
    const unsigned chapters = tile[6] | (tile[7] << 8);
    for (unsigned c = 0; c < chapters; ++c) {
        const std::size_t e = 8 + c * 10;
        if (e + 10 > tile.size()) throw std::runtime_error("directory");
        if ((tile[e] | (tile[e + 1] << 8)) != 142) continue;
        const auto off = u32(tile, e + 2), size = u32(tile, e + 6);
        if (!size || off > tile.size() || size > tile.size() - off) throw std::runtime_error("chapter range");
        if (tile[off] == 0) raw.assign(tile.begin() + off + 1, tile.begin() + off + size);
        else {
            if (tile[off] != 1 || size < 5) throw std::runtime_error("compression");
            raw.resize(64u << 20); uLongf len = raw.size();
            if (uncompress(raw.data(), &len, tile.data() + off + 5, size - 5) != Z_OK)
                throw std::runtime_error("inflate");
            raw.resize(len);
        }
    }
    if (raw.empty()) throw std::runtime_error("no building chapter");
    const auto t = iosmaps::building_topology(raw.data(), raw.size());
    const auto meshes = iosmaps::read_surface_meshes(ground.data(), ground.size());
    const double scale = std::ldexp(1.0, 1 - int(t.xyScaleBits));
    const double step = (double(t.zMax) - t.zMin) * std::ldexp(1.0, 1 - int(t.zScaleBits));
    const double origin = t.zMin + double(t.zOffset) * step;
    const int dx = 2 * std::stoi(argv[2]) - std::stoi(argv[5]);
    const int dy = std::stoi(argv[6]) - 2 * std::stoi(argv[3]) - 1;
    std::cout << std::fixed << std::setprecision(6)
              << "step=" << step << " origin=" << origin << "\n";
    const auto& s = t.stream;
    std::size_t i = 0, building = 0, candidates = 0, covered = 0;
    struct Section { unsigned part; double baseLo, baseHi, roof; };
    std::vector<Section> sections;
    auto next = [&]() { if (i >= s.size()) throw std::runtime_error("topology range"); return s[i++]; };
    while (i < s.size()) {
        const auto parts = next(); for (int k = 0; k < 5; ++k) next();
        for (unsigned part = 0; part < parts; ++part) {
            const auto rings = next(); next();
            const double roof = origin + std::int32_t(next()) * step; next();
            double sectionLo = INFINITY, sectionHi = -INFINITY;
            double baseLo = INFINITY, baseHi = -INFINITY, groundLo = INFINITY, groundHi = -INFINITY;
            double diffLo = INFINITY, diffHi = -INFINITY;
            std::size_t hits = 0, points = 0;
            for (unsigned r = 0; r <= rings; ++r) {
                const auto n = next();
                for (unsigned v = 0; v < n; ++v) {
                    const auto rx = std::int32_t(next()), ry = std::int32_t(next()), rz = std::int32_t(next());
                    sectionLo = std::min(sectionLo, origin + rz * step);
                    sectionHi = std::max(sectionHi, origin + rz * step);
                    if (r != 0) continue;
                    const double x = dx + 2 * (t.xyOffset + double(rx)) * scale;
                    const double y = dy + 2 * (t.xyOffset + double(ry)) * scale;
                    if (x < 0 || x > 1 || y < 0 || y > 1) continue;
                    ++points;
                    double gz = INFINITY;
                    for (const auto& m : meshes) {
                        bool use = false;
                        for (auto a : m.attributes) if (a.first == 100 && (a.second == 3 || a.second == 10)) use = true;
                        if (!use) continue;
                        if (m.triangles.size() != m.triangle_z.size() * 2) throw std::runtime_error("XYZ shape");
                        for (std::size_t q = 0; q + 5 < m.triangles.size(); q += 6) {
                            const double ax = m.triangles[q], ay = m.triangles[q+1];
                            const double bx = m.triangles[q+2], by = m.triangles[q+3];
                            const double cx = m.triangles[q+4], cy = m.triangles[q+5];
                            const double det = (by-cy)*(ax-cx)+(cx-bx)*(ay-cy);
                            if (std::abs(det) < 1e-16) continue;
                            const double a = ((by-cy)*(x-cx)+(cx-bx)*(y-cy))/det;
                            const double b = ((cy-ay)*(x-cx)+(ax-cx)*(y-cy))/det;
                            const double c = 1-a-b;
                            if (a < -1e-8 || b < -1e-8 || c < -1e-8) continue;
                            gz = std::min(gz, (a*m.triangle_z[q/2]+b*m.triangle_z[q/2+1]+c*m.triangle_z[q/2+2])*m.z_div);
                        }
                    }
                    if (!std::isfinite(gz)) continue;
                    ++hits;
                    const double z = origin + rz * step;
                    baseLo = std::min(baseLo,z); baseHi = std::max(baseHi,z);
                    groundLo = std::min(groundLo,gz); groundHi = std::max(groundHi,gz);
                    diffLo = std::min(diffLo,z-gz); diffHi = std::max(diffHi,z-gz);
                }
            }
            if (building == 1194) sections.push_back({part, sectionLo, sectionHi, roof});
            if (points) ++candidates;
            if (!hits) continue;
            ++covered;
            std::cout << "building=" << building << " part=" << part << " hits=" << hits << '/' << points
                      << " raw_scaled=" << baseLo-origin << ':' << baseHi-origin
                      << " base=" << baseLo << ':' << baseHi << " ground=" << groundLo << ':' << groundHi
                      << " delta=" << diffLo << ':' << diffHi << '\n';
        }
        ++building;
    }
    std::cout << "buildings=" << building << " candidate_parts=" << candidates << " covered_parts=" << covered << '\n';
    double lowest = INFINITY;
    for (const auto& a : sections) lowest = std::min(lowest, a.baseLo);
    unsigned upper = 0, matched = 0;
    for (const auto& a : sections) {
        double gap = INFINITY; int lower = -1; double lowerRoof = NAN;
        for (const auto& b : sections) {
            if (b.part == a.part || b.baseLo >= a.baseLo) continue;
            const double d = std::max(std::abs(a.baseLo-b.roof), std::abs(a.baseHi-b.roof));
            if (d < gap) { gap = d; lower = int(b.part); lowerRoof = b.roof; }
        }
        const bool elevated = a.baseLo > lowest + 2.0;
        if (elevated) { ++upper; if (gap <= 2.0) ++matched; }
        std::cout << "section1194 part=" << a.part << " base=" << a.baseLo << ':' << a.baseHi
                  << " roof=" << a.roof << " upper=" << elevated << " lower=" << lower
                  << " lower_roof=" << lowerRoof << " gap=" << gap << '\n';
    }
    std::cout << "section1194 total=" << sections.size() << " upper=" << upper
              << " matched=" << matched << " unmatched=" << upper-matched << '\n';
    return covered < 4 || sections.empty() || (upper && matched * 2 < upper) ? 1 : 0;
}
