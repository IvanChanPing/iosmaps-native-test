// mesh.cpp — see mesh.hpp. Build-once compact tile geometry, per-zoom styling, disk form.
#include "mesh.hpp"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <tuple>
#include <unordered_map>
#include <fcntl.h>
#include <unistd.h>

namespace iosmaps::core {
namespace {
// Client attributes for style matching: the values the earlier verified stylesheet test used (light map, standard, GroundMode
// 0 = not the DaVinci detail mode, normal). Meanings inferred from style names (JOURNAL "SLICE 2 FACTS"). Moved from scene.cpp.
constexpr std::pair<std::uint32_t, std::uint32_t> kClient[] = {{65536, 0}, {65537, 0}, {65605, 2}, {65617, 0}};
constexpr float kQ = 32767.f;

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
    for (std::uint32_t s = 0; s < layer.shapes.size(); ++s)
        if (layer.shapeAttrs[s] < out.size()) out[layer.shapeAttrs[s]].push_back(s);
    return out;
}

bool visible(std::uint32_t argb) { return (argb >> 24) != 0; }
std::string hex(std::uint32_t argb) { char t[8]; std::snprintf(t, sizeof t, "%06x", argb & 0xFFFFFFu); return t; }
std::string attrText(const AttrList& attrs) {
    std::string list;
    for (const auto& kv : attrs) list += (list.empty() ? "" : ",") + std::to_string(kv.first) + ":" + std::to_string(kv.second);
    return list;
}

// Quantisation box: the tile square plus every point (Apple shapes can reach past the tile edge), per axis.
void setQuant(TileMesh& m, const std::vector<float>& xy, const std::vector<float>& extra = {}) {
    float minX = 0, maxX = 1, minY = 0, maxY = 1;
    // One quantization domain includes both base chapters before any vertex is packed, including border-crossing lines.
    for (const auto* points : {&xy, &extra}) for (std::size_t i = 0; i + 1 < points->size(); i += 2) {
        if (std::isfinite((*points)[i])) { minX = std::min(minX, (*points)[i]); maxX = std::max(maxX, (*points)[i]); }
        if (std::isfinite((*points)[i + 1])) { minY = std::min(minY, (*points)[i + 1]); maxY = std::max(maxY, (*points)[i + 1]); }
    }
    m.quant[0] = std::max((maxX - minX) / 2, 1e-6f);
    m.quant[1] = std::max((maxY - minY) / 2, 1e-6f);
    m.quant[2] = (minX + maxX) / 2;
    m.quant[3] = (minY + maxY) / 2;
}
std::int16_t q16(float v) { return static_cast<std::int16_t>(std::lrint(std::clamp(v, -1.f, 1.f) * kQ)); }
void pushVertex(TileMesh& m, float x, float y, float nx, float ny) {
    // Normals are stored halved (miter length <= 2); map.vert multiplies by 2.
    m.vertices.push_back({q16((x - m.quant[2]) / m.quant[0]), q16((y - m.quant[3]) / m.quant[1]), q16(nx / 2), q16(ny / 2)});
}

// Distinct attribute lists + style resolution cache for one build.
struct Interner {
    std::map<style::Attrs, std::uint32_t> index;
    std::vector<style::Attrs> list;
    std::uint32_t of(style::Attrs a) {
        const auto it = index.find(a);
        if (it != index.end()) return it->second;
        const auto n = static_cast<std::uint32_t>(list.size());
        index.emplace(a, n);
        list.push_back(std::move(a));
        return n;
    }
};

// Features that matched a style, sorted by (order at orderZoom, style, attribute list, tile feature): equal looks end up
// next to each other in the index list.
struct Candidate { std::uint32_t order; int style; std::uint32_t attrs; std::uint32_t feature; };
std::vector<Candidate> candidates(const ShapeLayer& layer, const std::vector<std::vector<std::uint32_t>>& shapes,
                                  const style::Sheet& sheet, int orderZoom, Interner& interner, TileMesh& m) {
    std::vector<Candidate> out;
    std::map<std::pair<int, std::uint32_t>, std::uint32_t> orderCache;
    for (std::uint32_t f = 1; f < layer.attrs.size(); ++f) {
        ++m.featuresIn;
        auto attrs = withClient(layer.attrs[f]);
        const int s = sheet.match(attrs);
        if (s < 0) { ++m.unmatched; m.unmatchedAttrs.push_back(attrText(layer.attrs[f])); continue; }
        if (shapes[f].empty()) continue;   // matched but no geometry: nothing to draw at any zoom
        const std::uint32_t a = interner.of(std::move(attrs));
        auto it = orderCache.find({s, a});
        if (it == orderCache.end())
            it = orderCache.emplace(std::make_pair(s, a), sheet.resolve(s, interner.list[a], orderZoom).integer(style::kOrder)).first;
        out.push_back({it->second, s, a, f});
    }
    std::stable_sort(out.begin(), out.end(), [](const Candidate& x, const Candidate& y) {
        return std::tie(x.order, x.style, x.attrs, x.feature) < std::tie(y.order, y.style, y.attrs, y.feature);
    });
    return out;
}

std::shared_ptr<MeshStyle> newStyle(std::uint8_t kind, std::shared_ptr<const style::Sheet> sheet) {
    auto st = std::make_shared<MeshStyle>();
    st->kind = kind;
    st->sheet = std::move(sheet);
    return st;
}

void appendRoadGeometry(TileMesh& m, MeshStyle& st, const ShapeLayer& layer, const style::Sheet& sheet,
                        int orderZoom, Interner& interner, TileMesh& evidence);

// Purpose: finish either source through one attribute/index owner. Invocation: both build-once builders.
// Contract: shared attrs span all feature kinds, one partition pass, no geometry work in styleMesh.
// Verification: CI mixed base plus oversized road and disk round-trip cases.
void finishMesh(TileMesh& m, std::shared_ptr<MeshStyle> st, Interner& interner) {
    st->attrs = std::move(interner.list);
    st->roadClass.assign(st->attrs.size(), 0);
    for (std::size_t a = 0; a < st->attrs.size(); ++a)
        for (const auto& kv : st->attrs[a]) if (kv.first == 1) { st->roadClass[a] = kv.second; break; }
    m.style = std::move(st);
    partitionMesh(m);
}
}  // namespace

