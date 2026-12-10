// frame_rules.cpp — see frame_rules.hpp. Each function names the Java method it mirrors.
#include "frame_rules.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>

namespace iosmaps::frame {

long long javaLong(double value) {
    if (std::isnan(value)) return 0;
    if (value >= 0x1p63) return std::numeric_limits<long long>::max();
    if (value <= -0x1p63) return std::numeric_limits<long long>::min();
    return static_cast<long long>(value);
}
long long millisToNanos(double ms) { return javaLong(ms * 1e6); }
long long saturatedAdd(long long a, long long b) {
    const auto hi = std::numeric_limits<long long>::max(), lo = std::numeric_limits<long long>::min();
    if (b > 0 && a > hi - b) return hi;
    if (b < 0 && a < lo - b) return lo;
    return a + b;
}
long long saturatedDifference(long long a, long long b) {
    const auto hi = std::numeric_limits<long long>::max(), lo = std::numeric_limits<long long>::min();
    if (b < 0 && a > hi + b) return hi;
    if (b > 0 && a < lo + b) return lo;
    return a - b;
}
static void validateKey(TileKey k) {
    if (k.z < 0 || k.z > 31 || k.x < 0 || k.y < 0) throw std::invalid_argument("invalid XYZ key");
}
TileKey ancestor(TileKey k, int up) {
    validateKey(k);
    if (up < 0 || up > k.z) throw std::invalid_argument("invalid ancestor level");
    return {k.z - up, k.x >> up, k.y >> up};
}

// TileStore.uniformStandIn
StandIn uniformStandIn(const std::vector<TileKey>& requested, const std::function<bool(TileKey)>& resident,
                       bool enabled) {
    if (!enabled) return {-2, {}};
    for (const auto& k : requested) validateKey(k);
    bool allExact = true;
    for (const auto& k : requested) if (!resident(k)) { allExact = false; break; }
    if (allExact) return {0, {}};
    for (int up = 1; up <= 5; ++up) {
        std::vector<TileKey> level; std::set<TileKey> seen;
        bool complete = true;
        for (const auto& k : requested) {
            if (k.z < up) { complete = false; break; }
            const TileKey a = ancestor(k, up);
            if (!resident(a)) { complete = false; break; }
            if (seen.insert(a).second) level.push_back(a);
        }
        if (complete) return {up, level};
    }
    return {-1, {}};
}

// TileStore.keepAncestors (only when memoryPressure < 2) + keepStandInLevel
PinResult addPins(const std::vector<TileKey>& requested, const std::function<long long(TileKey)>& byteSize,
                  int memoryPressure, int standInUp, std::set<TileKey>& pins, PinResult previous) {
    for (const auto& k : requested) validateKey(k);
    if (standInUp > 31) throw std::invalid_argument("invalid stand-in level");
    PinResult r = previous; r.standInPins = 0; r.standInBytes = 0;
    if (memoryPressure < 2) {
        r.ancestorPins = 0; r.ancestorBytes = 0;
        for (int up = 1; up <= 5 && r.ancestorPins < MAX_ANCESTOR_PINS; ++up) {
            for (const auto& key : requested) {
                if (key.z < up || r.ancestorPins >= MAX_ANCESTOR_PINS) continue;
                const TileKey parent = ancestor(key, up);
                if (pins.count(parent)) continue;
                long long size = byteSize(parent);
                if (size < 0) continue;                       // not resident
                size = std::max(1LL, size);
                if (size > ANCESTOR_PIN_BYTES - r.ancestorBytes) continue;
                pins.insert(parent); ++r.ancestorPins; r.ancestorBytes += size;
            }
        }
    }
    if (standInUp > 0) {
        for (const auto& key : requested) {
            if (key.z < standInUp) continue;
            const TileKey a = ancestor(key, standInUp);
            const long long size = byteSize(a);
            if (size < 0) continue;
            if (pins.insert(a).second) { ++r.standInPins; r.standInBytes = saturatedAdd(r.standInBytes, std::max(1LL, size)); }
        }
    }
    return r;
}

// MapRenderCoordinator.sameTiles (gpuId + exact clip)
bool sameTiles(const std::vector<Tile>& a, const std::vector<Tile>& b) {
    if (&a == &b) return true;
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const Tile &x = a[i], &y = b[i];
        if (x.gpuId != y.gpuId || x.x != y.x || x.y != y.y || x.span != y.span || x.left != y.left ||
            x.top != y.top || x.right != y.right || x.bottom != y.bottom) return false;
    }
    return true;
}

