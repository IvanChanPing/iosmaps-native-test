// mesh.cpp — see mesh.hpp. Build-once compact tile geometry, per-zoom styling, disk form.
#include "mesh.hpp"
#include "third_party/meshoptimizer/meshoptimizer.h"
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
void setQuant(TileMesh& m, const std::vector<float>& xy, const std::vector<float>& extra = {},
              const std::vector<float>& points = {}) {
    float minX = 0, maxX = 1, minY = 0, maxY = 1;
    // One quantization domain includes both base chapters before any vertex is packed, including border-crossing lines.
    for (const auto* source : {&xy, &extra, &points}) for (std::size_t i = 0; i + 1 < source->size(); i += 2) {
        if (std::isfinite((*source)[i])) { minX = std::min(minX, (*source)[i]); maxX = std::max(maxX, (*source)[i]); }
        if (std::isfinite((*source)[i + 1])) { minY = std::min(minY, (*source)[i + 1]); maxY = std::max(maxY, (*source)[i + 1]); }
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

// Purpose: port NativeMapGeometry::roadAnchor's longest source path into compact retained label data.
// Invocation: base/road builders before finishMesh; same worker and same attribute interner as geometry.
// Contract: source text/locales stay intact even without a matching style; no glyph work or zoom-specific pruning.
// Paths use the tile quantization domain and 4 bytes per point, including source points beyond the tile boundary.
// Verification: mesh_check checks source attrs, quantization, disk round trip and restyle identity on Actions.
void appendLabels(TileMesh& m, MeshStyle& st, const ShapeLayer& layer,
                  const std::vector<VectorTile::Label>& labels, bool points, Interner& interner) {
    // One source path per shape, shared by every language; same range owner used elsewhere in the compact tile.
    std::map<std::uint32_t, ShapeRange> paths;
    for (const auto& source : labels) {
        if (source.text.empty() && !points && !source.isShield) continue;
        if (std::uint64_t{source.first} + source.count > layer.shapes.size()) throw DecodeError("label shape range");
        std::uint32_t best = source.first;
        double longest = -1;
        for (std::uint32_t s = source.first; s < source.first + source.count; ++s) {
            const auto& shape = layer.shapes[s];
            if (std::uint64_t{shape.start} + shape.count > layer.xy.size() / 2) throw DecodeError("label point range");
            double length = 0;
            for (std::uint32_t p = 1; p < shape.count; ++p) {
                const std::size_t a = 2 * std::size_t{shape.start + p};
                length += std::hypot(layer.xy[a] - layer.xy[a - 2], layer.xy[a + 1] - layer.xy[a - 1]);
            }
            if (shape.count >= (points ? 1u : 2u) && length > longest) { longest = length; best = s; }
        }
        if (longest < 0) continue;
        if (best >= layer.shapeAttrs.size() || layer.shapeAttrs[best] >= layer.attrs.size()) throw DecodeError("label attributes");
        MeshLabel label;
        label.text = source.text; label.language = source.language;label.shield=source.shield;label.isShield=source.isShield;
        const auto& attrs = layer.attrs[layer.shapeAttrs[best]];
        auto value = [&](std::uint32_t key, std::uint32_t fallback) {
            const auto* v = attrValue(attrs, key); return v ? *v : fallback;
        };
        label.point = points ? 1 : 0;
        label.type = points ? value(6, 0) : 0;
        label.rank = value(10, 99); label.minZoom = value(85, 0);
        label.attrs = interner.of(withClient(attrs));
        label.style = st.sheet->match(interner.list[label.attrs]);
        auto found = paths.find(best);
        if (found == paths.end()) {
            const auto& shape = layer.shapes[best];
            const std::size_t count = points ? 1 : shape.count;
            ShapeRange range{static_cast<std::uint32_t>(st.labelPoints.size()), 0};
            for (std::size_t p = 0; p < count; ++p) {
                const auto a = 2 * (std::size_t{shape.start} + p);
                if (!std::isfinite(layer.xy[a]) || !std::isfinite(layer.xy[a + 1])) throw DecodeError("nonfinite label point");
                const LabelPoint q{q16((layer.xy[a] - m.quant[2]) / m.quant[0]), q16((layer.xy[a + 1] - m.quant[3]) / m.quant[1])};
                if (range.count == 0 || q.x != st.labelPoints.back().x || q.y != st.labelPoints.back().y) {
                    st.labelPoints.push_back(q); ++range.count;
                }
            }
            found = paths.emplace(best, range).first;
        }
        label.path = found->second;
        if (label.path.count >= (points ? 1u : 2u)) st.labels.push_back(std::move(label));
    }
}

// Purpose: port the retained RoadLabelChains499f67a source, so block-sized name records have usable continuous paths.
// Invocation: finishMesh once on the tile worker. Contract: source1e-5 tile-unit endpoint tolerance, dot<=0 links,
// straightest continuation and1000-piece walk limit; as in that port, iOS's attribute/distance tie-break is not copied.
// Language/name groups retain their original attrs; identical chain descriptors share one packed point range.
// Verification: Actions shared-path/multilingual/cache checks plus connected/branched line fixture.
void stitchLabels(TileMesh& m,MeshStyle& st) {
    if(st.labels.empty())return;
    auto old=std::move(st.labelPoints);st.labelPoints.clear();std::vector<MeshLabel> labels;
    using Descriptor=std::vector<std::tuple<std::uint32_t,std::uint32_t,bool>>;
    std::map<Descriptor,ShapeRange> ranges;
    auto retain=[&](MeshLabel label,const Descriptor& descriptor){
        auto found=ranges.find(descriptor);
        if(found==ranges.end()){
            ShapeRange range{static_cast<std::uint32_t>(st.labelPoints.size()),0};
            for(const auto& part:descriptor){const auto first=std::get<0>(part),count=std::get<1>(part);const bool reverse=std::get<2>(part);
                for(std::uint32_t i=range.count?1u:0u;i<count;++i){st.labelPoints.push_back(old[first+(reverse?count-1-i:i)]);++range.count;}}
            found=ranges.emplace(descriptor,range).first;
        }
        label.path=found->second;labels.push_back(std::move(label));
    };
    std::map<std::pair<std::string,std::uint32_t>,std::vector<std::size_t>> groups;
    for(std::size_t i=0;i<st.labels.size();++i){const auto& label=st.labels[i];
        if(label.point||label.isShield)retain(label,{{label.path.start,label.path.count,false}});else groups[{label.text,label.language}].push_back(i);}
    for(const auto& group:groups){const auto& ids=group.second;const auto n=ids.size();
        std::vector<int> links(n*2,-1),cluster(n*2);std::vector<LabelPoint> ends;
        auto endpoint=[&](std::size_t e){const auto r=st.labels[ids[e/2]].path;return old[r.start+((e&1)?r.count-1:0)];};
        auto direction=[&](std::size_t e){const auto r=st.labels[ids[e/2]].path;const auto a=old[r.start+((e&1)?r.count-1:0)],b=old[r.start+((e&1)?r.count-2:1)];
            const float dx=(b.x-a.x)*m.quant[0],dy=(b.y-a.y)*m.quant[1],length=std::hypot(dx,dy);return std::array<float,2>{length>0?dx/length:0,length>0?dy/length:0};};
        for(std::size_t e=0;e<n*2;++e){const auto p=endpoint(e);std::size_t c=0;
            for(;c<ends.size();++c)if(std::abs(int(p.x)-ends[c].x)*m.quant[0]/32767.f<=1e-5f&&std::abs(int(p.y)-ends[c].y)*m.quant[1]/32767.f<=1e-5f)break;
            if(c==ends.size())ends.push_back(p);cluster[e]=static_cast<int>(c);}
        for(std::size_t c=0;c<ends.size();++c)for(std::size_t i=0;i<n*2;++i){if(cluster[i]!=static_cast<int>(c)||links[i]>=0)continue;const auto di=direction(i);
            int best=-1;float score=2;
            for(std::size_t j=i+1;j<n*2;++j){if(cluster[j]!=static_cast<int>(c)||links[j]>=0||j/2==i/2)continue;const auto dj=direction(j);const float dot=di[0]*dj[0]+di[1]*dj[1];
                if(dot<=0&&dot<score){score=dot;best=static_cast<int>(j);}}
            if(best>=0){links[i]=best;links[best]=static_cast<int>(i);}}
        std::vector<bool> used(n);
        for(int pass=0;pass<2;++pass)for(std::size_t i=0;i<n;++i){if(used[i])continue;int end=-1;
            if(links[i*2]<0)end=static_cast<int>(i*2);else if(links[i*2+1]<0)end=static_cast<int>(i*2+1);else if(pass)end=static_cast<int>(i*2);
            if(end<0)continue;Descriptor descriptor;const auto owner=ids[std::size_t(end)/2];
            for(unsigned walked=0;end>=0&&!used[std::size_t(end)/2]&&walked<1000;++walked){const auto piece=std::size_t(end)/2;const bool reverse=(end&1)!=0;used[piece]=true;
                const auto r=st.labels[ids[piece]].path;descriptor.emplace_back(r.start,r.count,reverse);end=links[piece*2+(reverse?0:1)];}
            retain(st.labels[owner],descriptor);
        }
    }
    st.labels=std::move(labels);
}

// Purpose: finish either source through one attribute/index owner. Invocation: both build-once builders.
// Contract: shared attrs span all feature kinds, one partition pass, no geometry work in styleMesh.
// Verification: CI mixed base plus oversized road and disk round-trip cases.
void finishMesh(TileMesh& m, std::shared_ptr<MeshStyle> st, Interner& interner) {
    stitchLabels(m,*st);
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
template<class Mesh> void partitionDomain(Mesh& m) {
    if (m.indices.size() % 3) throw style::StyleError("mesh: incomplete triangle");
    // The usual tile already fits one UInt16 domain; preserve its arrays without hashing or copying vertices.
    if (m.vertices.size() <= 65536) {
        for (auto i : m.indices) if (i >= m.vertices.size()) throw style::StyleError("mesh: vertex outside tile");
        m.chunks.clear();
        if (!m.indices.empty()) m.chunks.push_back({0, static_cast<std::uint32_t>(m.indices.size()), 0});
        return;
    }
    decltype(m.vertices) vertices;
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
void partitionMesh(TileMesh& m) { partitionDomain(m); }
void partitionMesh(SolidMesh& m) { partitionDomain(m); }

// Purpose: source13 anchors/captions/attributes without per-POI tile vertex/index buffers.
// Invocation: core local worker once per source identity, or Actions real fixture. Contract: shared source paths,
// same LBL2 transaction/interner/quantization as names; the process text/artwork caches own display pixels.
// Verification: content_check roundtrip and real tour POI draw gate; geometry never rebuilds on zoom.
TileMesh buildPointMesh(const VectorTile& points,std::shared_ptr<const style::Sheet> sheet) {
    TileMesh m;auto st=newStyle(4,sheet);Interner interner;setQuant(m,points.points.xy);
    appendLabels(m,*st,points.points,points.placeLabels,true,interner);
    m.featuresIn=static_cast<std::uint32_t>(points.points.shapes.size());finishMesh(m,std::move(st),interner);return m;
}

// Purpose: retain all matched style-1 area and line content in one immutable tile allocation.
// Invocation: core local worker and legacy scene host adapter. Contract: shared quantization and interner, cover quad
// remains indices 0..5; positive rings identify areas, zero rings identify lines. Polygon evidence stays separate.
// Verification: CI mixed-content/oversized/disk fixture; real-tile content is visible in the existing tour captures.
TileMesh buildAreaMesh(const VectorTile& base, std::shared_ptr<const style::Sheet> sheet, int orderZoom) {
    TileMesh m;
    auto st = newStyle(0, sheet);
    const ShapeLayer& layer = base.polygons;
    setQuant(m, layer.xy, base.lines.xy, base.points.xy);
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
    appendLabels(m, *st, base.lines, base.roadLabels, false, interner);
    appendLabels(m, *st, base.points, base.placeLabels, true, interner);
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
    appendLabels(m, *st, roads.lines, roads.roadLabels, false, interner);
    finishMesh(m, std::move(st), interner);
    return m;
}

// Purpose: port the old flat map's street beds, sidewalks, lane paint and mapped crosswalks into retained compact tiles.
// Invocation: style-58 local worker, using dv3d::read_surface_meshes without a Java wire/expanded GPU stream.
// Contract: XY is the flat-map projection of the source; elevations are not claimed as rendered here. Source triangles
// keep material boundaries/order, meshoptimizer merges only identical packed vertices, and the shared stroke builder
// keeps two vertices per lane point. Source stripe mappings and ground-metre widths survive disk reload/restyling.
// Verification: Actions synthetic/real detail checks; tour content counts and screenshots cover the rendering path.
TileMesh buildDetailMesh(const std::vector<iosmaps::SurfaceMesh>& surfaces, std::shared_ptr<const style::Sheet> sheet,
                         int orderZoom, double tileMetres) {
    if (!std::isfinite(tileMetres) || tileMetres <= 0) throw style::StyleError("detail: invalid metre scale");
    TileMesh m;
    auto st = newStyle(2, sheet);
    st->tileMetres = static_cast<float>(tileMetres);
    ShapeLayer lanes;
    lanes.attrs.emplace_back();
    std::vector<float> positions;
    for (const auto& s : surfaces) {
        if (s.triangles.size() % 6) throw style::StyleError("detail: incomplete triangle");
        positions.insert(positions.end(), s.triangles.begin(), s.triangles.end());
        for (const auto& line : s.lines) {
            if (line.size() % 2) throw style::StyleError("detail: incomplete lane point");
            positions.insert(positions.end(), line.begin(), line.end());
        }
    }
    for (float v : positions) if (!std::isfinite(v)) throw style::StyleError("detail: nonfinite position");
    setQuant(m, positions);
    positions.clear(); positions.shrink_to_fit();
    Interner interner;
    for (std::size_t source = 0; source < surfaces.size(); ++source) {
        const auto& s = surfaces[source];
        // Apple's material list is not required to be sorted; the stylesheet owner requires unique sorted keys.
        const std::map<std::uint32_t, std::uint32_t> ordered(s.attributes.begin(), s.attributes.end());
        const AttrList attrs(ordered.begin(), ordered.end());
        const auto material = attrValue(attrs, 100);
        const bool crosswalk = material && *material == 11;
        if (!s.lines.empty()) {
            lanes.attrs.push_back(attrs);
            for (const auto& line : s.lines) {
                lanes.shapes.push_back({static_cast<std::uint32_t>(lanes.xy.size() / 2), static_cast<std::uint32_t>(line.size() / 2)});
                lanes.shapeAttrs.push_back(static_cast<std::uint32_t>(lanes.attrs.size() - 1));
                lanes.xy.insert(lanes.xy.end(), line.begin(), line.end());
            }
        }
        if (s.triangles.empty()) continue;
        ++m.featuresIn;
        auto client = withClient(attrs);
        const int matched = sheet->match(client);
        if (matched < 0 && !crosswalk) { ++m.unmatched; m.unmatchedAttrs.push_back(attrText(attrs)); continue; }
        MeshFeature f;
        f.firstIndex = static_cast<std::uint32_t>(m.indices.size());
        f.style = matched; f.attrs = interner.of(std::move(client)); f.source = static_cast<std::uint32_t>(source);
        f.rings = static_cast<std::uint32_t>(s.triangles.size() / 6);
        for (std::size_t i = 0; i < s.triangles.size(); i += 2) {
            m.indices.push_back(static_cast<std::uint32_t>(m.vertices.size()));
            pushVertex(m, s.triangles[i], s.triangles[i + 1], 0, 0);
        }
        f.indexCount = static_cast<std::uint32_t>(m.indices.size()) - f.firstIndex;
        st->features.push_back(f);
        std::array<float, 4> stripe{};
        if (crosswalk && s.has_mapping) {
            for (float v : s.mapping) if (!std::isfinite(v)) throw style::StyleError("detail: nonfinite mapping");
            const double length = double(s.mapping[2]) * s.mapping[2] + double(s.mapping[3]) * s.mapping[3];
            if (length > 0) {
                stripe[0] = static_cast<float>(s.mapping[2] / length);
                stripe[1] = static_cast<float>(s.mapping[3] / length);
                stripe[2] = -(stripe[0] * s.mapping[0] + stripe[1] * s.mapping[1]);
                stripe[3] = 1;
                for (float v : stripe) if (!std::isfinite(v)) throw style::StyleError("detail: mapping overflow");
            }
        }
        st->stripes.push_back(stripe);
        m.rings += f.rings;
    }
    appendRoadGeometry(m, *st, lanes, *sheet, orderZoom, interner, m);
    st->stripes.resize(st->features.size());
    if (!m.indices.empty()) {
        std::vector<unsigned int> remap(m.vertices.size());
        const auto count = meshopt_generateVertexRemap(remap.data(), m.indices.data(), m.indices.size(),
                                                       m.vertices.data(), m.vertices.size(), sizeof(MeshVertex));
        std::vector<MeshVertex> compact(count);
        meshopt_remapVertexBuffer(compact.data(), m.vertices.data(), m.vertices.size(), sizeof(MeshVertex), remap.data());
        meshopt_remapIndexBuffer(m.indices.data(), m.indices.data(), m.indices.size(), remap.data());
        m.vertices = std::move(compact);
    }
    finishMesh(m, std::move(st), interner);
    return m;
}

// Purpose: retain the old chapter142 decoder's XY/ring semantics in the existing compact stencil/stroke owners.
// Invocation: style73 build worker, once per source generation. Contract: normalize outer/hole winding for nonzero
// stencil, preserve complete border buildings, and reuse two-vertices-per-point outlines. The reference's no-terrain/
// zero-roof placeholder filter is retained as an app policy, not claimed as an iOS rule. Flat roofs use stencil;
// the same worker adds courtyard-safe12-byte solid roofs/walls through buildSolidMesh before one atomic save.
// Verification: Actions synthetic courtyard/index/cache tests and live Central Park source tile/screenshots.
TileMesh buildFootprintMesh(const iosmaps::BuildingTopology& t,std::shared_ptr<const style::Sheet> sheet,int styleIndex) {
    TileMesh m;auto st=newStyle(3,sheet);
    if(t.stream.empty()){m.style=st;return m;}
    if(t.xyScaleBits<1||t.xyScaleBits>32)throw DecodeError("footprint XY scale");
    const double scale=1.0/double(std::uint64_t{1}<<(t.xyScaleBits-1));
    ShapeLayer rings;rings.attrs={{},{{19,0},{85,16},{65573,0},{65671,0}}};
    std::vector<std::pair<std::uint32_t,std::uint32_t>> parts;
    const auto& s=t.stream;std::size_t at=0;
    auto need=[&](std::size_t n){if(n>s.size()-at)throw DecodeError("footprint topology truncated");};
    while(at<s.size()){
        need(6);const auto count=s[at];at+=6;++m.featuresIn;
        for(std::uint32_t p=0;p<count;++p){need(4);const auto holes=s[at];const auto roof=static_cast<std::int32_t>(s[at+2]);at+=4;
            const auto first=static_cast<std::uint32_t>(rings.shapes.size());std::int32_t ground=INT32_MAX;bool anyZ=false;double outerArea=0;
            for(std::uint32_t r=0;r<=holes;++r){need(1);const auto count=s[at++];need(std::size_t{count}*3);
                std::vector<std::array<float,2>> points;points.reserve(count);
                for(std::uint32_t i=0;i<count;++i){
                    const auto x=static_cast<std::int32_t>(s[at++]),y=static_cast<std::int32_t>(s[at++]),z=static_cast<std::int32_t>(s[at++]);
                    ground=std::min(ground,z);anyZ=anyZ||z!=0;
                    const float px=static_cast<float>((t.xyOffset+double(x))*scale),py=static_cast<float>((t.xyOffset+double(y))*scale);
                    if(!std::isfinite(px)||!std::isfinite(py))throw DecodeError("footprint coordinate");points.push_back({px,py});
                }
                if(points.size()>1&&points.front()==points.back())points.pop_back();
                double area=0;for(std::size_t i=0;i<points.size();++i){const auto& a=points[i];const auto& b=points[(i+1)%points.size()];area+=double(a[0])*b[1]-double(b[0])*a[1];}
                if(r==0)outerArea=std::abs(area)/2;
                if((r==0&&area<0)||(r!=0&&area>0))std::reverse(points.begin(),points.end());
                ShapeRange range{static_cast<std::uint32_t>(rings.xy.size()/2),static_cast<std::uint32_t>(points.size())};
                for(const auto& v:points){rings.xy.push_back(v[0]);rings.xy.push_back(v[1]);}
                rings.shapes.push_back(range);rings.shapeAttrs.push_back(1);
            }
            if(!buildingSliver(anyZ,outerArea)&&roof>ground)parts.push_back({first,holes+1});
        }
    }
    setQuant(m,rings.xy);const float quad[]={0,0,1,0,1,1,0,1};
    for(unsigned i=0;i<4;++i)pushVertex(m,quad[i*2],quad[i*2+1],0,0);m.indices={0,1,2,0,2,3};
    st->attrs={withClient(rings.attrs[1])};st->roadClass={0};
    for(const auto& part:parts){
        std::array<float,4> bounds{1e30f,1e30f,-1e30f,-1e30f};
        MeshFeature fill;fill.firstIndex=static_cast<std::uint32_t>(m.indices.size());fill.style=styleIndex;fill.attrs=0;fill.source=part.first;
        for(std::uint32_t r=part.first;r<part.first+part.second;++r){const auto range=rings.shapes[r];if(range.count<3)continue;
            const auto hub=static_cast<std::uint32_t>(m.vertices.size());
            for(std::uint32_t i=0;i<range.count;++i){const auto p=2*std::size_t{range.start+i};pushVertex(m,rings.xy[p],rings.xy[p+1],0,0);
                bounds[0]=std::min(bounds[0],rings.xy[p]);bounds[1]=std::min(bounds[1],rings.xy[p+1]);
                bounds[2]=std::max(bounds[2],rings.xy[p]);bounds[3]=std::max(bounds[3],rings.xy[p+1]);}
            for(std::uint32_t i=1;i+1<range.count;++i){m.indices.push_back(hub);m.indices.push_back(hub+i);m.indices.push_back(hub+i+1);}++fill.rings;
        }
        fill.indexCount=static_cast<std::uint32_t>(m.indices.size())-fill.firstIndex;if(fill.indexCount){st->features.push_back(fill);st->bounds.push_back(bounds);m.rings+=fill.rings;}
        MeshFeature line;line.firstIndex=static_cast<std::uint32_t>(m.indices.size());line.style=styleIndex;line.source=part.first;
        for(std::uint32_t r=part.first;r<part.first+part.second;++r){const auto range=rings.shapes[r];if(range.count<3)continue;
            const auto first=static_cast<std::uint32_t>(m.vertices.size());
            for(std::uint32_t i=0;i<=range.count;++i){const auto a=range.start+(i+range.count-1)%range.count,b=range.start+i%range.count,c=range.start+(i+1)%range.count;
                const float ax=rings.xy[b*2]-rings.xy[a*2],ay=rings.xy[b*2+1]-rings.xy[a*2+1],bx=rings.xy[c*2]-rings.xy[b*2],by=rings.xy[c*2+1]-rings.xy[b*2+1];
                const float al=std::hypot(ax,ay),bl=std::hypot(bx,by);float nx=0,ny=0;
                if(al>0&&bl>0){const float sx=-ay/al-by/bl,sy=ax/al+bx/bl,len=std::hypot(sx,sy);if(len>0){const float d=std::max((sx/len)*(-by/bl)+(sy/len)*(bx/bl),0.5f);nx=sx/len/d;ny=sy/len/d;}}
                pushVertex(m,rings.xy[b*2],rings.xy[b*2+1],nx,ny);pushVertex(m,rings.xy[b*2],rings.xy[b*2+1],-nx,-ny);
            }
            for(std::uint32_t i=0;i<range.count;++i){const auto a=first+i*2;for(auto v:{a,a+1,a+2,a+2,a+1,a+3})m.indices.push_back(v);++m.segments;}
        }
        line.indexCount=static_cast<std::uint32_t>(m.indices.size())-line.firstIndex;if(line.indexCount){st->features.push_back(line);st->bounds.push_back(bounds);}
    }
    m.style=std::move(st);partitionMesh(m);m.solid=buildSolidMesh(t,m.quant);return m;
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
    if(mesh.kind==3){
        // Native standard-map building style4023: PID163 roof,93 outline,97 width; shared geometry is zoom-independent.
        // Invocation: worker restyle/cache reload. Verification: actual sheet provenance and Actions footprint checks.
        if(mesh.bounds.size()!=mesh.features.size())throw DecodeError("footprint bounds count");
        for(std::size_t i=0;i<mesh.features.size();++i){const auto& f=mesh.features[i];const auto& v=resolve(f);std::uint32_t color=0;float width=0;
            const auto firstBatch=out.batches.size();
            if(f.rings){v.colour(163,color);if(visible(color)){out.batches.push_back({DrawBatch::Kind::Stencil,f.firstIndex,f.indexCount,0,0,0,0});out.batches.push_back({DrawBatch::Kind::Cover,0,6,color,0,0,0});}}
            else{v.colour(93,color);v.number(97,width);if(visible(color)&&width>0)out.batches.push_back({DrawBatch::Kind::Line,f.firstIndex,f.indexCount,color,width/2,0,0});}
            for(auto b=firstBatch;b<out.batches.size();++b){out.batches[b].bounds=mesh.bounds[i];out.batches[b].bounded=true;}
        }
        return out;
    }
    if (mesh.kind == 2) {
        // Purpose: reproduce MapFlatLayers' flat detail passes without its per-frame style/geometry work.
        // Contract: terrain below base, land cover above base but below roads, then surfaces, lanes, crosswalks;
        // native PID104 sorts only within its semantic pass. PINEMarkingColor
        // attr101 selects the retained Apple palette (the lane PID92 is a placeholder), width PID94 is in metres.
        // Crosswalk white/1:1 affine stripe matches the existing flat reference; DvMt textures/3D are separate work.
        // Verification: detail_check exercises all passes, width units, mappings and identical post-cache batches.
        constexpr std::uint32_t paint[] = {0, 0xfffffb00u, 0xfff0f0f0u, 0xff0096ffu, 0xffff2600u, 0xff9437ffu};
        for (std::size_t i = 0; i < mesh.features.size(); ++i) {
            const auto& f = mesh.features[i];
            const auto& attrs = mesh.attrs[f.attrs];
            const auto material = attrValue(attrs, 100);
            const auto marking = attrValue(attrs, 101);
            const bool crosswalk = f.rings && material && *material == 11;
            std::uint32_t color = 0, order = 0;
            float half = 0;
            std::uint8_t pass = 3;
            if (crosswalk) { color = 0xffffffffu; pass = 5; }
            else if (f.style >= 0) {
                const auto& value = resolve(f);
                order = value.integer(style::kOrder);
                if (!f.rings) {
                    float width = 0;
                    value.number(style::kWidth, width);
                    if (marking && *marking < sizeof paint / sizeof *paint) color = paint[*marking];
                    half = width / (2 * mesh.tileMetres);
                    pass = 4;
                    if (!(half > 0)) color = 0;
                } else {
                    value.colour(style::kFillColour, color);
                    if (material && *material == 3) pass = 0;
                    // Purpose: prevent high-order PINE land-cover fills from painting over low-order road beds.
                    // Invocation: detailed-tile build/restyle; renderer consumes pass6 before all road passes.
                    // Contract: preserve source triangles, colour, and within-land-cover PID104 order.
                    // Visual: roads remain visible inside parks when zooming into detailed tiles.
                    // Verification: captured17/38676/49274 --road-cover regression at zoom16..19.
                    else if (material && *material == 10) pass = 6;
                }
            }
            if (!visible(color)) { ++out.invisible; continue; }
            DrawBatch b{DrawBatch::Kind::Line, f.firstIndex, f.indexCount, color, half, order, pass};
            b.stripe = mesh.stripes[i];
            b.widthInTileUnits = !f.rings;
            if ((color >> 24) != 255) {
                auto mask = b; mask.kind = DrawBatch::Kind::LineMask; mask.argb = 0;
                out.batches.push_back(mask);
                b.kind = DrawBatch::Kind::LineCover;
            }
            out.batches.push_back(b);
        }
        std::stable_sort(out.batches.begin(), out.batches.end(), [](const DrawBatch& a, const DrawBatch& b) {
            return std::tie(a.pass, a.order) < std::tie(b.pass, b.order);
        });
        return out;
    }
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
    // Kind-2 extension only: base/road IMC2 bytes and producer identities stay compatible.
    // Purpose: make paint metadata as durable as geometry. Invocation: existing atomic writer/reloader.
    // Contract: one mapping per feature plus metre scale; no independent file or partial publication.
    // Verification: detail_check round-trip/truncation on Actions.
    if (st.kind == 2) {
        if (st.stripes.size() != st.features.size()) { error = "detail mapping count"; return false; }
        w.put(&st.tileMetres, sizeof st.tileMetres);
        for (const auto& mapping : st.stripes) w.put(mapping.data(), sizeof(float) * 4);
    }
    // Purpose: persist per-building raster bounds in the same existing durable transaction as geometry.
    // Invocation: footprint producer v2. Contract: kind3 only, one finite XY box per feature; no extra GPU data.
    // Verification: Actions exact bounds round trip and rejection of truncated metadata.
    if(st.kind==3){
        if(st.bounds.size()!=st.features.size()){error="footprint bounds count";return false;}
        for(const auto& box:st.bounds)w.put(box.data(),sizeof(float)*4);
        // SOL1 belongs to this same fsync/rename transaction; no acknowledged flat-only artifact for producer v3.
        // Invocation: source73 worker. Contract: length-delimited12-byte vertices/UInt16 chunks/material identity.
        // Verification: Actions exact round trip plus truncation rejection; no secondary save/publication path.
        const auto& s=mesh.solid;w.u32(0x314c4f53);w.put(&s.heightScale,4);
        w.u32(static_cast<std::uint32_t>(s.vertices.size()));w.u32(static_cast<std::uint32_t>(s.indices.size()));
        w.u32(static_cast<std::uint32_t>(s.chunks.size()));w.u32(static_cast<std::uint32_t>(s.runs.size()));
        w.put(s.vertices.data(),s.vertices.size()*sizeof(SolidVertex));
        for(auto index:s.indices){if(index>65535){error="solid index width";return false;}const auto v=static_cast<std::uint16_t>(index);w.put(&v,2);}
        for(const auto& c:s.chunks){w.u32(c.first);w.u32(c.count);w.u32(c.vertexOffset);}
        for(const auto& run:s.runs){w.u32(run.first);w.u32(run.count);w.put(&run.material,8);}
    }
    // Purpose: atomically persist complete label metadata alongside its immutable source tile.
    // Invocation: base/road/point cache writer. Contract: LBL2 retains full shield kind and explicit presence;
    // detail bytes stay compatible. Existing sync/rename/directory-sync owns the whole transaction.
    // Verification: Actions multilingual label/cache round trip and truncated extension rejection.
    if (st.kind < 2 || st.kind == 4) {
        w.u32(0x324C424C); w.u32(static_cast<std::uint32_t>(st.labels.size()));
        w.u32(static_cast<std::uint32_t>(st.labelPoints.size()));
        w.put(st.labelPoints.data(), st.labelPoints.size() * sizeof(LabelPoint));
        for (const auto& label : st.labels) {
            w.u32(label.language); w.u32(label.attrs); w.u32(label.type); w.u32(label.rank); w.u32(label.minZoom);
            w.u32(label.point|(label.isShield?2u:0u)); // LBL2 flags:point0,shield1; retain even a numerical kind0
            w.u32(static_cast<std::uint32_t>(label.style));
            w.u32(static_cast<std::uint32_t>(label.text.size())); w.u32(label.path.start); w.u32(label.path.count);
            w.put(&label.shield,sizeof label.shield);
            w.put(label.text.data(), label.text.size());
        }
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
        if (std::uint64_t{d.first} + d.count > h.indices || d.style < (kind == 2 ? -1 : 0) ||
            (d.style >= 0 && static_cast<std::size_t>(d.style) >= sheet->styleCount()) ||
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
    if (kind == 2) {
        if (!r.get(&st->tileMetres, sizeof st->tileMetres) || !std::isfinite(st->tileMetres) || st->tileMetres <= 0 ||
            std::uint64_t{h.features} * 16 > r.left) { error = "invalid detail metadata"; return false; }
        st->stripes.resize(h.features);
        for (auto& mapping : st->stripes) {
            if (!r.get(mapping.data(), sizeof(float) * 4)) { error = "truncated detail mapping"; return false; }
            for (float v : mapping) if (!std::isfinite(v)) { error = "invalid detail mapping"; return false; }
        }
    }
    if(kind==3){
        if(std::uint64_t{h.features}*16>r.left){error="truncated footprint bounds";return false;}
        st->bounds.resize(h.features);
        for(auto& box:st->bounds){
            if(!r.get(box.data(),sizeof(float)*4)){error="truncated footprint box";return false;}
            for(float v:box)if(!std::isfinite(v)){error="nonfinite footprint box";return false;}
            if(box[0]>box[2]||box[1]>box[3]){error="inverted footprint box";return false;}
        }
        auto& s=out.solid;std::uint32_t magic=0,nv=0,ni=0,nc=0,nr=0;
        if(!r.u32(magic)||magic!=0x314c4f53||!r.get(&s.heightScale,4)||!std::isfinite(s.heightScale)||s.heightScale<=0||
           !r.u32(nv)||!r.u32(ni)||!r.u32(nc)||!r.u32(nr)||std::uint64_t{nv}*12+std::uint64_t{ni}*2+std::uint64_t{nc}*12+std::uint64_t{nr}*16>r.left){error="invalid solid extension";return false;}
        s.vertices.resize(nv);s.indices.resize(ni);s.chunks.resize(nc);s.runs.resize(nr);
        r.get(s.vertices.data(),s.vertices.size()*sizeof(SolidVertex));
        for(auto& index:s.indices){std::uint16_t v=0;r.get(&v,2);index=v;}
        std::uint64_t next=0;
        for(auto& c:s.chunks){r.u32(c.first);r.u32(c.count);r.u32(c.vertexOffset);
            if(c.first!=next||!c.count||c.count%3||next+c.count>ni||c.vertexOffset>INT32_MAX){error="solid chunk range";return false;}
            for(auto i=next;i<next+c.count;++i)if(std::uint64_t{c.vertexOffset}+s.indices[i]>=nv){error="solid vertex range";return false;}next+=c.count;}
        if(next!=ni){error="solid chunks incomplete";return false;}next=0;
        for(auto& run:s.runs){r.u32(run.first);r.u32(run.count);r.get(&run.material,8);
            if(run.first!=next||!run.count||run.count%3||next+run.count>ni){error="solid material range";return false;}next+=run.count;}
        if(next!=ni){error="solid materials incomplete";return false;}
    }
    // Purpose: validate the whole retained-label extension before publishing the shared style owner.
    // Invocation: base/road disk load. Contract: lengths are bounded by remaining bytes before allocation;
    // attrs/style indices must name this tile's tables. Geometry-only producers use different cache keys.
    // Verification: Actions truncated-label and metadata equality checks.
    if (kind < 2 || kind == 4) {
        std::uint32_t magic = 0, count = 0, points = 0;
        if (!r.u32(magic) || magic != 0x324C424C || !r.u32(count) || !r.u32(points) ||
            std::uint64_t{points} * sizeof(LabelPoint) + std::uint64_t{count} * 48 > r.left) {
            error = "invalid label extension"; return false;
        }
        st->labelPoints.resize(points);
        if (!r.get(st->labelPoints.data(), std::size_t{points} * sizeof(LabelPoint))) { error = "truncated label paths"; return false; }
        st->labels.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            MeshLabel label;
            std::uint32_t s = 0, text = 0, flags = 0;
            if (!r.u32(label.language) || !r.u32(label.attrs) || !r.u32(label.type) || !r.u32(label.rank) ||
                !r.u32(label.minZoom) || !r.u32(flags) || !r.u32(s) || !r.u32(text) ||
                !r.u32(label.path.start) || !r.u32(label.path.count) || !r.get(&label.shield,sizeof label.shield) ||
                flags > 2 || (!(flags&2)&&label.shield) || label.attrs >= h.attrs ||
                (s != UINT32_MAX && s >= sheet->styleCount()) || (text == 0 && flags==0) || text > 4096 ||
                label.path.count < ((flags&1) ? 1u : 2u) ||
                std::uint64_t{label.path.start} + label.path.count > points || text > r.left) {
                error = "invalid label record"; return false;
            }
            label.style = s == UINT32_MAX ? -1 : static_cast<std::int32_t>(s);
            label.point=flags&1;label.isShield=(flags&2)!=0;
            label.text.resize(text);
            if (!r.get(label.text.data(), text) ||
                label.text.find('\0') != std::string::npos) { error = "invalid label payload"; return false; }
            st->labels.push_back(std::move(label));
        }
    }
    if (r.left != 0) { error = "trailing bytes"; return false; }
    out.style = std::move(st);
    return true;
}
}  // namespace iosmaps::core