// Purpose: retain triangle order and feature ranges while bounding each index domain.
// Invocation: both geometry builders, once before saving; never from styleMesh.
// Contract: no topology changes; only vertices shared across a 65536-vertex boundary
// are duplicated. Casing/fill share the same index list. Invalid topology is rejected.
// Verification: oversized rings/roads and repeated styling in the CI host check.
void partitionMesh(TileMesh& m) {
    if (m.indices.size() % 3) throw style::StyleError("mesh: incomplete triangle");
    // The usual tile already fits one UInt16 domain; preserve its arrays without hashing or copying vertices.
    if (m.vertices.size() <= 65536) {
        for (auto i : m.indices) if (i >= m.vertices.size()) throw style::StyleError("mesh: vertex outside tile");
        m.chunks.clear();
        if (!m.indices.empty()) m.chunks.push_back({0, static_cast<std::uint32_t>(m.indices.size()), 0});
        return;
    }
    std::vector<MeshVertex> vertices;
    std::unordered_map<std::uint32_t, std::uint32_t> local;
    m.chunks.clear();
    for (std::size_t i = 0; i < m.indices.size(); i += 3) {
        unsigned added = 0;
        for (unsigned j = 0; j < 3; ++j) {
            if (m.indices[i + j] >= m.vertices.size()) throw style::StyleError("mesh: vertex outside tile");
            if (!local.count(m.indices[i + j])) ++added;
        }
        if (m.chunks.empty() || local.size() + added > 65536) {
            local.clear();
            m.chunks.push_back({static_cast<std::uint32_t>(i), 0, static_cast<std::uint32_t>(vertices.size())});
        }
        for (unsigned j = 0; j < 3; ++j) {
            const auto original = m.indices[i + j];
            auto it = local.find(original);
            if (it == local.end()) {
                it = local.emplace(original, static_cast<std::uint32_t>(local.size())).first;
                vertices.push_back(m.vertices[original]);
            }
            m.indices[i + j] = it->second;
        }
        m.chunks.back().count += 3;
    }
    m.vertices = std::move(vertices);
}