// MapRenderCoordinator.coveredBy: subtract each view clip from what is left of t's clip.
bool coveredBy(const Tile& t, const std::vector<Tile>& view) {
    std::vector<std::array<double, 4>> rest{{t.x0(), t.y0(), t.x1(), t.y1()}};
    const double eps = t.span * 1e-9;
    for (const auto& v : view) {
        if (rest.empty()) return true;
        const double vx0 = v.x0(), vy0 = v.y0(), vx1 = v.x1(), vy1 = v.y1();
        std::vector<std::array<double, 4>> next;
        for (const auto& r : rest) {
            if (vx1 <= r[0] + eps || vx0 >= r[2] - eps || vy1 <= r[1] + eps || vy0 >= r[3] - eps) { next.push_back(r); continue; }
            const double ix0 = std::max(r[0], vx0), ix1 = std::min(r[2], vx1), iy0 = std::max(r[1], vy0), iy1 = std::min(r[3], vy1);
            if (ix0 - r[0] > eps) next.push_back({r[0], r[1], ix0, r[3]});
            if (r[2] - ix1 > eps) next.push_back({ix1, r[1], r[2], r[3]});
            if (iy0 - r[1] > eps) next.push_back({ix0, r[1], ix1, iy0});
            if (r[3] - iy1 > eps) next.push_back({ix0, iy1, ix1, r[3]});
        }
        rest = std::move(next);
    }
    return rest.empty();
}
bool covers(const std::vector<Tile>& view, const std::vector<Tile>& waiting) {
    if (view.empty()) return false;
    for (const auto& t : waiting) if (!coveredBy(t, view)) return false;
    return true;
}
double overlap(double ax0, double ay0, double ax1, double ay1, double bx0, double by0, double bx1, double by1) {
    const double w = std::min(ax1, bx1) - std::max(ax0, bx0), h = std::min(ay1, by1) - std::max(ay0, by0);
    return w > 0 && h > 0 ? w * h : 0;
}

std::vector<Tile> clippedFallback(const Tile& tile, const std::vector<Tile>& lastDrawn,
                                  const std::function<bool(const Tile&)>& uploaded) {
    std::vector<Tile> out;
    for (const auto& p : lastDrawn) {
        if (p.geometry == tile.geometry || !uploaded(p)) continue;
        const double x0 = std::max(tile.x0(), p.x0()), x1 = std::min(tile.x1(), p.x1());
        const double y0 = std::max(tile.y0(), p.y0()), y1 = std::min(tile.y1(), p.y1());
        if (x1 <= x0 || y1 <= y0) continue;
        Tile held = p;
        held.left = static_cast<float>((x0 - p.x) / p.span); held.top = static_cast<float>((y0 - p.y) / p.span);
        held.right = static_cast<float>((x1 - p.x) / p.span); held.bottom = static_cast<float>((y1 - p.y) / p.span);
        out.push_back(held);
    }
    return out;
}

// MapRenderCoordinator.heldTiles: incoming tiles the old view does not cover (pan edges, underneath) + old view.
std::vector<Tile> SceneHold::heldTiles(const std::vector<Tile>& incomingTiles) const {
    std::vector<Tile> held;
    held.reserve(complete_.size() + 4);
    for (const auto& t : incomingTiles) if (!coveredBy(t, complete_)) held.push_back(t);
    held.insert(held.end(), complete_.begin(), complete_.end());
    return held;
}
Decision SceneHold::out(const std::vector<Tile>& draw, bool held) const {
    Decision d; d.draw = draw; d.held = held; d.fading = haveFrom_;
    if (haveFrom_) { d.transitionFrom = from_; d.transitionStart = transitionStart_; }
    return d;
}
void SceneHold::reset() {
    haveComplete_ = haveFrom_ = haveTarget_ = false; complete_.clear(); from_.clear(); target_ = 0;
    holdSince_ = transitionStart_ = 0; released_ = completeSeen_ = false; mode_ = -1;
}

