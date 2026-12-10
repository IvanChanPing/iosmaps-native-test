// scene.cpp — see scene.hpp. Slice 2 (2026-12-10): every colour, width and order comes from Apple's stylesheet.
#include "scene.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>

namespace iosmaps::core {
namespace {
// Land under everything: dominant colour of Apple's land texture (palette.json of the SHA-1-verified texture downloads,
// 2026-11-30). The stylesheet has no "land" fill for the tile background.
constexpr std::uint32_t kLand = 0xFFF9F5ED;
// Client attributes for style matching: the values the earlier verified stylesheet test used (light map, standard, GroundMode
// 0 = not the DaVinci detail mode, normal). Meanings inferred from style names (JOURNAL "SLICE 2 FACTS").
constexpr std::pair<std::uint32_t, std::uint32_t> kClient[] = {{65536, 0}, {65537, 0}, {65605, 2}, {65617, 0}};

void push(std::vector<float>& v, float x, float y, float nx, float ny) { v.push_back(x); v.push_back(y); v.push_back(nx); v.push_back(ny); }
std::uint32_t vertexCount(const std::vector<float>& v) { return static_cast<std::uint32_t>(v.size() / 4); }

style::Attrs withClient(const AttrList& feature) {
    style::Attrs out(feature.begin(), feature.end());
    // Client state overrides an identically numbered tile attribute; Sheet requires unique sorted keys.
    for (const auto& kv : kClient) {
        const auto i = std::lower_bound(out.begin(), out.end(), kv.first, [](const auto& a, auto key) { return a.first < key; });
        if (i != out.end() && i->first == kv.first) i->second = kv.second;
        else out.insert(i, kv);
    }
    return out;
}

std::vector<std::vector<std::uint32_t>> shapesByFeature(const ShapeLayer& layer) {
    std::vector<std::vector<std::uint32_t>> out(layer.attrs.size());
    for (std::uint32_t s = 0; s < layer.shapes.size(); ++s) out[layer.shapeAttrs[s]].push_back(s);
    return out;
}

// Triangle fan per ring (first vertex as hub); nonzero stencil winding fills the union, opposite rings cancel.
void ringFans(const ShapeLayer& layer, const std::vector<std::uint32_t>& shapes, SceneGeometry& out) {
    for (const auto s : shapes) {
        const auto& r = layer.shapes[s];
        if (r.count < 3) continue;
        const float* p = layer.xy.data() + 2 * std::size_t{r.start};
        for (std::uint32_t i = 1; i + 1 < r.count; ++i) {
            push(out.vertices, p[0], p[1], 0, 0);
            push(out.vertices, p[2 * i], p[2 * i + 1], 0, 0);
            push(out.vertices, p[2 * i + 2], p[2 * i + 3], 0, 0);
        }
        ++out.polygonRings;
    }
}

// One quad (two triangles) per segment, normal = left of the direction.
void segments(const ShapeLayer& layer, const std::vector<std::uint32_t>& shapes, SceneGeometry& out) {
    for (const auto s : shapes) {
        const auto& r = layer.shapes[s];
        const float* p = layer.xy.data() + 2 * std::size_t{r.start};
        for (std::uint32_t i = 0; i + 1 < r.count; ++i) {
            const float x0 = p[2 * i], y0 = p[2 * i + 1], x1 = p[2 * i + 2], y1 = p[2 * i + 3];
            const float dx = x1 - x0, dy = y1 - y0, len = std::sqrt(dx * dx + dy * dy);
            if (!(len > 0)) continue;
            const float nx = -dy / len, ny = dx / len;
            push(out.vertices, x0, y0, nx, ny); push(out.vertices, x0, y0, -nx, -ny); push(out.vertices, x1, y1, nx, ny);
            push(out.vertices, x1, y1, nx, ny); push(out.vertices, x0, y0, -nx, -ny); push(out.vertices, x1, y1, -nx, -ny);
            ++out.lineSegments;
        }
    }
}

bool visible(std::uint32_t argb) { return (argb >> 24) != 0; }
std::string hex(std::uint32_t argb) { char t[8]; std::snprintf(t, sizeof t, "%06x", argb & 0xFFFFFFu); return t; }
void coverQuad(SceneGeometry& out) {
    const float quad[12] = {0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1};   // cover quad = the tile square, vertices 0..5
    for (int i = 0; i < 6; ++i) push(out.vertices, quad[2 * i], quad[2 * i + 1], 0, 0);
}

// Areas of a style-1 tile; needs the cover quad at vertices 0..5 of `out`.
void appendAreas(const VectorTile& base, const style::Sheet& sheet, int zoom, SceneGeometry& out, SceneStats& stats) {
    // Purpose: preserve each area's winding and compositing boundary in PID 104 order.
    // Invocation: buildScene on the load thread. Contract: only rings of ONE feature share a winding stencil; merging
    // independent features can cancel opposite windings and blend overlapping translucent areas only once.
    // Visual: land/water areas retain holes and individual opacity. Verification: CI host scene checks; GPU check in CI.
    struct Area { std::uint32_t order, argb, feature; };
    std::vector<Area> areas;
    const auto areaShapes = shapesByFeature(base.polygons);
    for (std::uint32_t f = 1; f < base.polygons.attrs.size(); ++f) {
        ++stats.polygonFeatures;
        const auto attrs = withClient(base.polygons.attrs[f]);
        const int s = sheet.match(attrs);
        if (s < 0) {   // Apple's sheet has no style for it: not drawn, but reported (iOS draws only matched features)
            ++stats.polygonUnmatched;
            std::string list;
            for (const auto& kv : base.polygons.attrs[f]) list += (list.empty() ? "" : ",") + std::to_string(kv.first) + ":" + std::to_string(kv.second);
            stats.unmatchedPolygons.push_back(list);
            continue;
        }
        const auto v = sheet.resolve(s, attrs, zoom);
        std::uint32_t argb = 0;
        if (!v.colour(style::kFillColour, argb) || !visible(argb)) { ++stats.polygonInvisible; continue; }
        areas.push_back({v.integer(style::kOrder), argb, f});
    }
    std::stable_sort(areas.begin(), areas.end(), [](const Area& a, const Area& b) { return a.order < b.order; });
    for (const auto& area : areas) {
        const auto first = vertexCount(out.vertices);
        ringFans(base.polygons, areaShapes[area.feature], out);
        const auto count = vertexCount(out.vertices) - first;
        if (count) {
            out.batches.push_back({DrawBatch::Kind::Stencil, first, count, 0, 0, area.order, 0});
            out.batches.push_back({DrawBatch::Kind::Cover, 0, 6, area.argb, 0, area.order, 0});
        }
    }
    stats.baseLinesSkipped = base.lines.shapes.size();
}

// Road casing then fill of a style-20 tile.
void appendRoads(const VectorTile& roads, const style::Sheet& sheet, int zoom, SceneGeometry& out, SceneStats& stats) {
    // Roads (style-20 tile): vertices emitted in PID 104 order so runs with equal looks share one batch.
    struct Road { std::uint32_t order, fill, casing; float fillHalf, casingHalf; std::uint32_t feature, first, count; };
    std::vector<Road> list;
    std::map<std::uint32_t, std::map<std::pair<std::uint32_t, std::uint32_t>, std::size_t>> classes;
    std::map<std::pair<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>>, std::pair<int, std::uint32_t>> example;   // -> style, feature
    const auto roadShapes = shapesByFeature(roads.lines);
    for (std::uint32_t f = 1; f < roads.lines.attrs.size(); ++f) {
        ++stats.roadFeatures;
        const auto attrs = withClient(roads.lines.attrs[f]);
        const int s = sheet.match(attrs);
        if (s < 0) { ++stats.roadUnmatched; continue; }
        const auto v = sheet.resolve(s, attrs, zoom);
        std::uint32_t fill = 0, casing = 0;
        float width = 0, casingExtra = 0;
        const bool hasFill = v.colour(style::kFillColour, fill) && visible(fill);
        const bool hasCasing = v.colour(style::kCasingColour, casing) && visible(casing);
        v.number(style::kWidth, width);
        v.number(style::kCasingWidth, casingExtra);
        const float casingWidth = width + 2 * casingExtra;
        if (!std::isfinite(casingWidth)) throw style::StyleError("stylesheet: casing width overflow");
        if ((!hasFill || !(width > 0)) && (!hasCasing || !(casingWidth > 0))) { ++stats.roadInvisible; continue; }
        list.push_back({v.integer(style::kOrder), hasFill ? fill : 0u, hasCasing ? casing : 0u, width / 2, casingWidth / 2, f, 0, 0});
        for (const auto& kv : roads.lines.attrs[f]) {
            if (kv.first == 1) {
                const std::pair<std::uint32_t, std::uint32_t> look{hasFill ? fill : 0u, hasCasing ? casing : 0u};
                ++classes[kv.second][look];
                example.emplace(std::make_pair(kv.second, look), std::make_pair(s, f));
                break;
            }
        }
    }
    std::stable_sort(list.begin(), list.end(), [](const Road& a, const Road& b) { return a.order < b.order; });
    for (auto& r : list) {
        r.first = vertexCount(out.vertices);
        segments(roads.lines, roadShapes[r.feature], out);
        r.count = vertexCount(out.vertices) - r.first;
    }
    for (const bool casingPass : {true, false}) {
        // Purpose: blend a translucent stroke once per feature, including overlapping segment quads at bends.
        // Contract: opaque runs keep their batching; translucent features emit mask then cover over the SAME extruded
        // triangles, so stencil clears even outside the tile square. No extra buffer or CPU geometry cache.
        // Verification: host checks batch pairs; Vulkan CI must render bends and independent overlapping strokes.
        for (std::size_t i = 0; i < list.size();) {
            const auto colour = [&](const Road& r) { return casingPass ? r.casing : r.fill; };
            const auto half = [&](const Road& r) { return casingPass ? r.casingHalf : r.fillHalf; };
            std::size_t j = i + 1;
            const bool opaque = (colour(list[i]) >> 24) == 255;
            while (opaque && j < list.size() && colour(list[j]) == colour(list[i]) && half(list[j]) == half(list[i])) ++j;
            const std::uint32_t first = list[i].first, count = list[j - 1].first + list[j - 1].count - first;
            if (visible(colour(list[i])) && half(list[i]) > 0 && count) {
                const std::uint8_t pass = casingPass ? 1 : 2;
                if (!opaque) out.batches.push_back({DrawBatch::Kind::LineMask, first, count, 0, half(list[i]), list[i].order, pass});
                out.batches.push_back({opaque ? DrawBatch::Kind::Line : DrawBatch::Kind::LineCover,
                                       first, count, colour(list[i]), half(list[i]), list[i].order, pass});
            }
            i = j;
        }
    }
    for (const auto& [cls, pairs] : classes) {
        std::size_t n = 0, best = 0;
        std::pair<std::uint32_t, std::uint32_t> top{};
        for (const auto& [pair, count] : pairs) { n += count; if (count > best) { best = count; top = pair; } }
        // The same feature resolved at zoom 16 too: the independently decoded table (JOURNAL) is a zoom-16 table, and Apple's
        // values change with zoom (pedestrian paths differ between z14 and z15), so CI compares this column.
        const auto& ex = example.at({cls, top});
        const auto z16 = sheet.resolve(ex.first, withClient(roads.lines.attrs[ex.second]), 16);
        std::uint32_t fill16 = 0, casing16 = 0;
        z16.colour(style::kFillColour, fill16);
        z16.colour(style::kCasingColour, casing16);
        stats.roadClasses.push_back("class=" + std::to_string(cls) + " features=" + std::to_string(n) + " fill=#" + hex(top.first) +
                                    " casing=#" + hex(top.second) + " z16 fill=#" + hex(fill16) + " casing=#" + hex(casing16));
    }
}
}  // namespace

SceneGeometry buildStyledScene(const VectorTile& base, const VectorTile& roads, const style::Sheet& sheet, int zoom,
                               SceneStats& stats) {
    SceneGeometry out;
    out.background = kLand;
    coverQuad(out);
    appendAreas(base, sheet, zoom, out, stats);
    appendRoads(roads, sheet, zoom, out, stats);
    return out;
}

SceneGeometry buildAreaTile(const VectorTile& base, const style::Sheet& sheet, int zoom, SceneStats& stats) {
    SceneGeometry out;
    out.background = kLand;
    coverQuad(out);
    appendAreas(base, sheet, zoom, out, stats);
    return out;
}

SceneGeometry buildRoadTile(const VectorTile& roads, const style::Sheet& sheet, int zoom, SceneStats& stats) {
    SceneGeometry out;
    out.background = kLand;
    appendRoads(roads, sheet, zoom, out, stats);
    return out;
}
}  // namespace iosmaps::core