// Purpose: retain all matched style-1 area and line content in one immutable tile allocation.
// Invocation: core local worker and legacy scene host adapter. Contract: shared quantization and interner, cover quad
// remains indices 0..5; positive rings identify areas, zero rings identify lines. Polygon evidence stays separate.
// Verification: CI mixed-content/oversized/disk fixture; real-tile content is visible in the existing tour captures.
TileMesh buildAreaMesh(const VectorTile& base, std::shared_ptr<const style::Sheet> sheet, int orderZoom) {
    TileMesh m;
    auto st = newStyle(0, sheet);
    const ShapeLayer& layer = base.polygons;
    setQuant(m, layer.xy, base.lines.xy);
    // Cover quad = the tile square: vertices 0..3, indices 0..5 (the Cover batch of every area).
    const float quad[8] = {0, 0, 1, 0, 1, 1, 0, 1};
    for (int i = 0; i < 4; ++i) pushVertex(m, quad[2 * i], quad[2 * i + 1], 0, 0);
    m.indices = {0, 1, 2, 0, 2, 3};
    const auto shapes = shapesByFeature(layer);
    Interner interner;
    for (const auto& c : candidates(layer, shapes, *sheet, orderZoom, interner, m)) {
        MeshFeature f;
        f.firstIndex = static_cast<std::uint32_t>(m.indices.size());
        f.style = c.style; f.attrs = c.attrs; f.source = c.feature;
        for (const auto s : shapes[c.feature]) {
            const auto& r = layer.shapes[s];
            if (r.count < 3) continue;
            const float* p = layer.xy.data() + 2 * std::size_t{r.start};
            const auto hub = static_cast<std::uint32_t>(m.vertices.size());
            for (std::uint32_t i = 0; i < r.count; ++i) pushVertex(m, p[2 * i], p[2 * i + 1], 0, 0);
            // Triangle fan per ring (first point as hub); nonzero stencil winding fills the union, opposite rings cancel.
            for (std::uint32_t i = 1; i + 1 < r.count; ++i) { m.indices.push_back(hub); m.indices.push_back(hub + i); m.indices.push_back(hub + i + 1); }
            ++f.rings; ++m.rings;
        }
        f.indexCount = static_cast<std::uint32_t>(m.indices.size()) - f.firstIndex;
        if (f.indexCount) st->features.push_back(f);
    }
    TileMesh lineEvidence;
    appendRoadGeometry(m, *st, base.lines, *sheet, orderZoom, interner, lineEvidence);
    m.baseLineFeatures = lineEvidence.featuresIn;
    m.baseLineUnmatched = lineEvidence.unmatched;
    m.unmatchedBaseLines = std::move(lineEvidence.unmatchedAttrs);
    finishMesh(m, std::move(st), interner);
    return m;
}