// MapRenderCoordinator.holdOrSwitch
Decision SceneHold::holdOrSwitch(const Incoming& in, long long now, double holdMs, bool sceneFade, bool uniformCover,
                                 long long fadeNs, const std::function<bool(const Tile&)>& ready) {
    deferredThisFrame = 0;
    if (mode_ != in.mode || appleColors_ != in.appleColors) { reset(); mode_ = in.mode; appleColors_ = in.appleColors; }
    if (!sceneFade || saturatedDifference(now, transitionStart_) >= fadeNs) haveFrom_ = false;
    if (!in.hasDemand || in.flyover) return out(in.tiles, false);
    if (!haveTarget_ || target_ != in.target) {
        haveTarget_ = true; target_ = in.target; holdSince_ = now; released_ = false; completeSeen_ = false; ++targets;
    }
    std::vector<Tile> waiting;
    for (const auto& t : in.required) {
        if (!t.hasData) { waiting.push_back(t); waitingDataTiles = saturatedAdd(waitingDataTiles, 1); }
        else if (!ready(t)) { waiting.push_back(t); waitingGpuTiles = saturatedAdd(waitingGpuTiles, 1); }
    }
    waitingTiles = saturatedAdd(waitingTiles, static_cast<long long>(waiting.size()));
    bool drawsReady = true;
    for (const auto& t : in.tiles) if (!ready(t)) drawsReady = false;   // every tile asked (marks all used)
    const bool sameAsComplete = haveComplete_ && sameTiles(complete_, in.tiles);
    if (waiting.empty() && drawsReady && (!haveFrom_ || sameAsComplete)) {
        if (!sameAsComplete && haveComplete_ && sceneFade && !released_) {
            from_ = heldTiles(in.tiles); haveFrom_ = true; transitionStart_ = now; ++sceneFades;
        }
        if (!completeSeen_) { ++switches; completeSeen_ = true; }
        complete_ = in.tiles; haveComplete_ = true;
        return out(in.tiles, false);
    }
    const bool expired = !std::isfinite(holdMs) || !(holdMs > 0) || saturatedDifference(now, holdSince_) >= millisToNanos(holdMs);
    if (released_ || expired) {
        if (!released_ && std::isfinite(holdMs) && holdMs > 0) ++timeouts;
        released_ = true; haveComplete_ = false; complete_.clear(); haveFrom_ = false;
        return out(in.tiles, false);
    }
    ++deferredFrames;
    noteDeferred();
    if (!haveComplete_) {
        if (drawsReady && !in.tiles.empty()) { complete_ = in.tiles; haveComplete_ = true; }
        return out(in.tiles, false);
    }
    if (!covers(complete_, waiting)) {
        ++noCover;
        if (uniformCover && drawsReady && !in.tiles.empty()) {
            if (in.uniformUp != -1) {
                if (sceneFade && !haveFrom_ && !sameTiles(complete_, in.tiles)) {
                    from_ = complete_; haveFrom_ = true; transitionStart_ = now; ++sceneFades; ++coverFades;
                }
                complete_ = in.tiles;
                return out(in.tiles, false);
            }
            bool oldReady = true;
            for (const auto& t : complete_) if (!ready(t)) { oldReady = false; break; }
            if (oldReady) { ++mixedHolds; ++holdFrames; return out(complete_, true); }
        }
    }
    for (const auto& t : complete_) if (!ready(t)) return out(in.tiles, false);   // old view must still be drawable
    ++holdFrames;
    return out(heldTiles(in.tiles), true);
}

