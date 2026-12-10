#pragma once
// frame_rules — which tiles to keep and what each frame draws (new engine, Claude 2026-12-10).
// Pure policy helpers ported from TileStore, MapRenderCoordinator and VulkanMapPlanner:
// stand-in/pin selection, hold decisions, fade lifecycle, clipped fallback, building-pass retention,
// offer pacing and camera detail. FrameState owns coordinated presentation resets.
// Labels: APPLE = iOS behaviour (PendingSceneLogic whole-view swap, getFallbackDataForTile 2 levels up,
// World::purge marks); OTHERS = documented practice (Cesium forbidHoles, MapLibre retain/pan tiles, Unity
// asyncUploadTimeSlice); OURS = our own choice (1500/300/3000/4 ms, 8 tiles/48 MB).
// External owners still supply cache/version/target publication, seeded draw/exact pins, residency and
// retain-before-upload, workers/prefetch, actual draws/blends, 3D filters/preload and fatal upload handling.
// No I/O, GPU or threads. Callbacks must preserve prepare's readiness AND resource-marking side effects.
// No rendered-pixel parity claim. Numeric overflow saturates; invalid tile-key domains throw.
// Verification: new/test_frame_rules.cpp.
#include <cstdint>
#include <functional>
#include <set>
#include <unordered_map>
#include <vector>