namespace {
// Purpose: share the existing compact two-vertices-per-point stroke builder between styles 1 and 20.
// Invocation: buildAreaMesh/buildRoadMesh once per source generation. Contract: caller fixes quantization first;
// casing/fill reuse the same topology, zero-length points and miter rules are unchanged. No uploads or zoom rebuilds.
// Verification: mesh_check compares immutable triangles and mixed-kind disk reloads on Actions.
void appendRoadGeometry(TileMesh& m, MeshStyle& st, const ShapeLayer& layer, const style::Sheet& sheet,
                        int orderZoom, Interner& interner, TileMesh& evidence) {
    const auto shapes = shapesByFeature(layer);
    std::vector<float> pts, nrm;
    for (const auto& c : candidates(layer, shapes, sheet, orderZoom, interner, evidence)) {
        MeshFeature f;
        f.firstIndex = static_cast<std::uint32_t>(m.indices.size());
        f.style = c.style; f.attrs = c.attrs; f.source = c.feature;
        for (const auto s : shapes[c.feature]) {
            const auto& r = layer.shapes[s];
            const float* p = layer.xy.data() + 2 * std::size_t{r.start};
            pts.clear();
            for (std::uint32_t i = 0; i < r.count; ++i) {   // drop repeated points (zero-length segments)
                if (pts.size() >= 2 && pts[pts.size() - 2] == p[2 * i] && pts.back() == p[2 * i + 1]) continue;
                pts.push_back(p[2 * i]); pts.push_back(p[2 * i + 1]);
            }
            const std::size_t n = pts.size() / 2;
            if (n < 2) continue;
            nrm.assign(2 * (n - 1), 0.f);   // left normal of each segment
            for (std::size_t i = 0; i + 1 < n; ++i) {
                const float dx = pts[2 * i + 2] - pts[2 * i], dy = pts[2 * i + 3] - pts[2 * i + 1];
                const float len = std::sqrt(dx * dx + dy * dy);
                nrm[2 * i] = len > 0 ? -dy / len : 0; nrm[2 * i + 1] = len > 0 ? dx / len : 0;
            }
            const auto first = static_cast<std::uint32_t>(m.vertices.size());
            for (std::size_t i = 0; i < n; ++i) {
                float mx, my;
                if (i == 0) { mx = nrm[0]; my = nrm[1]; }
                else if (i + 1 == n) { mx = nrm[2 * i - 2]; my = nrm[2 * i - 1]; }
                else {
                    // Miter: bisector of the two segment normals, lengthened so the stroke keeps its width; limit 2.
                    const float ax = nrm[2 * i - 2], ay = nrm[2 * i - 1], bx = nrm[2 * i], by = nrm[2 * i + 1];
                    const float sx = ax + bx, sy = ay + by, sl = std::sqrt(sx * sx + sy * sy);
                    if (sl < 1e-4f) { mx = bx; my = by; }   // hairpin: no usable bisector
                    else {
                        const float ux = sx / sl, uy = sy / sl, d = std::max(ux * bx + uy * by, 0.5f);
                        mx = ux / d; my = uy / d;
                    }
                }
                pushVertex(m, pts[2 * i], pts[2 * i + 1], mx, my);
                pushVertex(m, pts[2 * i], pts[2 * i + 1], -mx, -my);
            }
            for (std::uint32_t i = 0; i + 1 < n; ++i) {
                const std::uint32_t a = first + 2 * i;   // a = left, a+1 = right, a+2 / a+3 = next point
                for (const std::uint32_t k : {a, a + 1, a + 2, a + 2, a + 1, a + 3}) m.indices.push_back(k);
                ++m.segments;
            }
        }
        f.indexCount = static_cast<std::uint32_t>(m.indices.size()) - f.firstIndex;
        if (f.indexCount) st.features.push_back(f);
    }
}
}  // namespace

TileMesh buildRoadMesh(const VectorTile& roads, std::shared_ptr<const style::Sheet> sheet, int orderZoom) {
    TileMesh m;
    auto st = newStyle(1, sheet);
    setQuant(m, roads.lines.xy);
    Interner interner;
    appendRoadGeometry(m, *st, roads.lines, *sheet, orderZoom, interner, m);
    finishMesh(m, std::move(st), interner);
    return m;
}