// Cubic bezier through (0,0),(x1,y1),(x2,y2),(1,1): solve x(t) = x (Newton, then bisection), return y(t).
double cubicBezier(double x1, double y1, double x2, double y2, double x) {
    x = std::clamp(x, 0.0, 1.0);
    const double cx = 3 * x1, bx = 3 * (x2 - x1) - cx, ax = 1 - cx - bx;
    const double cy = 3 * y1, by = 3 * (y2 - y1) - cy, ay = 1 - cy - by;
    auto sx = [&](double t) { return ((ax * t + bx) * t + cx) * t; };
    auto dx = [&](double t) { return (3 * ax * t + 2 * bx) * t + cx; };
    auto sy = [&](double t) { return ((ay * t + by) * t + cy) * t; };
    double t = x;
    for (int i = 0; i < 8; ++i) {
        const double e = sx(t) - x;
        if (std::fabs(e) < 1e-9) return sy(t);
        const double d = dx(t);
        if (std::fabs(d) < 1e-9) break;
        t -= e / d;
    }
    double lo = 0, hi = 1; t = x;
    for (int i = 0; i < 100 && lo < hi; ++i) {
        const double v = sx(t);
        if (std::fabs(v - x) < 1e-9) break;
        if (x > v) lo = t; else hi = t;
        t = (lo + hi) / 2;
    }
    return sy(t);
}

// Adapted from AOSP Path.cpp addBezier and PathInterpolator.java (Apache-2.0,
// Copyright 2006, 2013 The Android Open Source Project; https://www.apache.org/licenses/LICENSE-2.0).
// Purpose: retain the framework's sample selection, rather than uniform parameter or arc-length samples.
// Invocation: static FADE_EASE initialization. Contract: fixed monotone cubic, float operations, 0.002f error.
// Verification: independent Python sample/interpolation fixtures in frame_fix/reference_values.py.
static std::vector<std::array<float, 2>> fadeSamples() {
    using Point = std::array<float, 2>;
    auto point = [](float t) -> Point {
        const float u = 1 - t, uu = u * u, tt = t * t, ttt = tt * t;
        return {(uu * u * 0) + (3 * uu * t * 0) + (3 * u * tt * 0.25f) + ttt,
                (uu * u * 0) + (3 * uu * t * 0) + (3 * u * tt * 1) + ttt};
    };
    const float precision = 0.002f, errorSquared = precision * precision;
    auto subdivide = [&](float t0, Point p0, float t1, Point p1, float& midT, Point& mid) {
        midT = (t1 + t0) / 2; mid = point(midT);
        const float dx = mid[0] - (p1[0] + p0[0]) / 2, dy = mid[1] - (p1[1] + p0[1]) / 2;
        return dx * dx + dy * dy > errorSquared;
    };
    std::map<float, Point> points{{0, point(0)}, {1, point(1)}};
    bool doubleCheck = true;
    auto iter = points.begin(), next = std::next(iter);
    while (next != points.end()) {
        bool split;
        do {
            float midT; Point mid;
            split = subdivide(iter->first, iter->second, next->first, next->second, midT, mid);
            if (!split && doubleCheck) {
                float quarterT; Point quarter;
                split = subdivide(iter->first, iter->second, midT, mid, quarterT, quarter);
                if (split) doubleCheck = false;
            }
            if (split) next = points.emplace(midT, mid).first;
        } while (split);
        iter = next++;
    }
    std::vector<Point> samples;
    for (const auto& p : points) if (samples.empty() || samples.back() != p.second) samples.push_back(p.second);
    return samples;
}
float fadeEase(float t) {
    if (t <= 0) return 0;
    if (t >= 1) return 1;
    static const auto samples = fadeSamples();
    std::size_t start = 0, end = samples.size() - 1;
    while (end - start > 1) {
        const auto mid = (start + end) / 2;
        if (t < samples[mid][0]) end = mid; else start = mid;
    }
    const float range = samples[end][0] - samples[start][0];
    if (range == 0) return samples[start][1];
    const float fraction = (t - samples[start][0]) / range;
    return samples[start][1] + fraction * (samples[end][1] - samples[start][1]);
}