namespace iosmaps::frame {

struct TileKey {
    int z = 0, x = 0, y = 0;
    bool operator<(const TileKey& o) const { return z != o.z ? z < o.z : x != o.x ? x < o.x : y < o.y; }
    bool operator==(const TileKey& o) const { return z == o.z && x == o.x && y == o.y; }
};
// Purpose: prevent undefined XYZ shifts. Invocation: all key-selection entry points.
// Contract: z in [0,31], nonnegative coordinates; up in [0,z]. Invalid input throws
// std::invalid_argument before callbacks/pin mutation. Verification: invalid-domain tests.
TileKey ancestor(TileKey k, int up);

// Purpose: Java narrowing and bounded integer arithmetic. Invocation: policy durations/accounting.
// Contract: NaN -> 0; out-of-range -> signed 64-bit limits; no overflowing intermediate integers.
// Verification: limit/NaN/infinity and clock-crossing regression cases.
long long javaLong(double value);
long long millisToNanos(double ms);
long long saturatedAdd(long long a, long long b);
long long saturatedDifference(long long a, long long b);

// --- s2: which coarser level stands in (APPLE/OTHERS "all one level or all another") ---
// up: 0 every wanted key resident; 1..5 the whole view from that one coarser level; -1 no complete level (per-tile
// fallback); -2 rule switched off. keys: that level's ancestor keys in first-seen order (empty unless up is 1..5).
struct StandIn { int up = -1; std::vector<TileKey> keys; };
StandIn uniformStandIn(const std::vector<TileKey>& requested, const std::function<bool(TileKey)>& resident,
                       bool enabled = true);

// --- s2: pins (tiles kept out of eviction) ---
// Adds to `pins`: (a) unless memoryPressure >= 2, up to MAX_ANCESTOR_PINS nearest resident ancestors (1..5 up,
// nearest level first, requested order within a level) within ANCESTOR_PIN_BYTES, skipping keys already pinned;
// (b) always, every requested key's resident ancestor `standInUp` levels out (0 = off). byteSize(k) is the resident
// tile's size, or negative when not resident (sizes below 1 count as 1). Pass the prior returned diagnostics
// on subsequent frames: pressure >=2 preserves ancestor fields (Java skips that owner), stand-in fields reset.
// Byte totals saturate; the ancestor cap is checked before addition. Negative standInUp disables; >31 throws.
struct PinResult { int ancestorPins = 0; long long ancestorBytes = 0; int standInPins = 0; long long standInBytes = 0; };
constexpr int MAX_ANCESTOR_PINS = 8;                       // OURS
constexpr long long ANCESTOR_PIN_BYTES = 48LL << 20;       // OURS
constexpr int STANDIN_PIN_UP = 2;                          // APPLE getFallbackDataForTile: 2 levels up
PinResult addPins(const std::vector<TileKey>& requested, const std::function<long long(TileKey)>& byteSize,
                  int memoryPressure, int standInUp, std::set<TileKey>& pins, PinResult previous = {});

// --- s3: one drawn tile = source geometry + its clip, world units ---
struct Tile {
    std::uint64_t geometry = 0;   // object identity token: unique per decoded object, stable for its lifetime
    std::uint64_t gpuId = 0;      // GPU identity: metadata/3D copies share this, but receive new geometry tokens
    double x = 0, y = 0, span = 0;                    // tile origin and side length
    float left = 0, top = 0, right = 1, bottom = 1;   // clip inside the tile, 0..1
    bool hasData = true;          // false = data not decoded yet (Java geometry == null)
    double x0() const { return x + left * span; }
    double y0() const { return y + top * span; }
    double x1() const { return x + right * span; }
    double y1() const { return y + bottom * span; }
};
bool sameTiles(const std::vector<Tile>& a, const std::vector<Tile>& b);   // gpuId + exact placement/clip, in order
// True when t's clip lies inside the union of the clips of `view` (exact rectangle subtraction, eps = span*1e-9).
bool coveredBy(const Tile& t, const std::vector<Tile>& view);
bool covers(const std::vector<Tile>& view, const std::vector<Tile>& waiting);   // false when view is empty
double overlap(double ax0, double ay0, double ax1, double ay1, double bx0, double by0, double bx1, double by1);
// Purpose: lastDrawn candidates when a tile fails rendering. Invocation: renderer failure branch.
// Contract: pure selection using an immutable uploaded predicate, object exclusion, predecessor order and
// float clips; caller renders each candidate and remembers only successful draws. Verification: fallback tests.
std::vector<Tile> clippedFallback(const Tile& tile, const std::vector<Tile>& lastDrawn,
                                  const std::function<bool(const Tile&)>& uploaded);

// --- s3: whole-view hold (APPLE PendingSceneLogic / OTHERS Cesium forbidHoles); times in ns, monotonic ---
constexpr double SCENE_HOLD_MS = 1500;          // OURS (TESTAPP_SCENE_HOLD_MS; <= 0 or non-finite = no hold)
constexpr long long FADE_NS = 300'000'000;      // OURS (TESTAPP_TILE_FADE_MS 300)
struct Incoming {
    int mode = 0; bool appleColors = false;
    bool flyover = false;                  // Flyover mode never holds
    bool hasDemand = true;                 // false: nothing to wait for, draw as is
    std::uint64_t target = 0;              // identity of the wanted view; a new value restarts the hold clock
    int uniformUp = -1;                    // StandIn.up for this plan
    std::vector<Tile> required;            // the exact wanted tiles (hasData false = still loading)
    std::vector<Tile> tiles;               // what the plan would draw now (exact + stand-ins)
};
struct Decision {
    std::vector<Tile> draw;                // tiles to draw this frame
    bool held = false;                     // the old view (or part of it) is drawn instead of `tiles`
    bool fading = false;                   // transitionFrom is cross-fading out on top
    std::vector<Tile> transitionFrom;
    long long transitionStart = 0;
};
class SceneHold {
public:
    // ready(t): t can draw this frame (data + GPU); like Java prepare() it may also mark t used.
    Decision holdOrSwitch(const Incoming& in, long long nowNs, double holdMs, bool sceneFade, bool uniformCover,
                          long long fadeNs, const std::function<bool(const Tile&)>& ready);
    void reset();
    bool hasHistory() const { return haveComplete_ || haveFrom_; }
    // Purpose: expose Java's wait diagnostics. Invocation: holdOrSwitch resets per-frame deferrals;
    // prepare callbacks call noteDeferred for each actual upload deferral, including far-3D fallback.
    // Contract: cumulative waits count required tiles only; missing data never calls ready.
    // Verification: mixed CPU/GPU waits, callback trace and per-frame reset tests.
    void noteDeferred() { deferredThisFrame = saturatedAdd(deferredThisFrame, 1); }
    long long deferredThisFrame = 0, waitingDataTiles = 0, waitingGpuTiles = 0, waitingTiles = 0;
    long long deferredFrames = 0, holdFrames = 0, switches = 0, timeouts = 0, noCover = 0, mixedHolds = 0,
              sceneFades = 0, coverFades = 0, targets = 0;
private:
    std::vector<Tile> heldTiles(const std::vector<Tile>& incomingTiles) const;
    Decision out(const std::vector<Tile>& draw, bool held) const;
    bool haveComplete_ = false; std::vector<Tile> complete_;
    bool haveFrom_ = false; std::vector<Tile> from_;
    bool haveTarget_ = false; std::uint64_t target_ = 0;
    long long holdSince_ = 0, transitionStart_ = 0;
    int mode_ = -1; bool appleColors_ = false, released_ = false, completeSeen_ = false;
};

// --- s3: per-tile fade-in (OURS 300 ms, ease cubic-bezier(0,0,0.25,1)) ---
// Exact cubic bezier from (0,0) to (1,1) with control points (x1,y1),(x2,y2), at x in [0,1]
// Kept separate from Android's sampled float interpolation below.
double cubicBezier(double x1, double y1, double x2, double y2, double x);
// Purpose: Android FADE_EASE parity. Invocation: fade blend calculation.
// Contract: AOSP Path.approximate(0.002f) cubic subdivision, then PathInterpolator float
// binary search/linear interpolation. Verification: independent Python float oracle.
float fadeEase(float t);
struct View { double x = 0, y = 0, halfW = 0, halfH = 0; };   // centre + half size in world units
class FadeTracker {
public:
    struct Fade { long long start = -1; std::vector<Tile> under; };
    // Tiles that fade this frame. A tile new since last frame fades over the old tiles under it when at least half
    // its on-screen area was already on screen last frame. Fades of tiles no longer present are dropped.
    std::vector<Tile> classify(const std::vector<Tile>& tiles, const View& view);
    void remember(const std::vector<Tile>& visible, const View& view);   // after drawing: what was actually drawn
    Fade* fade(std::uint64_t geometry);
    struct Step { bool blend = false, animate = false, completed = false; float progress = 0, alpha = 0; };
    // Purpose: complete VulkanMapPlanner's per-tile lifecycle. Invocation: after attempting a fading draw.
    // Contract: success starts at now, failure resets -1; float min(1, elapsed/float(fadeNs));
    // completion erases just this object. fadeNs must be positive. Step remains valid after erasure;
    // Fade pointers must not be retained across classify/reset/drawResult. Verification: lifecycle tests.
    Step drawResult(std::uint64_t geometry, bool success, long long nowNs, long long fadeNs);
    void reset();
    bool hasHistory() const { return havePrev_ || !fades_.empty(); }
private:
    std::unordered_map<std::uint64_t, Fade> fades_;
    bool havePrev_ = false; std::vector<Tile> prev_; std::set<std::uint64_t> prevGeometries_;
    double px0_ = 0, py0_ = 0, px1_ = 0, py1_ = 0;
};

// Purpose: one owner for Java resetSceneHold, including lastDrawn and fade predecessors.
// Invocation: decide once per frame before classification/fallback; renderer records successful flat draws.
// Contract: mode/palette change and pressure >=2 reset hold/fade/lastDrawn together. Buildings deliberately
// remain separately owned, matching Java. Verification: mode, palette and pressure reset regressions.
class FrameState {
public:
    Decision decide(const Incoming& in, int pressure, long long nowNs, double holdMs, bool sceneFade,
                    bool uniformCover, long long fadeNs, const std::function<bool(const Tile&)>& ready);
    void reset();
    FadeTracker& fades() { return fades_; }
    const SceneHold& hold() const { return hold_; }
    void noteDeferred() { hold_.noteDeferred(); }
    void rememberDrawn(const std::vector<Tile>& drawn) { lastDrawn_ = drawn; }
    const std::vector<Tile>& lastDrawn() const { return lastDrawn_; }
private:
    SceneHold hold_; FadeTracker fades_; std::vector<Tile> lastDrawn_;
    int mode_ = -1; bool appleColors_ = false;
};

// --- s3: kept buildings (OURS 3000 ms; OTHERS 3DTilesRenderer markUsed / Cesium keep-until-replaced) ---
constexpr double BUILDING_KEEP_MS = 3000;
class KeptBuildings {
public:
    struct BuildingPassTiles { std::vector<Tile> tiles; };   // never feed these placements to ground/road passes
    // drawn: this frame's tiles. hasBuildings(t): the tile carries buildings (terrain mesh in terrain mode).
    // ready(t): still on the GPU and drawable (also marks it used). Returns drawn + kept for buildings/trees ONLY.
    // Purpose/Invocation: Java withKeptBuildings before buildingPass; object-based lifetime, saturated timeout.
    // Contract: flat drawn list is unchanged. Verification: retention, copy identity and reappearance tests.
    BuildingPassTiles forBuildingPass(const std::vector<Tile>& drawn, long long nowNs, double keepMs,
                            const std::function<bool(const Tile&)>& hasBuildings,
                            const std::function<bool(const Tile&)>& ready);
    void reset() { kept_.clear(); missingSince_.clear(); }
    long long keptDraws = 0;
private:
    std::vector<Tile> kept_;
    std::unordered_map<std::uint64_t, long long> missingSince_;
};

// --- s3: upload pacing (OURS 4 ms; OTHERS Unity asyncUploadTimeSlice) ---
// A per-frame budget of time spent INSIDE offer calls. Before each offer: stop if busy, or if at least one offer was
// made and the time used >= budget. offer returns 1 accepted, 0 busy (ends the frame), -1 rejected (counts as made).
class UploadSlice {
public:
    explicit UploadSlice(double budgetMs) : budgetNs_(millisToNanos(budgetMs)) {}
    // Returns the offer's answer, or 0 without offering when the slice is over.
    enum class Kind { PathOrBuilding, Tree };
    // Purpose: preserve tree's exception without losing shared pacing counters. Invocation: every real offer.
    // Contract: trees check busy only; path/building also check budget. All charge nonnegative elapsed time,
    // saturating sums (regressed clocks charge zero); nonbusy answers count. Verification: shared-sequence tests.
    int offer(const std::function<long long()>& nowNs, const std::function<int()>& doOffer,
              Kind kind = Kind::PathOrBuilding);
    bool over() const { return busy_; }
    int offers() const { return offers_; }
    long long usedNs() const { return usedNs_; }
    long long remainingNs() const { return budgetNs_ > usedNs_ ? saturatedDifference(budgetNs_, usedNs_) : 0; }
    long long sliceStops = 0, busyAnswers = 0;
private:
    long long budgetNs_, usedNs_ = 0; int offers_ = 0; bool busy_ = false;
};
constexpr double UPLOAD_BUDGET_MS = 4;

// --- s3: distance detail at pitch (OTHERS MapLibre TileLodMode::Distance) ---
// x/y centre, unit = pixels per world unit, bearing/pitch radians, height px, fovDeg vertical FOV, density px/pt.
// Purpose/Invocation: MapScene camera quantization for detail helpers. Contract: pitch/bearing/density
// are Java floats, height is integer pixels; x/y/unit remain doubles. Verification: float oracle and zoom boundary.
struct Camera { double x = 0, y = 0, unit = 1; float bearing = 0, pitch = 0; int height = 0; double fovDeg = 0; float density = 1; };
double depthScale(const Camera& c, const Tile& t);           // 1 straight down; < 1 toward the horizon
double effectiveZoom(const Camera& c, const Tile& t);        // log2(16*unit/density) + log2(depthScale)
constexpr double DETAIL_MIN_DRAW_Z = 15;                     // OURS
inline bool nearDetail(const Camera& c, const Tile& t, double minZ = DETAIL_MIN_DRAW_Z) {
    return effectiveZoom(c, t) >= minZ;
}
}  // namespace iosmaps::frame