// Purpose: derive material batches for retained areas and lines without changing packed geometry.
// Invocation: local restyle/build worker. Contract: rings distinguish feature geometry inside a base tile; all area
// batches precede line passes, and Vulkan sorts casing/fill across both source layers by native PID104.
// Verification: existing style fixtures plus mixed base restyle/disk checks; no new renderer or data source.
StyledTile styleMesh(const MeshStyle& mesh, int zoom) {
    StyledTile out;
    out.features = mesh.features.size();
    const style::Sheet& sheet = *mesh.sheet;
    std::map<std::pair<int, std::uint32_t>, style::Sheet::Values> cache;   // one resolve per distinct (style, attrs)
    const auto resolve = [&](const MeshFeature& f) -> const style::Sheet::Values& {
        auto it = cache.find({f.style, f.attrs});
        if (it == cache.end()) it = cache.emplace(std::make_pair(f.style, f.attrs), sheet.resolve(f.style, mesh.attrs[f.attrs], zoom)).first;
        return it->second;
    };
    if (mesh.kind == 0) {
        struct Area { std::uint32_t order, argb, first, count; };
        std::vector<Area> areas;
        for (const auto& f : mesh.features) {
            if (!f.rings) continue;
            const auto& v = resolve(f);
            std::uint32_t argb = 0;
            if (!v.colour(style::kFillColour, argb) || !visible(argb)) { ++out.invisible; continue; }
            areas.push_back({v.integer(style::kOrder), argb, f.firstIndex, f.indexCount});
        }
        std::stable_sort(areas.begin(), areas.end(), [](const Area& a, const Area& b) { return a.order < b.order; });
        for (const auto& a : areas) {
            out.batches.push_back({DrawBatch::Kind::Stencil, a.first, a.count, 0, 0, a.order, 0});
            out.batches.push_back({DrawBatch::Kind::Cover, 0, 6, a.argb, 0, a.order, 0});
        }
    }
    struct Road { std::uint32_t order, fill, casing; float fillHalf, casingHalf; std::uint32_t first, count; };
    std::vector<Road> list;
    std::map<std::uint32_t, std::map<std::pair<std::uint32_t, std::uint32_t>, std::size_t>> classes;
    std::map<std::pair<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>>, const MeshFeature*> example;
    for (const auto& f : mesh.features) {
        if (f.rings) continue;
        const auto& v = resolve(f);
        std::uint32_t fill = 0, casing = 0;
        float width = 0, casingExtra = 0;
        const bool hasFill = v.colour(style::kFillColour, fill) && visible(fill);
        const bool hasCasing = v.colour(style::kCasingColour, casing) && visible(casing);
        v.number(style::kWidth, width);
        v.number(style::kCasingWidth, casingExtra);
        const float casingWidth = width + 2 * casingExtra;
        if (!std::isfinite(casingWidth)) throw style::StyleError("stylesheet: casing width overflow");
        if ((!hasFill || !(width > 0)) && (!hasCasing || !(casingWidth > 0))) {
            if (mesh.kind == 0) ++out.baseLineInvisible; else ++out.invisible;
            continue;
        }
        list.push_back({v.integer(style::kOrder), hasFill ? fill : 0u, hasCasing ? casing : 0u, width / 2, casingWidth / 2,
                        f.firstIndex, f.indexCount});
        if (const std::uint32_t cls = mesh.roadClass[f.attrs]) {
            const std::pair<std::uint32_t, std::uint32_t> look{hasFill ? fill : 0u, hasCasing ? casing : 0u};
            ++classes[cls][look];
            example.emplace(std::make_pair(cls, look), &f);
        }
    }
    std::stable_sort(list.begin(), list.end(), [](const Road& a, const Road& b) { return a.order < b.order; });
    for (const bool casingPass : {true, false}) {
        // A translucent stroke is masked then covered over the SAME triangles, so it blends once per feature.
        for (std::size_t i = 0; i < list.size();) {
            const auto colour = [&](const Road& r) { return casingPass ? r.casing : r.fill; };
            const auto half = [&](const Road& r) { return casingPass ? r.casingHalf : r.fillHalf; };
            std::size_t j = i + 1;
            const bool opaque = (colour(list[i]) >> 24) == 255;
            while (opaque && j < list.size() && colour(list[j]) == colour(list[i]) && half(list[j]) == half(list[i]) &&
                   list[j].order == list[i].order &&
                   list[j].first == list[j - 1].first + list[j - 1].count) ++j;   // merge only adjacent index ranges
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
        // The same feature resolved at zoom 16: the independently decoded table (JOURNAL) is a zoom-16 table.
        const MeshFeature* ex = example.at({cls, top});
        const auto z16 = sheet.resolve(ex->style, mesh.attrs[ex->attrs], 16);
        std::uint32_t fill16 = 0, casing16 = 0;
        z16.colour(style::kFillColour, fill16);
        z16.colour(style::kCasingColour, casing16);
        out.roadClasses.push_back("class=" + std::to_string(cls) + " features=" + std::to_string(n) + " fill=#" + hex(top.first) +
                                  " casing=#" + hex(top.second) + " z16 fill=#" + hex(fill16) + " casing=#" + hex(casing16));
    }
    return out;
}

// ---- disk form ------------------------------------------------------------------------------------------------------
namespace {
constexpr char kMagic[4] = {'I', 'M', 'C', '2'};
constexpr std::uint32_t kVersion = 2;
struct Header {
    char magic[4];
    std::uint32_t version, kind;
    float quant[4];
    std::uint32_t vertices, indices, features, attrs, indexSize;
    std::uint32_t featuresIn, unmatched, rings, segments;
    std::uint32_t chunks;
};
struct DiskFeature { std::uint32_t first, count; std::int32_t style; std::uint32_t attrs, source, rings; };

struct Writer {
    std::vector<std::uint8_t> bytes;
    void put(const void* p, std::size_t n) { if (!n) return; const auto* b = static_cast<const std::uint8_t*>(p); bytes.insert(bytes.end(), b, b + n); }
    void u32(std::uint32_t v) { put(&v, 4); }
};
struct Reader {
    const std::uint8_t* p; std::size_t left;
    bool get(void* out, std::size_t n) { if (n > left) return false; if (n) { std::memcpy(out, p, n); p += n; left -= n; } return true; }
    bool u32(std::uint32_t& v) { return get(&v, 4); }
};
}  // namespace

// Purpose: retain the finished artifact before releasing raw bytes. Invocation: localWorker only, off UI/render threads.
// Contract: one owner per versioned path; file sync -> rename -> directory sync -> successful acknowledgment. A sync
// failure retains the caller's raw bytes. Verification: CI round-trip/truncation; power-cut behavior follows fsync's contract.
bool writeMesh(const std::string& path, const TileMesh& mesh, std::string& error) {
    if (!mesh.style) { error = "no style table"; return false; }
    const MeshStyle& st = *mesh.style;
    Writer w;
    Header h{};
    std::memcpy(h.magic, kMagic, 4);
    h.version = kVersion; h.kind = st.kind;
    std::memcpy(h.quant, mesh.quant, sizeof h.quant);
    h.vertices = static_cast<std::uint32_t>(mesh.vertices.size());
    h.indices = static_cast<std::uint32_t>(mesh.indices.size());
    h.features = static_cast<std::uint32_t>(st.features.size());
    h.attrs = static_cast<std::uint32_t>(st.attrs.size());
    h.indexSize = mesh.smallIndices() ? 2 : 4;
    h.featuresIn = mesh.featuresIn; h.unmatched = mesh.unmatched; h.rings = mesh.rings; h.segments = mesh.segments;
    h.chunks = static_cast<std::uint32_t>(mesh.chunks.size());
    w.put(&h, sizeof h);
    w.put(mesh.vertices.data(), mesh.vertices.size() * sizeof(MeshVertex));
    if (h.indexSize == 2) {
        for (const auto i : mesh.indices) { const auto s = static_cast<std::uint16_t>(i); w.put(&s, 2); }
    } else {
        w.put(mesh.indices.data(), mesh.indices.size() * 4);
    }
    for (const auto& f : st.features) {
        const DiskFeature d{f.firstIndex, f.indexCount, f.style, f.attrs, f.source, f.rings};
        w.put(&d, sizeof d);
    }
    for (const auto& c : mesh.chunks) { w.u32(c.first); w.u32(c.count); w.u32(c.vertexOffset); }
    for (std::size_t a = 0; a < st.attrs.size(); ++a) {
        w.u32(static_cast<std::uint32_t>(st.attrs[a].size()));
        for (const auto& kv : st.attrs[a]) { w.u32(kv.first); w.u32(kv.second); }
        w.u32(st.roadClass[a]);
    }
    const std::string tmp = path + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) { error = "open " + tmp + ": " + std::strerror(errno); return false; }
    const bool wrote = std::fwrite(w.bytes.data(), 1, w.bytes.size(), f) == w.bytes.size();
    const bool synced = wrote && std::fflush(f) == 0 && fsync(fileno(f)) == 0;
    const bool closed = std::fclose(f) == 0;
    if (!synced || !closed) { error = "write/sync failed"; std::remove(tmp.c_str()); return false; }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) { error = std::string("rename: ") + std::strerror(errno); std::remove(tmp.c_str()); return false; }
    const auto slash = path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
    const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) { error = "directory open after rename failed"; return false; }
    const bool durable = fsync(fd) == 0;
    const bool dirClosed = close(fd) == 0;
    if (!durable || !dirClosed) { error = "directory sync after rename failed"; return false; }
    return true;
}