// MapRenderCoordinator.classifyFades
std::vector<Tile> FadeTracker::classify(const std::vector<Tile>& tiles, const View& view) {
    std::vector<Tile> fading;
    std::set<std::uint64_t> present;
    for (const auto& t : tiles) {
        present.insert(t.geometry);
        auto it = fades_.find(t.geometry);
        if (it == fades_.end() && havePrev_ && !prevGeometries_.count(t.geometry)) {
            const double x0 = t.x0(), x1 = t.x1(), y0 = t.y0(), y1 = t.y1();
            const double nowArea = overlap(x0, y0, x1, y1, view.x - view.halfW, view.y - view.halfH,
                                           view.x + view.halfW, view.y + view.halfH);
            const double before = overlap(x0, y0, x1, y1, px0_, py0_, px1_, py1_);
            if (nowArea > 0 && before >= 0.5 * nowArea) {
                Fade f;
                for (const auto& p : prev_) {
                    const double ix0 = std::max(x0, p.x0()), ix1 = std::min(x1, p.x1());
                    const double iy0 = std::max(y0, p.y0()), iy1 = std::min(y1, p.y1());
                    if (ix1 <= ix0 || iy1 <= iy0 || p.geometry == t.geometry) continue;
                    Tile u = p;
                    u.left = static_cast<float>((ix0 - p.x) / p.span); u.top = static_cast<float>((iy0 - p.y) / p.span);
                    u.right = static_cast<float>((ix1 - p.x) / p.span); u.bottom = static_cast<float>((iy1 - p.y) / p.span);
                    f.under.push_back(u);
                }
                it = fades_.emplace(t.geometry, std::move(f)).first;
            }
        }
        if (it != fades_.end()) fading.push_back(t);
    }
    for (auto it = fades_.begin(); it != fades_.end();) it = present.count(it->first) ? std::next(it) : fades_.erase(it);
    return fading;
}
void FadeTracker::remember(const std::vector<Tile>& visible, const View& view) {
    prev_ = visible; havePrev_ = true; prevGeometries_.clear();
    for (const auto& t : visible) prevGeometries_.insert(t.geometry);
    px0_ = view.x - view.halfW; px1_ = view.x + view.halfW; py0_ = view.y - view.halfH; py1_ = view.y + view.halfH;
}
FadeTracker::Fade* FadeTracker::fade(std::uint64_t geometry) {
    auto it = fades_.find(geometry);
    return it == fades_.end() ? nullptr : &it->second;
}
void FadeTracker::reset() { fades_.clear(); havePrev_ = false; prev_.clear(); prevGeometries_.clear(); }

FadeTracker::Step FadeTracker::drawResult(std::uint64_t geometry, bool success, long long now, long long fadeNs) {
    if (fadeNs <= 0) throw std::invalid_argument("fade duration must be positive");
    auto it = fades_.find(geometry);
    if (it == fades_.end()) return {};
    auto& f = it->second;
    if (!success) { f.start = -1; return {false, true, false, 0, 0}; }
    if (f.start < 0) f.start = now;
    const float progress = std::min(1.0f, static_cast<float>(saturatedDifference(now, f.start)) / static_cast<float>(fadeNs));
    const bool completed = progress >= 1;
    Step result{true, !completed, completed, progress, fadeEase(progress)};
    if (completed) fades_.erase(it);
    return result;
}

void FrameState::reset() {
    hold_.reset(); fades_.reset(); lastDrawn_.clear(); mode_ = -1;
}
Decision FrameState::decide(const Incoming& in, int pressure, long long now, double holdMs, bool sceneFade,
                            bool uniformCover, long long fadeNs, const std::function<bool(const Tile&)>& ready) {
    if (mode_ != in.mode || appleColors_ != in.appleColors ||
        (pressure >= 2 && (hold_.hasHistory() || fades_.hasHistory()))) reset();
    mode_ = in.mode; appleColors_ = in.appleColors;
    return hold_.holdOrSwitch(in, now, holdMs, sceneFade, uniformCover, fadeNs, ready);
}

