#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <vector>
// Purpose: one shared source-triangle clipping/coverage/depth model for host renderer comparisons.
// Invocation: include after the existing host verifier's require/size declarations; feed actual source triangles.
// Contract: original CTS floor/ceil vertex alternatives and three-subpixel sample box; shared-edge evidence,
// homogeneous clipping and explicit depth/varying intervals. This preserves the reviewed building model,
// including its stated per-operation precision interpretation, not a proof of accumulated error.
// Sources: VK-GL-CTS a6d9cad05 calculateTriangleCoverage; Vulkan fundamentals Floating-Point Computation.
// Verification: unchanged168case building matrix and its omission/material controls after extraction.
struct TriangleReference {
    using Clip = std::array<double,5>; // homogeneous XYZW plus the clipped ground-distance varying
    using Point = std::array<double,3>;
    using EdgeKey = std::array<double,6>;
    struct Edge { bool positive = false, negative = false; };
    struct Triangle {
        Point p[3];
        double invW[3]{}, ground[3]{};
        std::array<float,3> normal{};
        EdgeKey edges[3];
        uint32_t first = 0, albedo = 0;
        std::array<uint8_t,4> colour{};
        double area = 0, minX = 0, maxX = 0, minY = 0, maxY = 0;
    };
    struct Hit { const Triangle* triangle; unsigned uncertain; double low, high, groundLow, groundHigh; };
    double grid;
    std::vector<Triangle> triangles;
    std::map<EdgeKey,Edge> edges;
    TriangleReference(uint32_t vkBits, uint32_t glBits) {
        require(vkBits >= 4 && vkBits <= 16 && glBits >= 4 && glBits <= 16,
                "building_reference_raster_precision");
        grid = std::ldexp(1.0,-std::min(vkBits,glBits));
    }
    static EdgeKey edgeKey(Point a, Point b) {
        if (b < a) std::swap(a,b);
        return {a[0],a[1],a[2],b[0],b[1],b[2]};
    }
    static double cross(Point a, Point b, double x, double y) {
        return (b[0]-a[0])*(y-a[1])-(b[1]-a[1])*(x-a[0]);
    }
    static double plane(const Clip& p, int n) { return p[3] + (n%2 ? -p[n/2] : p[n/2]); }
    // Purpose: apply the native homogeneous view volume before projection. Invocation: each
    // source triangle. Contract: canonical intersections preserve shared vertices; no geometry
    // is added outside the six planes. Verification: pitched and clamped real-scene cases.
    static std::vector<Clip> clipped(std::vector<Clip> polygon) {
        for (int n = 0; n < 6 && !polygon.empty(); ++n) {
            std::vector<Clip> next;
            for (size_t i = 0; i < polygon.size(); ++i) {
                Clip a = polygon[i], b = polygon[(i+1)%polygon.size()];
                bool inA = plane(a,n) >= 0, inB = plane(b,n) >= 0;
                if (inA) next.push_back(a);
                if (inA == inB) continue;
                // Canonical endpoint order keeps a shared clipped edge identical in both faces.
                if (b < a) std::swap(a,b);
                double f = plane(a,n)/(plane(a,n)-plane(b,n));
                Clip p{}; for (size_t k = 0; k < p.size(); ++k) p[k] = a[k]+f*(b[k]-a[k]);
                p[n/2] = n%2 ? p[3] : -p[3];
                next.push_back(p);
            }
            polygon = std::move(next);
        }
        return polygon;
    }
    // Purpose: project a clipped source polygon with unchanged per-triangle metadata and edge-friend bookkeeping.
    // Invocation: each original source triangle. Contract: source order retained; clipping fans share metadata.
    void append(std::vector<Clip> polygon, const Triangle& attributes) {
        polygon = clipped(std::move(polygon));
        for (size_t fan = 1; fan+1 < polygon.size(); ++fan) {
            Clip clip[]{polygon[0],polygon[fan],polygon[fan+1]};
            Triangle t = attributes;
            for (int i = 0; i < 3; ++i) {
                require(clip[i][3] > 0,"building_reference_clip_w");
                t.p[i] = {(clip[i][0]/clip[i][3]+1)*size/2,
                          (1-clip[i][1]/clip[i][3])*size/2,(clip[i][2]/clip[i][3]+1)*.5};
                t.invW[i] = 1/clip[i][3]; t.ground[i] = clip[i][4];
            }
            t.area = cross(t.p[0],t.p[1],t.p[2][0],t.p[2][1]);
            if (t.area == 0) continue;
            if (t.area < 0) {
                std::swap(t.p[1],t.p[2]); std::swap(t.invW[1],t.invW[2]);
                std::swap(t.ground[1],t.ground[2]); t.area = -t.area;
            }
            t.minX = std::min({t.p[0][0],t.p[1][0],t.p[2][0]});
            t.maxX = std::max({t.p[0][0],t.p[1][0],t.p[2][0]});
            t.minY = std::min({t.p[0][1],t.p[1][1],t.p[2][1]});
            t.maxY = std::max({t.p[0][1],t.p[1][1],t.p[2][1]});
            for (int i = 0; i < 3; ++i) {
                t.edges[i] = edgeKey(t.p[i],t.p[(i+1)%3]);
                auto& edge = edges[t.edges[i]];
                double side = cross({t.edges[i][0],t.edges[i][1],t.edges[i][2]},
                                    {t.edges[i][3],t.edges[i][4],t.edges[i][5]},
                                    t.p[(i+2)%3][0],t.p[(i+2)%3][1]);
                edge.positive = edge.positive || side > 0; edge.negative = edge.negative || side < 0;
            }
            triangles.push_back(t);
        }
    }
    std::array<Point,4> rounded(Point p) const {
        double x0 = std::floor(p[0]/grid)*grid, x1 = std::ceil(p[0]/grid)*grid;
        double y0 = std::floor(p[1]/grid)*grid, y1 = std::ceil(p[1]/grid)*grid;
        return {Point{x0,y0,p[2]},Point{x1,y0,p[2]},Point{x1,y1,p[2]},Point{x0,y1,p[2]}};
    }
    // Purpose: classify source coverage and a possible depth interval. Invocation: mismatched
    // sample only. Contract: queried raster grid, CTS hit box, explicit fixed-function/D24
    // precision; not a colour threshold. Verification: missing-draw controls and depth probes.
    bool coverage(const Triangle& t, double x, double y, Hit& hit) const {
        // CTS single-sample hit box: three subpixels for accumulated raster arithmetic.
        const double radius = 3*grid;
        if (x < t.minX-radius-grid || x > t.maxX+radius+grid ||
            y < t.minY-radius-grid || y > t.maxY+radius+grid) return false;
        auto a = rounded(t.p[0]), b = rounded(t.p[1]), c = rounded(t.p[2]);
        const std::array<Point,4> vertices[]{a,b,c};
        const double infinity = std::numeric_limits<double>::infinity();
        hit = {&t,0,infinity,-infinity,infinity,-infinity};
        for (int edge = 0; edge < 3; ++edge) {
            double low = std::numeric_limits<double>::infinity(), high = -low;
            for (auto v : vertices[edge]) for (auto w : vertices[(edge+1)%3])
                for (double dx : {-radius,radius}) for (double dy : {-radius,radius}) {
                    double value = cross(v,w,x+dx,y+dy);
                    low = std::min(low,value); high = std::max(high,value);
                }
            if (high < 0) return false;
            if (low <= 0) hit.uncertain |= 1u << edge;
        }
        for (auto p0 : a) for (auto p1 : b) for (auto p2 : c) {
            double area = cross(p0,p1,p2[0],p2[1]);
            if (area <= 0) continue;
            for (double dx : {-radius,0.0,radius}) for (double dy : {-radius,0.0,radius}) {
                double weights[]{cross(p1,p2,x+dx,y+dy)/area,cross(p2,p0,x+dx,y+dy)/area,
                                 cross(p0,p1,x+dx,y+dy)/area};
                if (*std::min_element(weights,weights+3) < 0) continue;
                double z = weights[0]*p0[2]+weights[1]*p1[2]+weights[2]*p2[2];
                hit.low = std::min(hit.low,z); hit.high = std::max(hit.high,z);
                double denominator = 0, ground = 0;
                for (int i = 0; i < 3; ++i) {
                    denominator += weights[i]*t.invW[i];
                    ground += weights[i]*t.invW[i]*t.ground[i];
                }
                require(denominator > 0,"building_reference_interpolation_w");
                ground /= denominator;
                hit.groundLow = std::min(hit.groundLow,ground);
                hit.groundHigh = std::max(hit.groundHigh,ground);
            }
        }
        if (!std::isfinite(hit.low)) {
            hit.low = std::min({t.p[0][2],t.p[1][2],t.p[2][2]});
            hit.high = std::max({t.p[0][2],t.p[1][2],t.p[2][2]});
            hit.groundLow = std::min({t.ground[0],t.ground[1],t.ground[2]});
            hit.groundHigh = std::max({t.ground[0],t.ground[1],t.ground[2]});
        }
        // Vulkan specifies about one part in 100000 for individual fixed-function operations.
        // This checker applies that sentence to the interpolated result as its own acceptance
        // model, not as a proof of accumulated error. Add D24's adjacent conversion step;
        // values outside this per-triangle interval still fail.
        double error = std::max(std::abs(hit.low),std::abs(hit.high))*1e-5 + 1.0/16777215;
        hit.low -= error; hit.high += error;
        double varyingError = std::max(std::abs(hit.groundLow),std::abs(hit.groundHigh))*1e-5;
        hit.groundLow -= varyingError; hit.groundHigh += varyingError;
        return true;
    }
};