// Purpose: restore immutable geometry without decoding. Invocation: disk load worker / CI.
// Contract: validate section sizes, local indices, chunk bases, quantization and attributes before publishing style.
// Verification: mesh_check compares every triangle after a round trip and rejects a truncated artifact.
bool readMesh(const std::string& path, std::uint8_t kind, std::shared_ptr<const style::Sheet> sheet, TileMesh& out,
              std::string& error) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { error = "missing"; return false; }
    std::vector<std::uint8_t> bytes;
    std::uint8_t chunk[65536];
    for (std::size_t n; (n = std::fread(chunk, 1, sizeof chunk, f)) > 0;) bytes.insert(bytes.end(), chunk, chunk + n);
    const bool readError = std::ferror(f) != 0;
    std::fclose(f);
    if (readError) { error = "read error"; return false; }
    Reader r{bytes.data(), bytes.size()};
    Header h{};
    if (!r.get(&h, sizeof h) || std::memcmp(h.magic, kMagic, 4) != 0 || h.version != kVersion) { error = "bad header"; return false; }
    if (h.kind != kind || h.indexSize != 2) { error = "wrong kind or index size"; return false; }
    // Size check before any allocation: every section must fit in what is left of the file.
    const std::uint64_t need = std::uint64_t{h.vertices} * sizeof(MeshVertex) + std::uint64_t{h.indices} * h.indexSize +
                               std::uint64_t{h.features} * sizeof(DiskFeature) + std::uint64_t{h.chunks} * 12 +
                               std::uint64_t{h.attrs} * 8;
    if (need > r.left) { error = "truncated"; return false; }
    auto st = std::make_shared<MeshStyle>();
    st->kind = kind;
    st->sheet = sheet;
    out = TileMesh{};
    std::memcpy(out.quant, h.quant, sizeof out.quant);
    for (float q : out.quant) if (!std::isfinite(q)) { error = "invalid quantization"; return false; }
    if (!(out.quant[0] > 0) || !(out.quant[1] > 0)) { error = "invalid quantization scale"; return false; }
    out.featuresIn = h.featuresIn; out.unmatched = h.unmatched; out.rings = h.rings; out.segments = h.segments;
    out.vertices.resize(h.vertices);
    r.get(out.vertices.data(), out.vertices.size() * sizeof(MeshVertex));
    out.indices.resize(h.indices);
    for (auto& i : out.indices) {
        // Header validation admits UInt16 only; consume the checked value, never an unwritten output parameter.
        std::uint16_t s = 0;
        if (!r.get(&s, sizeof s)) { error = "truncated indices"; return false; }
        i = s;
        if (i >= h.vertices) { error = "index out of range"; return false; }
    }
    st->features.resize(h.features);
    for (auto& feature : st->features) {
        DiskFeature d;
        r.get(&d, sizeof d);
        if (std::uint64_t{d.first} + d.count > h.indices || d.style < 0 || static_cast<std::size_t>(d.style) >= sheet->styleCount() ||
            d.attrs >= h.attrs) { error = "feature out of range"; return false; }
        feature = {d.first, d.count, d.style, d.attrs, d.source, d.rings};
    }
    out.chunks.resize(h.chunks);
    std::uint64_t nextIndex = 0;
    for (auto& c : out.chunks) {
        r.u32(c.first); r.u32(c.count); r.u32(c.vertexOffset);
        if (c.first != nextIndex || !c.count || c.count % 3 || nextIndex + c.count > h.indices || c.vertexOffset > INT32_MAX) {
            error = "invalid chunk range"; return false;
        }
        for (std::uint64_t i = c.first; i < nextIndex + c.count; ++i)
            if (std::uint64_t{c.vertexOffset} + out.indices[i] >= h.vertices) { error = "invalid chunk vertex"; return false; }
        nextIndex += c.count;
    }
    if (nextIndex != h.indices) { error = "incomplete chunks"; return false; }
    st->attrs.resize(h.attrs);
    st->roadClass.resize(h.attrs);
    for (std::uint32_t a = 0; a < h.attrs; ++a) {
        std::uint32_t n = 0;
        if (!r.u32(n) || n > 64 || std::uint64_t{n} * 8 + 4 > r.left) { error = "attrs out of range"; return false; }
        st->attrs[a].resize(n);
        for (auto& kv : st->attrs[a]) { r.u32(kv.first); r.u32(kv.second); }
        for (std::size_t i = 1; i < st->attrs[a].size(); ++i)
            if (st->attrs[a][i - 1].first >= st->attrs[a][i].first) { error = "unordered attributes"; return false; }
        r.u32(st->roadClass[a]);
    }
    if (r.left != 0) { error = "trailing bytes"; return false; }
    out.style = std::move(st);
    return true;
}
}  // namespace iosmaps::core