// MapRenderCoordinator.withKeptBuildings
KeptBuildings::BuildingPassTiles KeptBuildings::forBuildingPass(const std::vector<Tile>& drawn, long long now, double keepMs,
                                       const std::function<bool(const Tile&)>& hasBuildings,
                                       const std::function<bool(const Tile&)>& ready) {
    std::vector<Tile> withB;
    for (const auto& t : drawn) if (t.hasData && hasBuildings(t)) withB.push_back(t);
    if (!(keepMs > 0)) { kept_ = withB; missingSince_.clear(); return {drawn}; }
    std::vector<Tile> out = drawn, next = withB;
    std::set<std::uint64_t> present;
    for (const auto& t : withB) { present.insert(t.geometry); missingSince_.erase(t.geometry); }
    for (const auto& k : kept_) {
        if (present.count(k.geometry)) continue;
        bool covered = false;
        for (const auto& t : withB)
            if (t.x <= k.x + 1e-9 && t.y <= k.y + 1e-9 && t.x + t.span >= k.x + k.span - 1e-9 &&
                t.y + t.span >= k.y + k.span - 1e-9) { covered = true; break; }
        if (covered) { missingSince_.erase(k.geometry); continue; }
        const long long since = missingSince_.emplace(k.geometry, now).first->second;
        if (saturatedDifference(now, since) > millisToNanos(keepMs)) { missingSince_.erase(k.geometry); continue; }
        if (!ready(k)) { missingSince_.erase(k.geometry); continue; }
        out.push_back(k); next.push_back(k); present.insert(k.geometry); ++keptDraws;
    }
    for (auto it = missingSince_.begin(); it != missingSince_.end();)
        it = present.count(it->first) ? std::next(it) : missingSince_.erase(it);
    kept_ = std::move(next);
    return {out};
}

// VulkanMapPlanner offer pacing (offerBuilding / offerPath): time spent inside offers, busy ends the frame.
int UploadSlice::offer(const std::function<long long()>& nowNs, const std::function<int()>& doOffer, Kind kind) {
    if (busy_) return 0;
    if (kind != Kind::Tree && offers_ > 0 && usedNs_ >= budgetNs_) { busy_ = true; ++sliceStops; return 0; }
    const long long t0 = nowNs();
    const int r = doOffer();
    usedNs_ = saturatedAdd(usedNs_, std::max(0LL, saturatedDifference(nowNs(), t0)));
    if (r == 0) { busy_ = true; ++busyAnswers; return 0; }
    if (offers_ < std::numeric_limits<int>::max()) ++offers_;
    return r;
}

// MapRenderCoordinator.depthScale / nearDetail
double depthScale(const Camera& c, const Tile& t) {
    if (c.pitch <= 0) return 1;
    const double kPi = 3.14159265358979323846;
    const double d = (c.height / 2.0) / std::tan(c.fovDeg * kPi / 180.0 / 2);
    const double sb = std::sin(static_cast<double>(c.bearing)), cb = std::cos(static_cast<double>(c.bearing));
    double minUp = std::numeric_limits<double>::max();
    for (int i = 0; i < 4; ++i) {
        const double wx = t.x + ((i == 1 || i == 2) ? t.span : 0), wy = t.y + (i >= 2 ? t.span : 0);
        const double ox = (wx - c.x) * c.unit, oyUp = -(wy - c.y) * c.unit;
        minUp = std::min(minUp, sb * ox + cb * oyUp);
    }
    const double den = d + std::sin(static_cast<double>(c.pitch)) * minUp;
    return den <= d * 1e-3 ? 1e3 : d / den;
}
double effectiveZoom(const Camera& c, const Tile& t) {
    return std::log(16.0 * c.unit / c.density) / std::log(2.0) + std::log(depthScale(c, t)) / std::log(2.0);
}
}  // namespace iosmaps::frame
