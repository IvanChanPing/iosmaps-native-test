// core.cpp — see core.hpp.
#include "core.hpp"
#include "text_engine.hpp"
#include "apple_tiles.hpp"
#include "camera.hpp"
#include "coverage_plan.hpp"
#include "diag.hpp"
#include "job_queue.hpp"
#include "mesh.hpp"
#include "net.hpp"
#include "scene.hpp"
#include "style.hpp"
#include "vk_renderer.hpp"
#include "vmp4.hpp"
#include <android/configuration.h>
#include <android/thermal.h>
#include <dirent.h>
#include <fcntl.h>
#include <openssl/sha.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <iterator>
#include <deque>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <map>
#include <vector>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>

namespace iosmaps::core {
namespace {
// The geod manifest request the old app used (NativeTileClient.MANIFEST, iOS 27.2.1 24B156 identity).
const char* MANIFEST_URL = "https://gspe35-ssl.ls.apple.com/geo_manifest/dynamic/config?application=geod&application_version=1"
                           "&country_code=US&hardware=iPhone17,1&os=ios&os_build=24B156&os_version=27.2.1";
// Start view: centre of tile 14/4823/6158 (Hudson River + west Manhattan, W 50s-60s) at camera zoom 15.0, so the data tiles
// are z14 shown at 512 points each (SLICE 3 FACTS). The CI checks name this tile.
constexpr int START_Z = 14, START_X = 4823, START_Y = 6158;
constexpr double START_ZOOM = 15.0;
// OURS (labelled, no iOS source for these counts): 3 fetch threads; raw-byte store bound 512 tiles (charter rule 1 keeps raw
// bytes, ~10-50 KB each). GPU keep count IS iOS-sourced: World::purge keep ~ (9 + w/512) * (9 + h/512), per layer.
constexpr int kFetchThreads = 3;
constexpr std::size_t kRawStoreLimit = 512;
// Build-once counts are OURS: two local workers, one for geometry/cache/restyling and one for optional text;
// drawable geometry never waits behind font work or network downloads. 256 MB built-tile disk cache (least recently used removed);
// at most ~6 ms of GPU uploads per frame (the rest waits for the next frame); per-layer GPU byte budgets. iOS has per-layer
// byte budgets too (md::World::purge: 10/30/40/60/90 MB by layer type, REA 2026-12-08); which iOS layer type matches our
// two layers was not read, so the values here are ours.
constexpr int kLocalThreads = 2;
constexpr std::uint64_t kDiskBudget = 256ull << 20;
constexpr double kUploadBudgetMs = 6.0;
constexpr std::size_t kGpuBudget[kMeshLayers] = {60u << 20, 40u << 20, 60u << 20, 40u << 20, 8u << 20}; // base,roads,detail,buildings,points; shared artwork lives in text budget

using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

std::mutex mutex;
std::condition_variable changed, released, statusChanged;
std::condition_variable surfaceRedrawn;
std::uint64_t surfaceGeneration = 0, redrawRequested = 0, redrawCompleted = 0; // guarded by mutex
// Purpose: central redraw completion gate for frame/retirement/error paths; caller holds mutex.
// Contract: monotonic tickets, explicit reason, no timeout. Verification: uploaded receipts and Actions pixels.
void completeSurfaceRedrawLocked(std::uint64_t ticket, const char* reason) {
    if (ticket <= redrawCompleted) return;
    redrawCompleted = ticket;
    diag::log("surface redraw complete ticket=%llu generation=%llu reason=%s", static_cast<unsigned long long>(ticket),
              static_cast<unsigned long long>(surfaceGeneration), reason);
    surfaceRedrawn.notify_all();
}
bool started = false;
bool renderRunning = false;   // the render thread exists (guarded by mutex)
// Status (guarded by mutex).
std::string stage = "starting", loadLine, tileLine, decodeLine, gpuLine, frameLine, errorLine;
std::string publishedStatus = "iOS Maps Core — starting";
// Render-thread inputs (guarded by mutex).
ANativeWindow* pendingWindow = nullptr;
ANativeWindow* currentWindow = nullptr;
bool resized = false, goneRequested = false, goneDone = false;
bool dirty = false;   // camera moved or new tile geometry arrived: the render thread draws a frame
std::atomic<bool> markingsVisible{true}; // UI changes visibility only; immutable source data remains resident
float density = 1.f;  // screen pixels per point (AConfiguration dpi / 160), set in start()
Camera camera((START_X + 0.5) / (1 << START_Z), (START_Y + 0.5) / (1 << START_Z), START_ZOOM);   // own mutex

// Tile store (guarded by mutex). Build-once change 2026-12-10 (user: "build the tile once and store it somewhere in a way that
// it never has to be built again"): a tile is downloaded once, built once into a compact mesh (mesh.hpp) and written to the
// disk cache; every later need (revisit, zoom back, new surface, GPU eviction) loads the built file - no download, no decode,
// no build. A new style zoom only restyles (a small batch list), never rebuilds or re-uploads geometry. Raw bytes are kept
// only between download and build (or when the disk write failed). Each tile has at most ONE geometry/style job at a time,
// through result consumption; optional text has an independent metadata-owner claim, never a second geometry build.
using Raw = std::shared_ptr<const std::vector<std::uint8_t>>;
using TileId = VkRenderer::TileId;
std::shared_ptr<const apple::Manifest> service;          // current manifest (tilesets + auth); replaced on refresh
std::shared_ptr<const style::Sheet> sheet;               // parsed stylesheet
std::uint64_t serviceRevision = 1;   // content identity, not credentials or camera zoom
bool manifestRefreshWanted = false;                      // a tile was refused kTileRefusalsBeforeNewManifest times in a row
enum class Work : std::uint8_t { None, Load, Fetch, Build, Restyle, Text };
const char* workName(Work w) {
    switch (w) { case Work::Load: return "disk"; case Work::Fetch: return "fetch"; case Work::Build: return "net";
                 case Work::Restyle: return "restyle"; case Work::Text: return "text"; default: return "none"; }
}
struct Entry {
    Work work = Work::None;          // geometry/style job: queued, running, or result waiting for the render thread
    bool failed = false;             // failed for this manifest (cleared when a new manifest arrives)
    bool diskMiss = false;           // no usable built file: the next need downloads it
    Raw raw;                         // downloaded, not built yet (or the disk write failed)
    std::uint64_t lastWanted = 0;    // render frame number that last needed it
    std::size_t rank = 0;            // position in that frame's centre-first list (job priority)
    bool waiting = false;            // wanted while not on screen, since wantedSince (time-to-shown log)
    Clock::time_point wantedSince{};
    std::uint32_t builds = 0;        // geometry builds of this tile in this process (should never exceed 1)
};
std::map<TileId, Entry> store;
// Purpose: capture immutable visited font variants on the render thread, never read a mutable text slot on a worker.
// Invocation: text admission below; Contract: one owner claim serializes extensions; other jobs leave text empty.
// Verification: syntax/caller audit and existing upload-before-text trace gate.
struct Job { TileId id; Work work; int zoom; std::shared_ptr<const MeshStyle> style; std::shared_ptr<const LabelData> text{}; };
std::vector<Job> netJobs, localJobs;   // downloads / disk loads + builds + restyles
// Purpose: isolate optional lettering from required geometry using the existing two local workers.
// Invocation: render-thread admission for resident sources; one local worker owns each role.
// Contract: one text claim per live metadata owner, independent of Entry.work; immutable results
// return through the same mutex/dirty wake pattern. Stale jobs release no geometry/cache state.
// Verification: real upload-before-text traces, queue staleness review and Android lifecycle tour.
std::vector<Job> textJobs;
std::set<const MeshStyle*> textPending;
struct TextResult { TileId id; std::shared_ptr<const MeshStyle> owner; std::shared_ptr<const LabelData> data; std::string error; };
std::vector<TextResult> readyText;
struct Built {
    TileId id; Work work;
    std::shared_ptr<TileMesh> mesh;            // null for a restyle
    std::shared_ptr<const MeshStyle> style;
    int zoom; std::vector<DrawBatch> batches;
    bool diskSaved;                            // build only: the built file is on disk, raw bytes can go
};
std::vector<Built> built;          // results waiting for the render thread
std::string cacheDir;              // <app cache>/tiles; empty = disk cache off. Set in start() before any worker exists.
// Per-second pipeline counters (guarded by mutex; the render thread logs and resets them).
struct Counters {
    unsigned long long fetchStarted = 0, fetched = 0, fetchBytes = 0, fetchFailed = 0;
    unsigned long long diskHits = 0, diskMisses = 0, diskBad = 0, diskWrites = 0, diskWriteBytes = 0, diskWriteFails = 0;
    unsigned long long builds = 0, duplicateBuilds = 0, loads = 0, restyles = 0, staleDropped = 0;
    double fetchMsMax = 0, buildMsMax = 0, loadMsMax = 0, restyleMsMax = 0;
} counters;
unsigned long long diskWritesTotal = 0;   // guarded by mutex; trims the disk cache every 64 writes
std::atomic<bool> touching{false};        // a finger is on the map (frame-gap measurement)
std::uint64_t renderFrame = 0;     // render-thread frame counter (store bookkeeping)
Clock::time_point startClock = Clock::now();   // set again in start(); "tile frame ms since start" (charter rule 5)
// OURS (no iOS source for the count): after this many refusals in a row (401/403/429/5xx) the tile request stops reusing
// the same token and the load fetches a fresh manifest, so a revoked token or version cannot keep the map retrying forever.
constexpr int kTileRefusalsBeforeNewManifest = 4;
std::uint64_t networkEpoch = 0;   // bumped by networkChanged(); wakes getWithRetry's back-off (guarded by mutex)
bool resumed = false;             // MainActivity between onResume and onPause; requests only start while true (guarded by mutex)
int trimRequest = 0;              // highest Android onTrimMemory level not yet handled by the render thread (guarded by mutex)
std::uint64_t traceSeq = 0;       // orders lifecycle changes and request admissions in the log (guarded by mutex)

// Purpose: publish the small status overlay only when its source changes, without a UI timer or JNI callback.
// Invocation: stage/error/source events and bounded render summaries; caller holds mutex.
// Contract: one latest snapshot, no queue; the process-owned Kotlin waiter sleeps on statusChanged and reads only while
// resumed. Tile/CPU detail is coalesced by the render summary, never formatted or sent to Compose every frame.
// Verification: Actions startup/recovery/tour exercise foreground, pause and retained-state delivery.
void publishStatusLocked() {
    std::string s = "iOS Maps Core — " + stage;
    for (const auto* line : {&loadLine, &tileLine, &decodeLine, &gpuLine, &frameLine, &errorLine})
        if (!line->empty()) s += "\n" + *line;
    if (s == publishedStatus) return;
    publishedStatus = std::move(s);
    statusChanged.notify_one();
}
void setStage(const std::string& s) { std::lock_guard<std::mutex> l(mutex); stage = s; publishStatusLocked(); }
void fail(const std::string& what) {
    diag::log("ERROR %s", what.c_str());
    std::lock_guard<std::mutex> l(mutex);
    errorLine = what; stage = "failed";
    completeSurfaceRedrawLocked(redrawRequested, "error");
    publishStatusLocked();
}

// Keeps retrying transient failures until they succeed, so a network blip at start-up never leaves the map empty
// (CI run 48576626394: started before the emulator had DNS, gave up after 3 tries). Transient = a retryable transport
// failure (net::Response::retryable: DNS, connect, timeout, send/receive), 403 / 429 (CDN refusals seen from Apple's Fastly
// edge) and 5xx. Anything else (certificate, URL, other HTTP status) goes back to the caller and fails visibly.
// Back-off 1, 2, 4, 8, then 15 s; a default-network change reported by MainActivity (networkChanged, deduplicated there)
// ends the wait at once. Foreground only: a request is ADMITTED only while the activity is resumed (setResumed from
// MainActivity.onResume/onPause). Surface existence is not used for this: screen-off can pause the activity while its
// surface stays alive.
// Ends when the request succeeds or fails permanently; the process owns the thread. Every attempt is logged (start and
// result; at most one per 15 s after the first few, so the bounded log upload copes).
//
// admit — the single admission gate for every request of the load thread (first attempts included): waits until the
// activity is resumed and takes a sequence number under the same lock setResumed uses, so "lifecycle ... seq=N" and
// "attempt=N start seq=M" lines order exactly as the state changed, whatever order the log lines are written in.
// What is ordered is the admission, not the transfer: a pause that arrives just after a request was admitted does not stop
// it (the lock cannot be held across the download), so its transfer may begin a moment after the pause. Astra review F3.
// Logs "held (paused)" when a request had to wait. The CI recovery check relies on these lines.
std::uint64_t admit(const char* what, int attempt) {
    std::unique_lock<std::mutex> l(mutex);
    if (!resumed) {
        const std::uint64_t held = ++traceSeq;
        l.unlock();
        diag::log("%s attempt=%d held (paused) seq=%llu", what, attempt, static_cast<unsigned long long>(held));
        l.lock();
        changed.wait(l, [] { return resumed; });
    }
    return ++traceSeq;
}

// maxRefusals > 0: return the refused response after that many refusals in a row (the caller can renew credentials).
net::Response getWithRetry(const std::string& url, const net::Headers& headers, const char* what, int maxRefusals = 0,
                           const std::function<bool()>& cancel = {}) {
    net::Response r;
    int refusals = 0;
    for (int attempt = 1;; ++attempt) {
        if (cancel && cancel()) { r.cancelled = true; return r; }
        std::uint64_t epoch;
        { std::lock_guard<std::mutex> l(mutex); epoch = networkEpoch; }
        const std::uint64_t seq = admit(what, attempt);
        if (cancel && cancel()) { r.cancelled = true; return r; }
        diag::log("%s attempt=%d start seq=%llu", what, attempt, static_cast<unsigned long long>(seq));
        r = net::get(url, headers, cancel);
        diag::log("%s attempt=%d status=%ld bytes=%zu ms=%.0f %s", what, attempt, r.status, r.body.size(), r.seconds * 1000,
                  r.error.c_str());
        if (r.status == 200 || r.cancelled) return r;
        const bool refused = r.status == 401 || r.status == 403 || r.status == 429 || r.status >= 500;
        if (refused && maxRefusals > 0 && ++refusals >= maxRefusals) return r;
        if (!refused) refusals = 0;
        const bool transient = (r.status == 0 && r.retryable) || refused;
        if (!transient) return r;
        const int waitS = std::min(15, 1 << std::min(attempt - 1, 4));
        std::unique_lock<std::mutex> l(mutex);
        stage = std::string(what) + ": retry " + std::to_string(attempt) + " (" + r.error.substr(0, 60) + ")";
        publishStatusLocked();
        if (!cancel) changed.wait_for(l, std::chrono::seconds(waitS), [&] { return networkEpoch != epoch; });
        else {
            // Purpose: release obsolete retries while retaining the existing backoff for useful requests.
            // Contract: cancel reads the store under mutex, so invoke it only while unlocked; wait on events in bounded
            // 100 ms intervals until the original retry deadline. Cancellation is demand withdrawal, never tile failure.
            const auto deadline = Clock::now() + std::chrono::seconds(waitS);
            while (networkEpoch == epoch && Clock::now() < deadline) {
                l.unlock();
                const bool obsolete = cancel();
                l.lock();
                if (obsolete) { r.cancelled = true; return r; }
                changed.wait_until(l, std::min(deadline, Clock::now() + std::chrono::milliseconds(100)));
            }
        }
    }   // the next admit() holds the request while the activity is paused (foreground only)
}

bool refusedStatus(long status) { return status == 401 || status == 403 || status == 429 || status >= 500; }

const char* layerName(std::uint8_t layer) { return kMeshLayerNames[layer]; }
// Purpose: give every content layer the same request/cache/fallback ownership, without aliasing detail to roads.
// Invocation: workers, meshPath and render demand. Contract: layer IDs are the fixed MeshStyle kinds; optional detail
// has empty coverage when absent. Verification: Actions requests, per-layer disk reuse and detail tour counters.
const apple::Tileset& tilesetFor(const apple::Manifest& svc, std::uint8_t layer) {
    return layer == 0 ? svc.base : layer == 1 ? svc.roads : layer == 2 ? svc.detail : layer == 3 ? svc.buildings : svc.pois;
}
std::string tileName(const TileId& id) {
    char t[64];
    std::snprintf(t, sizeof t, "%d/%u/%u %s", id.key.z, id.key.x, id.key.y, layerName(id.layer));
    return t;
}

// Purpose: isolate jobs/GPU entries when Apple changes content, without invalidating for a token renewal.
// Invocation: manifest publication under mutex. Contract: include all nonsecret request variants and the sheet digest;
// geometry matches style indices, so a sheet change creates a new generation too. Verification: identity field review;
// the assigned branch's CI compiles this publication owner alongside the decoder/mesh regression checks.
bool sameContent(const apple::Manifest& a, const apple::Manifest& b) {
    const auto same = [](const apple::Tileset& x, const apple::Tileset& y) {
        return x.style == y.style && x.version == y.version && x.endpoint == y.endpoint && x.query == y.query;
    };
    return same(a.base, b.base) && same(a.roads, b.roads) && same(a.detail, b.detail) && same(a.buildings,b.buildings) && same(a.pois,b.pois) && a.stylesheetSha1 == b.stylesheetSha1;
}

// Fetches the manifest (and the stylesheet when its digest changed) and publishes them; load thread only.
// Returns false after fail() when the service cannot be used.
bool refreshService(std::array<std::uint8_t, SHA_DIGEST_LENGTH>& sheetDigest) {
    setStage("manifest");
    const auto m = getWithRetry(MANIFEST_URL, {}, "manifest");
    if (m.status != 200) { fail("manifest HTTP " + std::to_string(m.status) + " " + m.error); return false; }
    auto manifest = std::make_shared<apple::Manifest>(apple::readManifest(m.body.data(), m.body.size()));
    diag::log("manifest parsed style=%d version=%s zooms=%d coverage=%zu tokenBytes=%zu roads version=%s coverage=%zu stylesheet=%s",
              manifest->base.style, manifest->base.version.c_str(), __builtin_popcount(manifest->base.zooms),
              manifest->base.coverage.size(), manifest->tokenBytes, manifest->roads.version.c_str(), manifest->roads.coverage.size(),
              manifest->stylesheetName.c_str());
    diag::log("manifest detail style=%d version=%s coverage=%zu", manifest->detail.style,
              manifest->detail.version.c_str(), manifest->detail.coverage.size());
    {
        std::lock_guard<std::mutex> l(mutex);
        loadLine = "manifest " + std::to_string(m.body.size()) + " B in " + std::to_string(static_cast<int>(m.seconds * 1000)) + " ms";
    }
    // Purpose: keep the stylesheet paired with the current manifest, including credential-refresh rounds.
    // Contract: reuse only an identical manifest digest; unsigned GET and verify decoded body before replacement.
    std::shared_ptr<const style::Sheet> current;
    { std::lock_guard<std::mutex> l(mutex); current = sheet; }
    if (!current || sheetDigest != manifest->stylesheetSha1) {
        setStage("stylesheet");
        const auto st = getWithRetry(manifest->stylesheetUrl, {}, "stylesheet");
        if (st.status != 200) { fail("stylesheet HTTP " + std::to_string(st.status) + " " + st.error); return false; }
        std::uint8_t digest[SHA_DIGEST_LENGTH];
        SHA1(st.body.data(), st.body.size(), digest);
        if (std::memcmp(digest, manifest->stylesheetSha1.data(), sizeof digest) != 0) {
            fail("stylesheet " + manifest->stylesheetName + " does not match the manifest SHA-1");
            return false;
        }
        const auto p0 = Clock::now();
        std::shared_ptr<const style::Sheet> parsed = style::Sheet::parse(st.body.data(), st.body.size());
        sheetDigest = manifest->stylesheetSha1;
        diag::log("stylesheet %s bytes=%zu sha1=ok styles=%zu nodes=%zu chains=%zu parse ms=%.1f (%s)",
                  manifest->stylesheetName.c_str(), st.body.size(), parsed->styleCount(), parsed->nodeCount(),
                  parsed->chainCount(), msSince(p0), parsed->checkSummary().c_str());
        current = std::move(parsed);
    }
    {
        std::lock_guard<std::mutex> l(mutex);
        if (service && !sameContent(*service, *manifest)) ++serviceRevision;
        sheet = std::move(current);   // sheet and manifest are one publication; workers cannot capture a mismatched pair
        service = std::move(manifest);
        manifestRefreshWanted = false;
        // Tiles refused under the old token get another try with the new one; a new manifest version means new file names.
        for (auto& [id, e] : store) { e.failed = false; e.diskMiss = false; }
        stage = "drawing";
        dirty = true;
        publishStatusLocked();
    }
    changed.notify_all();
    return true;
}

// ---- disk cache of built tiles -------------------------------------------------------------------------------------
std::uint64_t fnv1a(const std::string& s) {
    std::uint64_t h = 1469598103934665603ull;
    for (const unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h;
}
// Built-tile file of this tile for the current manifest version + stylesheet (a new version or sheet = new name; old files
// age out by the LRU trim). Empty when the disk cache is off.
std::string meshPath(const TileId& id, const apple::Manifest& svc) {
    if (cacheDir.empty()) return {};
    const apple::Tileset& set = tilesetFor(svc, id.layer);
    std::string key = set.endpoint + ":" + set.query + ":" + set.version + ":" + std::to_string(set.style) + ":";
    for (const auto b : svc.stylesheetSha1) { char t[3]; std::snprintf(t, sizeof t, "%02x", b); key += t; }
    key += ":IMC2";
    // Base-lines-v1 distinguishes the earlier area-only producer; labels-v2-chains retains stitched source names.
    // Detail keeps its existing cache identity; obsolete producers age out by the existing cache policy.
    if (id.layer == 0) key += ":base-lines-v1";
    // Source labels are required metadata, so old geometry-only artifacts cannot satisfy these producers.
    // Invocation: both base/road disk identities; detail caches and immutable GPU geometry format stay unchanged.
    if (id.layer < 2) key += ":labels-v3-shields";
    if (id.layer == 2) key += ":flat-detail-v1";
    // v4 (2026-12-14): zero-height real buildings are kept (buildingSliver), so cached v3 tiles that dropped them rebuild.
    if (id.layer == 3) key += ":buildings-v4-solid";
    if (id.layer == 4) key += ":poi-points-v1";
    char name[128];
    std::snprintf(name, sizeof name, "/%s-%d-%u-%u-%016llx.imc", layerName(id.layer), id.key.z, id.key.x, id.key.y,
                  static_cast<unsigned long long>(fnv1a(key)));
    return cacheDir + name;
}
// Keeps the built-tile files under kDiskBudget: deletes the least recently used (mtime; every read touches its file) down
// to 90 % of the budget, and left-over .tmp files older than a minute. Local worker / load thread only.
void trimDisk() {
    if (cacheDir.empty()) return;
    DIR* dir = opendir(cacheDir.c_str());
    if (!dir) { diag::log("disk cache: cannot open %s: %s", cacheDir.c_str(), std::strerror(errno)); return; }
    struct File { std::string path; std::time_t mtime; std::uint64_t size; };
    std::vector<File> files;
    std::uint64_t total = 0;
    const std::time_t now = std::time(nullptr);
    while (const dirent* e = readdir(dir)) {
        const std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        const std::string p = cacheDir + "/" + n;
        struct stat st;
        if (stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (n.size() > 4 && n.compare(n.size() - 4, 4, ".tmp") == 0) {
            if (st.st_mtime < now - 60) std::remove(p.c_str());
            continue;
        }
        files.push_back({p, st.st_mtime, static_cast<std::uint64_t>(st.st_size)});
        total += static_cast<std::uint64_t>(st.st_size);
    }
    closedir(dir);
    std::size_t removed = 0;
    std::uint64_t freed = 0;
    if (total > kDiskBudget) {
        std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.mtime < b.mtime; });
        for (const auto& f : files) {
            if (total <= kDiskBudget / 10 * 9) break;
            if (std::remove(f.path.c_str()) == 0) { total -= f.size; freed += f.size; ++removed; }
        }
    }
    diag::log("disk cache files=%zu MB=%.1f removed=%zu freed MB=%.1f budget MB=%llu", files.size() - removed,
              total / 1048576.0, removed, freed / 1048576.0, static_cast<unsigned long long>(kDiskBudget >> 20));
}

// Decodes one downloaded tile and builds its mesh ONCE (local worker), styled for `zoom`. Logs decode + style evidence with
// the tile name on every line (several workers log at the same time; core_style_check.py groups by that name), then the
// "tile scene" line with the compact sizes.
std::shared_ptr<TileMesh> buildMesh(const TileId& id, const std::vector<std::uint8_t>& raw,
                                    const std::shared_ptr<const style::Sheet>& styles, int zoom, StyledTile& styled, double& ms) {
    const std::string name = tileName(id);
    const auto d0 = Clock::now();
    if(id.layer==4){
        // Source13 can contain only points; do not route absent line/polygon pools through road statistics.
        // Invocation: one local build; contract: preserve anchors/attrs/captions, all artwork stays shared.
        // Verification: Actions source13 fixture/cache and submitted colored POIs in tour images.
        const auto tile=decodeVectorTile(raw.data(),raw.size(),static_cast<unsigned>(id.key.z));
        auto mesh=std::make_shared<TileMesh>(buildPointMesh(tile,styles));styled=styleMesh(*mesh->style,zoom);ms=msSince(d0);
        diag::log("poi source [%s] points=%zu labels=%zu retained=%zu raw bytes=%zu ms=%.2f",name.c_str(),tile.points.shapes.size(),
            tile.placeLabels.size(),mesh->style->labels.size(),raw.size(),ms);return mesh;
    }
    if(id.layer==3){
        // Existing Apple decoder -> direct compact rings, no Java/expanded3D intermediate or zoom rebuild.
        // Invocation: independently scheduled style73 worker; absence of142 is valid empty content. Actions real fixture.
        const auto chapter=readTileChapter(raw.data(),raw.size(),142);
        const auto topology=chapter.empty()?iosmaps::BuildingTopology{}:iosmaps::building_topology(chapter.data(),chapter.size());
        auto mesh=std::make_shared<TileMesh>(buildFootprintMesh(topology,styles));styled=styleMesh(*mesh->style,zoom);ms=msSince(d0);
        diag::log("footprints [%s] parts=%zu rings=%u vertices=%zu indices=%zu gpu bytes=%zu ms=%.2f",name.c_str(),mesh->style->features.size()/2,mesh->rings,mesh->vertices.size(),mesh->indices.size(),mesh->gpuBytes(),ms);
        return mesh;
    }
    if (id.layer == 2) {
        // Purpose: reuse the existing Apple-specific decoder, then pack the flat-map content once off the UI/render threads.
        // Contract: independent style-58 identity; no tag100 is valid empty content. MapFlatLayers' Mercator metre scale
        // is stored with the immutable mesh for lane widths. Native source Z stays the decoder's 3D contract, not this pass.
        // Verification: real-tile detail host check, packed bytes and content counts in the automatically uploaded log.
        const auto chapter = readTileChapter(raw.data(), raw.size(), 100);
        const auto surfaces = chapter.empty() ? std::vector<iosmaps::SurfaceMesh>() :
            iosmaps::read_surface_meshes(chapter.data(), chapter.size());
        const double n = std::ldexp(1.0, id.key.z);
        const double metres = 40075016.686 / n / std::cosh(3.14159265358979323846 * (1 - 2 * (id.key.y + 0.5) / n));
        auto mesh = std::make_shared<TileMesh>(buildDetailMesh(surfaces, styles, id.key.z, metres));
        styled = styleMesh(*mesh->style, zoom);
        ms = msSince(d0);
        std::size_t crosswalks = 0, lanes = 0, areas = 0;
        for (const auto& f : mesh->style->features) {
            const auto material = attrValue(mesh->style->attrs[f.attrs], 100);
            if (!f.rings) ++lanes;
            else if (material && *material == 11) ++crosswalks;
            else ++areas;
        }
        diag::log("detail [%s] records=%zu surfaces=%zu lanes=%zu crosswalks=%zu unmatched=%u invisible=%zu", name.c_str(),
                  surfaces.size(), areas, lanes, crosswalks, mesh->unmatched, styled.invisible);
        diag::log("tile scene [%s] ms=%.1f vertices=%zu batches=%zu rings=%u segments=%u raw bytes=%zu indices=%zu mesh bytes=%zu",
                  name.c_str(), ms, mesh->vertices.size(), styled.batches.size(), mesh->rings, mesh->segments, raw.size(),
                  mesh->indices.size(), mesh->gpuBytes());
        mesh->unmatchedAttrs.clear(); mesh->unmatchedAttrs.shrink_to_fit();
        return mesh;
    }
    const auto tile = decodeVectorTile(raw.data(), raw.size(), static_cast<unsigned>(id.key.z));
    const double decodeMs = msSince(d0);
    diag::log("decode ms=%.1f tile %s lines shapes=%zu points=%zu features=%zu polygons shapes=%zu points=%zu features=%zu",
              decodeMs, name.c_str(), tile.lines.shapes.size(), tile.lines.xy.size() / 2, tile.lines.attrs.size() - 1,
              tile.polygons.shapes.size(), tile.polygons.xy.size() / 2, tile.polygons.attrs.size() - 1);
    const auto s0 = Clock::now();
    auto mesh = std::make_shared<TileMesh>(id.layer == 0 ? buildAreaMesh(tile, styles, id.key.z) : buildRoadMesh(tile, styles, id.key.z));
    // Purpose: expose retained source-content counts through the existing bounded auto-uploader once per build.
    // Invocation: local tile worker, never per frame. Contract: no label text/user data and no new upload channel.
    // Verification: Actions tile logs distinguish road/place references from retained packed labels.
    diag::log("labels [%s] roads=%zu places=%zu retained=%zu", name.c_str(), tile.roadLabels.size(),
              tile.placeLabels.size(), mesh->style->labels.size());
    styled = styleMesh(*mesh->style, zoom);
    const double sceneMs = msSince(s0);
    ms = decodeMs + sceneMs;
    if (id.layer == 0) {
        diag::log("style [%s] zoom=%d polygons features=%u unmatched=%u invisible=%zu", name.c_str(), zoom, mesh->featuresIn,
                  mesh->unmatched, styled.invisible);
        // One line per distinct attribute list with its feature count (a tile can have hundreds of identical ones; one line
        // each flooded the 3000-line upload queue and pushed out the lines that matter). core_style_check.py sums the counts.
        std::map<std::string, std::size_t> unmatchedCounts;
        for (const auto& attrs : mesh->unmatchedAttrs) ++unmatchedCounts[attrs];
        for (const auto& [attrs, count] : unmatchedCounts)
            diag::log("style [%s] unmatched polygon attrs=%s count=%zu", name.c_str(), attrs.c_str(), count);
        // Build-only evidence through the existing bounded uploader; do not fold line counts into polygon statistics.
        diag::log("base lines [%s] features=%u unmatched=%u invisible=%zu segments=%u", name.c_str(),
                  mesh->baseLineFeatures, mesh->baseLineUnmatched, styled.baseLineInvisible, mesh->segments);
        unmatchedCounts.clear();
        for (const auto& attrs : mesh->unmatchedBaseLines) ++unmatchedCounts[attrs];
        for (const auto& [attrs, count] : unmatchedCounts)
            diag::log("base lines [%s] unmatched attrs=%s count=%zu", name.c_str(), attrs.c_str(), count);
    } else if(id.layer==1) {
        diag::log("style [%s] zoom=%d roads features=%u unmatched=%u invisible=%zu", name.c_str(), zoom, mesh->featuresIn,
                  mesh->unmatched, styled.invisible);
        for (const auto& line : styled.roadClasses) diag::log("style [%s] road %s", name.c_str(), line.c_str());
    }
    diag::log("tile scene [%s] ms=%.1f vertices=%zu batches=%zu rings=%u segments=%u raw bytes=%zu indices=%zu mesh bytes=%zu",
              name.c_str(), sceneMs, mesh->vertices.size(), styled.batches.size(), mesh->rings, mesh->segments, raw.size(),
              mesh->indices.size(), mesh->gpuBytes());
    mesh->unmatchedAttrs.clear();
    mesh->unmatchedAttrs.shrink_to_fit();
    mesh->unmatchedBaseLines.clear();
    mesh->unmatchedBaseLines.shrink_to_fit();
    return mesh;
}

// Job picking (both queues, under mutex): a job for a tile no frame wanted in the last 2 frames goes back to None and is
// queued again if wanted later (raw bytes of a dropped build stay); otherwise the best-ranked (centre-first) job runs.
bool dropStale(const Job& j) {
    Entry& e = store[j.id];
    if (j.id.revision == serviceRevision && e.lastWanted + 2 >= renderFrame) return false;
    e.work = Work::None;
    ++counters.staleDropped;
    return true;
}
std::size_t rankOf(const Job& j) { return store[j.id].rank; }

// Purpose: reuse the existing two-frame demand lease for optional jobs without releasing geometry claims.
// Invocation: render admission and label-role job picking, under mutex. Contract: shared job/result owners
// keep pointer identities alive; revision/absence/staleness removes only the text claim. No artifact deletion.
// Verification: actual source generations and surface/pan/recovery tour; takeBestJob retains its tested erase/rank order.
bool dropTextJob(const Job& job) {
    const auto entry = store.find(job.id);
    if (job.id.revision == serviceRevision && entry != store.end() && entry->second.lastWanted + 2 >= renderFrame) return false;
    textPending.erase(job.style.get());
    ++counters.staleDropped;
    return true;
}

// Network worker (kFetchThreads): downloads one wanted tile, then hands the bytes to a local worker for the one build.
void netWorker() {
    pthread_setname_np(pthread_self(), "core-net");
    for (;;) {
        Job job;
        std::shared_ptr<const apple::Manifest> svc;
        {
            std::unique_lock<std::mutex> l(mutex);
            changed.wait(l, [] { return !netJobs.empty() && service && sheet && !manifestRefreshWanted; });
            const auto next = takeBestJob(netJobs, dropStale, rankOf);
            if (!next) continue;
            job = *next;
            svc = service;
            ++counters.fetchStarted;
        }
        try {
            const apple::Tileset& set = tilesetFor(*svc, job.id.layer);
            const auto request = apple::tileRequest(set, job.id.key.z, static_cast<int>(job.id.key.x), static_cast<int>(job.id.key.y));
            char what[64];
            std::snprintf(what, sizeof what, "tile %d/%u/%u style %d", job.id.key.z, job.id.key.x, job.id.key.y, set.style);
            const auto f0 = Clock::now();
            const auto cancelled = [id = job.id] {
                std::lock_guard<std::mutex> l(mutex);
                const auto it = store.find(id);
                return id.revision != serviceRevision || it == store.end() || it->second.lastWanted + 2 < renderFrame;
            };
            auto r = getWithRetry(request.url, request.headers, what, kTileRefusalsBeforeNewManifest, cancelled);
            std::unique_lock<std::mutex> l(mutex);
            Entry& e = store[job.id];
            if (r.cancelled || job.id.revision != serviceRevision) { e.work = Work::None; ++counters.staleDropped; continue; }
            if (r.status == 200) {
                counters.fetchBytes += r.body.size();
                ++counters.fetched;
                counters.fetchMsMax = std::max(counters.fetchMsMax, msSince(f0));
                e.raw = std::make_shared<const std::vector<std::uint8_t>>(std::move(r.body));
                e.work = Work::Build;
                localJobs.push_back({job.id, Work::Build, -1, nullptr});
                tileLine = std::string("last tile ") + what + " " + std::to_string(e.raw->size()) + " B";
                l.unlock();
                changed.notify_all();
            } else if (refusedStatus(r.status)) {
                e.work = Work::None;   // tried again with a fresh manifest and token
                manifestRefreshWanted = true;
                l.unlock();
                diag::log("tile refused %d times in a row (last HTTP %ld); fetching a fresh manifest and token",
                          kTileRefusalsBeforeNewManifest, r.status);
                changed.notify_all();
            } else {
                e.work = Work::None;
                e.failed = true;
                ++counters.fetchFailed;
                l.unlock();
                diag::log("tile %s failed HTTP %ld %s", tileName(job.id).c_str(), r.status, r.error.c_str());
            }
        } catch (const std::exception& ex) {
            diag::log("ERROR tile %s fetch: %s", tileName(job.id).c_str(), ex.what());
            std::lock_guard<std::mutex> l(mutex);
            Entry& e = store[job.id];
            e.work = Work::None;
            e.failed = true;
        }
    }
}

// Local worker (kLocalThreads): disk loads, the one build per tile (decode + mesh + write the built file), and restyles.
// Never waits on the network, so built tiles reach the screen while downloads are slow.
// Purpose: keep required mesh/cache work independent of potentially long optional font preparation.
// Invocation: existing local-worker pair, one geometry role and one label role; total thread count unchanged.
// Contract: geometry persists/publishes before text is queued. Label jobs never take Entry.work, mutate
// live source fields or invalidate saved geometry on failure. Completed text waits for render-thread admission.
// Verification: real upload-before-text trace gate, unchanged cache/gesture/tour acceptance and auto-uploaded errors.
void localWorker(bool textOnly) {
    pthread_setname_np(pthread_self(), textOnly ? "core-label" : "core-build");
    for (;;) {
        Job job;
        std::shared_ptr<const apple::Manifest> svc;
        std::shared_ptr<const style::Sheet> styles;
        Raw raw;
        {
            std::unique_lock<std::mutex> l(mutex);
            changed.wait(l, [&] { return !(textOnly ? textJobs : localJobs).empty() && service && sheet && (!textOnly || resumed); });
            const auto next = textOnly ? takeBestJob(textJobs, dropTextJob, rankOf) : takeBestJob(localJobs, dropStale, rankOf);
            if (!next) continue;
            job = *next;
            svc = service; styles = sheet; raw = store[job.id].raw;
        }
        const int zoom = job.work == Work::Restyle ? job.zoom : styleZoom(camera.snapshot().zoom);
        const auto t0 = Clock::now();
        try {
            if (job.work == Work::Text) {
                auto data = prepareLabels(*job.style, svc->stylesheetSha1, tileName(job.id), job.zoom, job.text);
                {
                    std::lock_guard<std::mutex> l(mutex);
                    readyText.push_back({job.id, job.style, std::move(data), {}});
                    dirty = true;
                }
                changed.notify_all();
                continue;
            }
            if (job.work == Work::Restyle) {
                StyledTile styled = styleMesh(*job.style, zoom);
                {
                    std::lock_guard<std::mutex> l(mutex);
                    ++counters.restyles;
                    counters.restyleMsMax = std::max(counters.restyleMsMax, msSince(t0));
                    built.push_back({job.id, Work::Restyle, nullptr, job.style, zoom, std::move(styled.batches), false});
                    dirty = true;
                }
                changed.notify_all();
                continue;
            }
            if (job.work == Work::Load) {
                const std::string path = meshPath(job.id, *svc);
                auto mesh = std::make_shared<TileMesh>();
                std::string why;
                if (path.empty() || !readMesh(path, job.id.layer, styles, *mesh, why)) {
                    const bool bad = !path.empty() && why != "missing";
                    if (bad) {
                        diag::log("disk cache bad file %s: %s (deleted, downloading again)", tileName(job.id).c_str(), why.c_str());
                        std::remove(path.c_str());
                    }
                    {
                        std::lock_guard<std::mutex> l(mutex);
                        Entry& e = store[job.id];
                        e.diskMiss = true;
                        e.work = Work::Fetch;
                        netJobs.push_back({job.id, Work::Fetch, -1, nullptr});
                        ++(bad ? counters.diskBad : counters.diskMisses);
                    }
                    changed.notify_all();
                    continue;
                }
                utimensat(AT_FDCWD, path.c_str(), nullptr, 0);   // least-recently-used order: this file was just used
                StyledTile styled = styleMesh(*mesh->style, zoom);
                {
                    std::lock_guard<std::mutex> l(mutex);
                    ++counters.diskHits; ++counters.loads;
                    counters.loadMsMax = std::max(counters.loadMsMax, msSince(t0));
                    auto style = mesh->style;
                    built.push_back({job.id, Work::Load, std::move(mesh), std::move(style), zoom, std::move(styled.batches), true});
                    dirty = true;
                }
                changed.notify_all();
                continue;
            }
            // Work::Build: the one geometry build of this tile.
            if (!raw) { std::lock_guard<std::mutex> l(mutex); store[job.id].work = Work::None; continue; }
            StyledTile styled;
            double ms = 0;
            auto mesh = buildMesh(job.id, *raw, styles, zoom, styled, ms);
            bool saved = false;
            const std::string path = meshPath(job.id, *svc);
            if (!path.empty()) {
                std::string why;
                saved = writeMesh(path, *mesh, why);
                if (!saved) diag::log("disk cache write failed %s: %s", tileName(job.id).c_str(), why.c_str());
            }
            bool trim = false;
            {
                std::lock_guard<std::mutex> l(mutex);
                Entry& e = store[job.id];
                if (++e.builds > 1) ++counters.duplicateBuilds;
                ++counters.builds;
                counters.buildMsMax = std::max(counters.buildMsMax, msSince(t0));
                if (saved) { ++counters.diskWrites; counters.diskWriteBytes += mesh->gpuBytes(); trim = ++diskWritesTotal % 64 == 0; }
                else if (!path.empty()) ++counters.diskWriteFails;
                auto style = mesh->style;
                built.push_back({job.id, Work::Build, std::move(mesh), std::move(style), zoom, std::move(styled.batches), saved});
                dirty = true;
            }
            changed.notify_all();
            if (trim) trimDisk();
        } catch (const std::exception& ex) {
            if (job.work == Work::Text) {
                diag::log("ERROR text %s: %s", tileName(job.id).c_str(), ex.what());
                {
                    std::lock_guard<std::mutex> l(mutex);
                    readyText.push_back({job.id, job.style, nullptr, ex.what()});
                    dirty = true;
                }
                changed.notify_all();
                continue;
            }
            diag::log("ERROR tile %s %s: %s", tileName(job.id).c_str(), workName(job.work), ex.what());
            std::lock_guard<std::mutex> l(mutex);
            Entry& e = store[job.id];
            e.work = Work::None;
            e.failed = true;
            e.raw.reset();
        }
    }
}

void load() {
    try {
        std::array<std::uint8_t, SHA_DIGEST_LENGTH> sheetDigest{};   // digest of the parsed sheet owned by this load
        pthread_setname_np(pthread_self(), "core-load");
        // Text assets/fonts load once here, before service publication and both worker pools, never on onCreate.
        initializeTextWorker();
        // VectorKit24B156 normal WorldType0 padding is trunc(5*scale): settings0x1b68a7634,
        // LabelManagerC2 scale0x1b68a74ec, renderer0x1b68a8160..8208. Android uses the same
        // physical-pixels/point scale as text height. Configure before any tile/raster worker exists.
        configureGlyphRaster(std::max(1,int(5*density)));
        if (!refreshService(sheetDigest)) return;
        trimDisk();   // size of what earlier runs left on disk (and the LRU trim if over budget)
        for (int i = 0; i < kFetchThreads; ++i) std::thread(netWorker).detach();
        static_assert(kLocalThreads >= 2, "geometry and optional labels require independent roles");
        for (int i = 0; i < kLocalThreads; ++i) std::thread(localWorker, i == kLocalThreads - 1).detach();
        diag::log("tile workers started count=%d local=%d disk cache=%s", kFetchThreads, kLocalThreads,
                  cacheDir.empty() ? "off" : cacheDir.c_str());
        // From here this thread only renews the manifest + token when workers report repeated refusals (process lifetime).
        for (;;) {
            {
                std::unique_lock<std::mutex> l(mutex);
                changed.wait(l, [] { return manifestRefreshWanted; });
            }
            if (!refreshService(sheetDigest)) return;
        }
    } catch (const std::exception& e) {
        fail(std::string("load: ") + e.what());
    }
}

// Purpose: convert the canonical Apple lookup + committed coverage into clipped draw dependencies.
// Invocation: renderLoop for each current resource tile. Contract: one layer/content revision; valid-empty residency
// covers a region; every exact/fallback is clipped to its assigned square. Previously presented sources stay eligible
// until a replacement covers them. Verification: coverage_check and CI's stationary area-loss assertions.
enum class Cover : std::uint8_t { Exact, Fallback, Partial, Blank };
const char* coverName(Cover c) {
    switch (c) { case Cover::Exact: return "exact"; case Cover::Fallback: return "fallback"; case Cover::Partial: return "partial";
                 default: return "blank"; }
}
struct Coverage { std::size_t exact = 0, descendants = 0, ancestorRegions = 0, blankRegions = 0; std::vector<std::string> blankNames;
    std::vector<CoverageGap> gaps; };
// Purpose: share the working source73 z15-child policy between scheduling and regional readiness.
// Invocation:3D demand at camera15+, including coarse retained cells. Contract: enumerate only the visible cell/view
// intersection, require advertised exactz15 resources, otherwise retain normal resourceTile semantics; no huge child fanout.
// Verification: Actions3D captures and regional coverage/cache counters.
std::vector<TileKey> sourceKeys(const apple::Tileset& set,std::uint8_t layer,const TileKey& cell,const CameraState& cam) {
    std::vector<TileKey> out;
    if(layer==3&&cam.oblique&&cam.zoom>=15&&cell.z<15&&set.covers(15)) {
        const double n=32768,cn=std::exp2(cell.z),scale=cam.pixelsPerWorld();
        const double x0=std::max(double(cell.x)/cn,cam.cx-cam.widthPx/(2*scale));
        const double x1=std::min((cell.x+1.0)/cn,cam.cx+cam.widthPx/(2*scale));
        const double y0=std::max(double(cell.y)/cn,cam.cy-cam.groundHeight()/(2*scale));
        const double y1=std::min((cell.y+1.0)/cn,cam.cy+cam.groundHeight()/(2*scale));
        if(x0<x1&&y0<y1){const auto index=[&](double v){return static_cast<std::uint32_t>(std::clamp(std::floor(v*n),0.0,n-1));};
            for(auto y=index(y0);y<=index(std::nextafter(y1,y0));++y)for(auto x=index(x0);x<=index(std::nextafter(x1,x0));++x){
                int z;std::uint32_t rx,ry;if(apple::resourceTile(set,15,x,y,z,rx,ry)&&z==15)out.push_back({z,rx,ry});}}
        if(!out.empty())return out;
    }
    int z;std::uint32_t x,y;if(apple::resourceTile(set,cell.z,cell.x,cell.y,z,x,y))out.push_back({z,x,y});return out;
}
// Purpose: adapt native typed regional admission to the app's five resource bundles.
// Invocation: demanded frame after uploads. Contract: ground/roads required, detail/buildings/POIs optional;
// this adapter is not the native83-type enumeration. Actual source coordinates, content revision,
// valid-empty residency and disjoint geographic clips survive sparse manifest LODs and retained coverage.
// Existing compositor owns fades; available optional content never blocks structural admission.
// Verification: captured-manifest/upload regression, stationary coverage and Actions UI tour.
void addPlaceItems(const TileKey& key,const CameraState& cam,const VkRenderer& renderer,const apple::Manifest& svc,
                   std::uint64_t revision,const std::vector<CoverageSource>& retained,std::vector<CoverageSource>& selected,
                   std::vector<VkRenderer::DrawItem>& items,Coverage& cov) {
    std::array<std::vector<TileKey>,coverageLayers> wanted;
    for(std::uint8_t layer=0;layer<kMeshLayers;++layer)wanted[layer]=sourceKeys(tilesetFor(svc,layer),layer,key,cam);
    CoverageMask required;required.set(0);required.set(1);
    const auto plan=planCoverage(key,wanted,required,[&](const CoverageSource& source){
        return renderer.hasTile({source.layer,source.key,revision});},retained);
    for(const auto& p:plan.pieces){
        if(std::find(selected.begin(),selected.end(),p.source)==selected.end())selected.push_back(p.source);
        const TileId id{p.source.layer,p.source.key,revision};
        VkRenderer::DrawItem item{};item.id=id;item.family=p.family;item.region=p.region;
        tileTransform(cam,id.key,item.transform);tileScreenRect(cam,p.region,item.rect);
        if(item.rect[0]>=item.rect[2]||item.rect[1]>=item.rect[3])continue;
        item.clip=true;items.push_back(item);
        const auto& demand=wanted[id.layer];
        if(std::find(demand.begin(),demand.end(),id.key)!=demand.end())++cov.exact;
        else if(id.key.z>key.z)++cov.descendants;else++cov.ancestorRegions;
    }
    cov.blankRegions+=plan.missing.size();
    cov.gaps.insert(cov.gaps.end(),plan.missing.begin(),plan.missing.end());
}
// Purpose: measure actual presented-source coverage, rather than counting a resident prefetched tile as displayed.
// Invocation: joint scene and drop/timing observations. Contract: disjoint logical rectangles, view-clipped demand.
// Verification: Actions exact/fallback/partial coverage and phone wanted-to-present decomposition.
Cover tileCoverage(const TileId& id,const CameraState& cam,const std::vector<VkRenderer::DrawItem>& items) {
    float r[4];tileScreenRect(cam,id.key,r);r[0]=std::max(r[0],0.f);r[1]=std::max(r[1],cam.groundTop());
    r[2]=std::min(r[2],cam.widthPx);r[3]=std::min(r[3],cam.heightPx-cam.groundTop());
    const double area=std::max(0.f,r[2]-r[0])*double(std::max(0.f,r[3]-r[1]));double covered=0,exact=0;
    for(const auto& item:items)if(item.id.layer==id.layer){
        const double overlap=std::max(0.f,std::min(r[2],item.rect[2])-std::max(r[0],item.rect[0]))*
            double(std::max(0.f,std::min(r[3],item.rect[3])-std::max(r[1],item.rect[1])));
        covered+=overlap;if(item.id==id)exact+=overlap;
    }
    if(area>0&&exact>=area-0.5)return Cover::Exact;
    if(area>0&&covered>=area-0.5)return Cover::Fallback;
    return covered>0?Cover::Partial:Cover::Blank;
}

// ---- process diagnostics (once a second / every 5 s on the render thread) -------------------------------------------
double processCpuSeconds() {   // user + system CPU of all threads, /proc/self/stat fields 14 + 15
    std::ifstream in("/proc/self/stat");
    std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto close = s.rfind(')');
    if (close == std::string::npos) return 0;
    std::istringstream rest(s.substr(close + 2));
    std::string field;
    unsigned long long utime = 0, stime = 0;
    for (int i = 3; i <= 15 && rest >> field; ++i) {
        if (i == 14) utime = std::strtoull(field.c_str(), nullptr, 10);
        if (i == 15) stime = std::strtoull(field.c_str(), nullptr, 10);
    }
    const long tick = sysconf(_SC_CLK_TCK);
    return tick > 0 ? static_cast<double>(utime + stime) / tick : 0;
}
double rssMb() {
    std::ifstream in("/proc/self/statm");
    unsigned long long size = 0, resident = 0;
    in >> size >> resident;
    return static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE)) / 1048576.0;
}
// CPU % per thread name over the interval (summed per name), top 8: shows unexpected work (e.g. a busy worker heating the phone).
std::string threadCpu(std::map<int, double>& last, double seconds) {
    std::map<std::string, double> byName;
    std::map<int, double> now;
    const long tick = sysconf(_SC_CLK_TCK);
    if (DIR* dir = opendir("/proc/self/task")) {
        while (const dirent* e = readdir(dir)) {
            const int tid = std::atoi(e->d_name);
            if (tid <= 0) continue;
            const std::string base = std::string("/proc/self/task/") + e->d_name;
            std::ifstream statIn(base + "/stat");
            std::string s((std::istreambuf_iterator<char>(statIn)), std::istreambuf_iterator<char>());
            const auto open = s.find('('), close = s.rfind(')');
            if (open == std::string::npos || close == std::string::npos || close < open) continue;
            const std::string name = s.substr(open + 1, close - open - 1);
            std::istringstream rest(s.substr(close + 2));
            std::string field;
            unsigned long long ut = 0, st = 0;
            for (int i = 3; i <= 15 && rest >> field; ++i) {
                if (i == 14) ut = std::strtoull(field.c_str(), nullptr, 10);
                if (i == 15) st = std::strtoull(field.c_str(), nullptr, 10);
            }
            const double cpu = tick > 0 ? static_cast<double>(ut + st) / tick : 0;
            now[tid] = cpu;
            const auto prev = last.find(tid);
            if (prev != last.end() && seconds > 0) byName[name] += (cpu - prev->second) / seconds * 100.0;
        }
        closedir(dir);
    }
    last = std::move(now);
    std::vector<std::pair<double, std::string>> top;
    for (const auto& [name, pct] : byName) if (pct >= 0.5) top.push_back({pct, name});
    std::sort(top.rbegin(), top.rend());
    std::string out;
    for (std::size_t i = 0; i < top.size() && i < 8; ++i) {
        char t[64];
        std::snprintf(t, sizeof t, "%s%s=%.0f", out.empty() ? "" : " ", top[i].second.c_str(), top[i].first);
        out += t;
    }
    return out.empty() ? "idle" : out;
}
// Purpose: read platform thermal diagnostics on every supported Android12+ device.
// Invocation: existing five-second render summary. Contract: typed NDK API; acquire/release stay on the
// render owner, with null-manager failure reported as before. Verification: Actions startup/tour diagnostics.
struct Thermal {
    AThermalManager* manager = AThermal_acquireManager();
    ~Thermal() { if(manager) AThermal_releaseManager(manager); }
    int now() const { return manager ? int(AThermal_getCurrentThermalStatus(manager)) : -1; }
    float room() const { return manager ? AThermal_getThermalHeadroom(manager, 0) : -1.f; }
};

// Results the render thread cannot use (no renderer): their tiles go back to None and reload from disk when wanted again.
void releaseResults(std::deque<Built>& pending) {
    std::lock_guard<std::mutex> l(mutex);
    for (const auto& b : pending) {
        const auto it = store.find(b.id);
        if (it != store.end()) {
            it->second.work = Work::None;
            if (b.diskSaved) { it->second.raw.reset(); it->second.diskMiss = false; }
        }
    }
    pending.clear();
}

void renderLoop() {
    pthread_setname_np(pthread_self(), "core-render");
    std::unique_ptr<VkRenderer> renderer;
    int frames = 0;
    bool redraw = false;
    // Per-second frame statistics (charter rule 4 / plan: frame time logged on the emulator and the phone).
    std::vector<double> secondCpu, secondLoop;
    std::array<std::size_t, 3> secondDetailDraws{};
    std::array<double, 5> secondVkStages{};
    std::size_t secondFallbackMax = 0;
    auto secondStart = Clock::now();
    auto lastStatusAt = Clock::time_point{};
    bool loggedFirstTileFrame = false;
    // Build-once change 2026-12-10: results wait here and are uploaded within kUploadBudgetMs per frame; the drop detector
    // compares each wanted tile's coverage with the previous frame ("tile drop" = it was drawn exactly and now is not).
    std::deque<Built> pendingUploads;
    std::map<TileId, Cover> lastCover;
    std::set<TileId> lastEvicted;
    CameraState lastCam{};
    bool haveLastCam = false;
    Clock::time_point lastPresent{};
    double gapMax = 0;
    int hitches = 0, dropLogs = 0, slowLogs = 0;
    std::size_t secUploads = 0, secRestyled = 0, secEvicted = 0, secDrops = 0, secDropsStill = 0, secShown = 0, secBlankMax = 0;
    std::size_t secEvictFar = 0, secEvictBytes = 0;   // memory list item 1: far-tile vs budget drops, bytes freed
    double secUploadMs = 0, secWaitMax = 0;
    Coverage lastCov;
    FadeTotals fadeTotals; // session lifetime exceeds Surface/device replacement
    std::vector<VkRenderer::DrawItem> frameItems;
    bool refreshFadeScene=true;
    std::vector<CoverageSource> committedPlaces; // actual sources from the last successful presentation
    std::uint64_t committedRevision = 0;
    using Rect = std::array<double, 4>;
    std::vector<Rect> previousRects[kMeshLayers];
    double coveragePct[kMeshLayers] = {}, lostPixels = 0;
    std::size_t lastPending = 0;
    bool wasActive = false;
    int lastMarkingsPresented = -1;
    Thermal thermal;
    double lastCpuSeconds = processCpuSeconds();
    auto lastCpuAt = Clock::now();
    std::map<int, double> threadLast;
    auto lastThreadAt = Clock::now();
    threadCpu(threadLast, 0);   // establish a counter baseline without reporting an invented first interval
    for (;;) {
        ANativeWindow* newWindow = nullptr;
        ANativeWindow* oldWindow = nullptr;   // replaced window; released after the renderer that used it is gone
        bool takeResize = false, takeGone = false,sceneChanged=false;
        int takeTrim = 0;
        std::uint64_t frameGeneration = 0, frameRedrawTicket = 0;
        {
            std::unique_lock<std::mutex> l(mutex);
            // Purpose: retain the presented map without planning/sorting/GPU work while idle, while preserving CI's
            // stationary coverage observations. Invocation: render-loop admission, same mutex as all producers.
            // Contract: only real demand reaches the render path. A foreground timeout reports the last PRESENTED
            // resource coverage; this thread alone changes GPU residency, so no frame means it has not changed.
            // No frame counter, camera, coverage baseline, UI status or GPU state is changed by this observation.
            // Paused/no-surface loops wait indefinitely. Verification: unchanged CI hold and whole-view assertions.
            const auto needsFrame = [&] { return pendingWindow || resized || goneRequested || trimRequest > 0 || (resumed&&currentWindow&&(dirty||redraw)); };
            if (!resumed || !currentWindow){if(renderer)renderer->pauseFades();changed.wait(l,needsFrame);}
            else if (!changed.wait_for(l, std::chrono::seconds(1), needsFrame)) {
                if (haveLastCam)
                    diag::log("coverage base pct=%.4f roads pct=%.4f lost still px=%.3f revision=%llu pending=%zu touch=%d idle=1",
                              coveragePct[0], coveragePct[1], lostPixels, static_cast<unsigned long long>(committedRevision),
                              lastPending, touching.load() ? 1 : 0);
                continue;
            }
            newWindow = pendingWindow; pendingWindow = nullptr;
            // Handed over in the same locked step: at every moment the window this thread may use is currentWindow, so
            // surfaceGone() can never see "no window" while a renderer is being built on one.
            if (newWindow) { oldWindow = currentWindow; currentWindow = newWindow; }
            takeResize = resized; resized = false;
            takeGone = goneRequested; goneRequested = false;
            takeTrim = trimRequest; trimRequest = 0;
            sceneChanged=dirty||!built.empty()||!pendingUploads.empty()||takeResize||newWindow||refreshFadeScene;
            refreshFadeScene=false;
            dirty = false;
            // Purpose: one writer publishes optional label payloads without changing drawable geometry.
            // Invocation: render admission, before every surface/lifecycle branch. Contract: job owner
            // identity plus revision fences late results; workers never read/write these mutable slots.
            // Completed payloads survive pause and need no GPU context; a failed row extension also
            // retains previously prepared rows, so returning to a visited zoom keeps its valid lettering.
            // Verification: actual upload-before-text order and surface/recovery tour; errors auto-upload and show here.
            for (auto& result : readyText) {
                if (result.id.revision == serviceRevision) {
                    if(result.data)result.owner->text = std::move(result.data);
                    result.owner->textFailed = !result.error.empty();
                    if (!result.error.empty()) { errorLine = "labels: " + result.error; publishStatusLocked(); }
                }
                textPending.erase(result.owner.get());
            }
            readyText.clear();
            frameGeneration = surfaceGeneration;
            frameRedrawTicket = redrawRequested;
            for (auto& b : built) pendingUploads.push_back(std::move(b));   // results move to this thread
            built.clear();
        }
        const auto loopStart = Clock::now();
        if (takeTrim > 0) {
            // Purpose: free memory while the app is hidden (owner memory list item 2, 2026-12-14). Before this nothing
            // handled Android's trim signals, so the app held every tile, atlas page and cache in the background.
            // Invocation: MainActivity.onTrimMemory -> trimMemory(); handled here on the render thread, between frames.
            // Contract: TRIM_MEMORY_UI_HIDDEN (20) keeps the tiles of the last view (instant resume) and drops the rest;
            // TRIM_MEMORY_BACKGROUND (40) or higher drops every tile. Both drop the label atlas/glyphs, idle store entries
            // and the decoded artwork/look caches. Everything reloads from the built-tile disk cache or is rebuilt on demand.
            // Verification: "memory trim" receipt in the auto-uploaded log (HOME press in the CI tour).
            const bool all = takeTrim >= 40;
            VkRenderer::Trimmed t;
            if (renderer) t = renderer->trimMemory(all);
            if (all) { committedPlaces.clear(); lastCover.clear(); }
            std::size_t storeDropped = 0;
            {
                std::lock_guard<std::mutex> l(mutex);
                for (auto it = store.begin(); it != store.end();)
                    if (it->second.work == Work::None) { it = store.erase(it); ++storeDropped; } else ++it;
            }
            const std::size_t caches = trimTextCaches();
            diag::log("memory trim level=%d all=%d tiles=%zu tile MB=%.2f atlas pages=%zu atlas MB=%.2f glyphs=%zu store=%zu text caches=%zu",
                      takeTrim, all ? 1 : 0, t.tiles, t.tileBytes / 1048576.0, t.atlasPages, t.atlasBytes / 1048576.0, t.glyphs,
                      storeDropped, caches);
        }
        if (takeGone) {
            std::string error;
            if(renderer&&!renderer->detachSurface(error)){fail("surface detach: "+error);renderer.reset();}
            if(!renderer)releaseResults(pendingUploads);
            if (oldWindow) ANativeWindow_release(oldWindow);
            std::lock_guard<std::mutex> l(mutex);
            if (currentWindow) ANativeWindow_release(currentWindow);
            currentWindow = nullptr;
            goneDone = true;
            completeSurfaceRedrawLocked(redrawRequested, "detached");
            released.notify_all();
            diag::log("render surface released");
            redraw = false;
            haveLastCam = false;
            continue;
        }
        if (newWindow) {
            // Surface lifetime is smaller than the GPU cache lifetime. Only an actual attach failure recreates device data.
            std::string error;
            if(renderer&&!renderer->attachSurface(newWindow,error)){
                diag::log("retained surface attach failed: %s; recreating device",error.c_str());renderer.reset();
            }
            haveLastCam = false;
            if (oldWindow) ANativeWindow_release(oldWindow);
            const auto t0 = Clock::now();
            if(!renderer){
                committedPlaces.clear();lastCover.clear();
                auto r=std::make_unique<VkRenderer>(newWindow,fadeTotals);
                if(!r->init(error)){fail("vulkan: "+error);continue;}renderer=std::move(r);
            }
            renderer->setDensity(density);
            std::lock_guard<std::mutex> l(mutex);
            gpuLine = renderer->describe() + " init " + std::to_string(static_cast<int>(msSince(t0))) + " ms";
            publishStatusLocked();
            takeResize = false;
            redraw = true;
        }
        if (!renderer) { releaseResults(pendingUploads); redraw = false; continue; }   // no surface: tiles reload from disk later
        if (!renderer->hasSurface()) { redraw=false; continue; } // retain completed claims until a surface can use them
        if (takeResize) {
            std::string error;
            if (!renderer->recreateSwapchain(error)) { fail("swapchain: " + error); renderer.reset(); releaseResults(pendingUploads); continue; }
            redraw = true;
        }
        camera.setViewport(renderer->logicalWidth(), renderer->logicalHeight(), density);
        const CameraState cam = camera.snapshot();
        const int targetZoom = styleZoom(cam.zoom);
        // Purpose: animate retained display state without tile selection/queues/geometry/coverage allocations.
        // Invocation: only a fade requested this frame. Contract: normal arrivals/touches still wake dirty; only
        // successful presentation acknowledges Android redraw. Verification: idle/fade/gesture/recreate tour gates.
        if(!sceneChanged&&pendingUploads.empty()&&renderer->fading()){
            std::string error;double cpu=0;VkRenderer::FrameStats stats;
            const auto result=renderer->drawTiles(frameItems,targetZoom,0xFFF9F5EDu,error,cpu,stats,false);
            redraw=renderer->fading()||stats.labels.retry;
            if(result==VkRenderer::Result::Failed){fail("fade draw: "+error);renderer.reset();releaseResults(pendingUploads);}
            else if(result==VkRenderer::Result::Recreate){refreshFadeScene=true;if(!renderer->recreateSwapchain(error)){fail("fade swapchain: "+error);renderer.reset();}redraw=true;}
            else if(result==VkRenderer::Result::Retry)redraw=true;
            else {std::lock_guard<std::mutex> lock(mutex);if(frameGeneration==surfaceGeneration&&!goneRequested)completeSurfaceRedrawLocked(frameRedrawTicket,"presented");}
            continue;
        }
        const auto data = dataTiles(cam);
        std::shared_ptr<const apple::Manifest> svc;
        std::uint64_t revision;
        { std::lock_guard<std::mutex> l(mutex); svc = service; revision = serviceRevision; }
        if (committedRevision != revision) {
            committedPlaces.clear();
            haveLastCam = false; committedRevision = revision;
        }
        // Current viewport wins over the previous scheduling rank after a fast camera move. Obsolete artifacts remain
        // on disk; source-generation mismatch is rejected even when XYZ happens to match a new resource.
        const auto visibleNow = [&](const TileId& id) {
            float rect[4]; tileScreenRect(cam, id.key, rect);
            return rect[0] < cam.widthPx && rect[1] < cam.heightPx-cam.groundTop() && rect[2] > 0 && rect[3] > cam.groundTop();
        };
        std::stable_sort(pendingUploads.begin(), pendingUploads.end(), [&](const Built& a, const Built& b) {
            const bool av = visibleNow(a.id), bv = visibleNow(b.id);
            if (av != bv) return av;
            std::lock_guard<std::mutex> l(mutex);
            return store[a.id].rank < store[b.id].rank;
        });
        // Results: restyles are applied at once (a small batch list); meshes are uploaded until kUploadBudgetMs is used, the
        // rest waits for the next frame so a burst of arrivals never stalls a gesture. A tile's job ends only here.
        std::string error;
        bool uploadFailed = false;
        std::vector<TileId> finished, rawDone;
        const auto u0 = Clock::now();
        std::size_t frameUploads = 0;
        while (!pendingUploads.empty()) {
            Built& b = pendingUploads.front();
            bool stale;
            {
                std::lock_guard<std::mutex> l(mutex);
                const auto& e = store[b.id];
                stale = b.id.revision != revision || (!visibleNow(b.id) && e.lastWanted + 2 < renderFrame);
            }
            if (stale || (b.mesh && renderer->hasTile(b.id))) {
                if (b.diskSaved) rawDone.push_back(b.id);
                finished.push_back(b.id);
                pendingUploads.pop_front();
                continue;
            }
            if (b.mesh) {
                if (frameUploads > 0 && msSince(u0) > kUploadBudgetMs) break;
                if (!renderer->uploadTile(b.id, std::move(b.mesh), b.zoom, std::move(b.batches), workName(b.work), error)) {
                    uploadFailed = true;
                    break;
                }
                ++frameUploads;
                if (b.work == Work::Build && b.diskSaved) rawDone.push_back(b.id);
            } else if (renderer->setStyle(b.id, b.style.get(), b.zoom, std::move(b.batches))) {
                ++secRestyled;
            }
            finished.push_back(b.id);
            pendingUploads.pop_front();
        }
        secUploads += frameUploads;
        secUploadMs += msSince(u0);
        // Purpose: release every consumed claim even if a later upload in the batch fails.
        // Invocation: completion drain, before renderer teardown or new request admission. Contract: successfully saved
        // artifacts are disk-loadable again; an upload failure must not strand earlier tiles in Work::Build forever.
        // Verification: source ownership review; CI surface recreation exercises result release and disk reload.
        {
            std::lock_guard<std::mutex> l(mutex);
            for (const auto& id : finished) {
                const auto it = store.find(id);
                if (it != store.end()) it->second.work = Work::None;
            }
            for (const auto& id : rawDone) {
                const auto it = store.find(id);
                if (it != store.end()) { it->second.raw.reset(); it->second.diskMiss = false; }
            }
        }
        if (uploadFailed) { fail("upload: " + error); renderer.reset(); releaseResults(pendingUploads); continue; }

        // Plan the frame: camera -> data tiles -> each layer's resource tiles -> store requests -> draw items.
        std::vector<TileKey> wanted[kMeshLayers];
        if (svc) {
            for (std::uint8_t layer = 0; layer < kMeshLayers; ++layer) {
                const apple::Tileset& set = tilesetFor(*svc, layer);
                for (const auto& k : data) {
                    for(const auto& r:sourceKeys(set,layer,k,cam))
                        if (std::find(wanted[layer].begin(), wanted[layer].end(), r) == wanted[layer].end()) wanted[layer].push_back(r);
                }
            }
        }
        // Coverage first (render thread only reads its own renderer): what each wanted tile draws this frame.
        std::vector<VkRenderer::DrawItem> fallback;
        std::vector<CoverageSource> selectedPlaces;
        Coverage cov;
        std::map<TileId, Cover> nowCover;
        if(svc)for(const auto& key:data)addPlaceItems(key,cam,*renderer,*svc,revision,committedPlaces,selectedPlaces,fallback,cov);
        for (std::uint8_t layer = 0; layer < kMeshLayers; ++layer)
            for (const auto& key : wanted[layer]){
                const TileId id{layer,key,revision};const auto cover=tileCoverage(id,cam,fallback);nowCover[id]=cover;
                if((cover==Cover::Blank||cover==Cover::Partial)&&cov.blankNames.size()<3)cov.blankNames.push_back(tileName(id));
            }
        const std::size_t fallbackCount = cov.descendants + cov.ancestorRegions;
        std::set<TileId> pins;
        for (const auto& item : fallback) pins.insert(item.id);
        // Exact resources remain pinned while their required regional partners are loading.
        for(std::uint8_t layer=0;layer<kMeshLayers;++layer)for(const auto& key:wanted[layer])pins.insert({layer,key,revision});
        // Purpose: prefetch coarse resources only for missing required geometry, not delayed optional content.
        // Invocation: demanded scene with uncovered regions. Contract: two parent levels are OUR policy, mapped
        // through sparse manifest coverage; pin prepared dependencies. Verification: regional trace/UI tour.
        std::vector<TileKey> coarse[kMeshLayers];
        if (svc && cov.blankRegions) for (std::uint8_t layer = 0; layer < kMeshLayers; ++layer) {
            const auto& set = tilesetFor(*svc, layer);
            for (const auto& key : data) {
                if(std::none_of(cov.gaps.begin(),cov.gaps.end(),[&](const auto& gap){
                    return gap.requiredMissing.test(layer)&&coverageContains(key,gap.region);}))continue;
                TileKey up = key;
                for (int n = 0; n < 2 && up.z > 1; ++n) up = up.parent();
                int z; std::uint32_t x, y;
                if (apple::resourceTile(set, up.z, up.x, up.y, z, x, y)) {
                    const TileKey c{z, x, y};
                    if (std::find(wanted[layer].begin(),wanted[layer].end(),c)==wanted[layer].end() &&
                        std::find(coarse[layer].begin(), coarse[layer].end(), c) == coarse[layer].end())
                        coarse[layer].push_back(c);
                    pins.insert({layer, c, revision});
                }
            }
        }
        renderer->pin(pins);
        // Drop detector: a wanted tile drawn exactly last frame and not now (the user's "tiles disappear and reappear").
        const bool still = haveLastCam && cam.cx == lastCam.cx && cam.cy == lastCam.cy && cam.zoom == lastCam.zoom && cam.oblique==lastCam.oblique;
        // Coverage measures resource availability, not background-colour pixels (valid land/empty road tiles count).
        // Disjoint rectangles make lost area detectable even when new arrivals add an equal area elsewhere.
        std::vector<Rect> rects[kMeshLayers];
        const auto area = [](const Rect& r) { return std::max(0.0, r[2] - r[0]) * std::max(0.0, r[3] - r[1]); };
        const auto overlap = [&](const Rect& a, const Rect& b) {
            return area({std::max(a[0], b[0]), std::max(a[1], b[1]), std::min(a[2], b[2]), std::min(a[3], b[3])});
        };
        for (const auto& item : fallback)
            rects[item.id.layer].push_back({std::max(0.0, double(item.rect[0])), std::max(double(cam.groundTop()), double(item.rect[1])),
                std::min(double(cam.widthPx), double(item.rect[2])), std::min(double(cam.heightPx-cam.groundTop()), double(item.rect[3]))});
        for (std::size_t layer = 0; layer < kMeshLayers; ++layer) {
            double covered = 0;
            for (const auto& r : rects[layer]) covered += area(r);
            coveragePct[layer] = covered * 100.0 / std::max(1.0, double(cam.widthPx) * cam.groundHeight());
            if (still) for (const auto& old : previousRects[layer]) {
                double retained = 0;
                for (const auto& r : rects[layer]) retained += overlap(old, r);
                lostPixels += std::max(0.0, area(old) - retained);
            }
        }
        std::vector<TileId> shown;
        for (const auto& [id, c] : nowCover) {
            const auto prev = lastCover.find(id);
            const bool wasExact = prev != lastCover.end() && prev->second == Cover::Exact;
            if (c == Cover::Exact && !wasExact) shown.push_back(id);
            if (!wasExact || c == Cover::Exact) continue;
            ++secDrops;
            if (still) ++secDropsStill;
            if (dropLogs < 20) {
                ++dropLogs;
                diag::log("tile drop %s exact -> %s still=%d on gpu=%d evicted last frame=%d", tileName(id).c_str(), coverName(c),
                          still ? 1 : 0, renderer->hasTile(id) ? 1 : 0, lastEvicted.count(id) ? 1 : 0);
            }
        }
        secBlankMax = std::max(secBlankMax, cov.blankRegions);
        lastCov = cov;

        std::size_t pending = 0;
        {
            std::lock_guard<std::mutex> l(mutex);
            ++renderFrame;
            // Timing owns current visible demand only: never coarse prefetch, time away from the view, or pause time.
            for(auto& [id,e]:store)if(!nowCover.count(id))e.waiting=false;
            bool queued = false;
            for (std::uint8_t layer = 0; layer < kMeshLayers; ++layer) {
                std::vector<TileKey> demand = cov.blankRegions ? coarse[layer] : wanted[layer];
                const auto& tail = cov.blankRegions ? wanted[layer] : coarse[layer];
                demand.insert(demand.end(), tail.begin(), tail.end());
                for (const auto& item : fallback)
                    if (item.id.layer == layer && std::find(demand.begin(), demand.end(), item.id.key) == demand.end())
                        demand.push_back(item.id.key);
                for (std::size_t i = 0; i < demand.size(); ++i) {
                    const TileId id{layer, demand[i], revision};
                    Entry& e = store[id];
                    e.lastWanted = renderFrame;
                    e.rank = i;
                    const bool onGpu = renderer->hasTile(id);
                    if (onGpu) {
                        const int labelZoom=std::clamp(int(std::floor(cam.zoom)),0,23);
                        if (auto owner = renderer->styleOf(id); owner && !owner->labels.empty() &&
                            (!owner->text||!(owner->text->preparedZooms&(std::uint32_t{1}<<labelZoom))) &&
                            !owner->textFailed && textPending.insert(owner.get()).second) {
                            textJobs.push_back({id, Work::Text, labelZoom, owner, owner->text});
                            queued = true;
                        }
                        // On screen: only its colours/widths for a new style zoom may be missing - restyle, never rebuild.
                        if (e.work == Work::None && !renderer->hasStyle(id, targetZoom))
                            if (auto st = renderer->styleOf(id)) {
                                e.work = Work::Restyle;
                                localJobs.push_back({id, Work::Restyle, targetZoom, std::move(st)});
                                queued = true;
                            }
                    } else if (e.work == Work::None && !e.failed) {
                        if (e.raw) { e.work = Work::Build; localJobs.push_back({id, Work::Build, -1, nullptr}); }
                        else if (!e.diskMiss && !cacheDir.empty()) { e.work = Work::Load; localJobs.push_back({id, Work::Load, -1, nullptr}); }
                        else { e.work = Work::Fetch; netJobs.push_back({id, Work::Fetch, -1, nullptr}); }
                        queued = true;
                    }
                    const auto visible=nowCover.find(id);
                    if(visible!=nowCover.end()&&visible->second!=Cover::Exact&&!e.waiting){e.waiting=true;e.wantedSince=Clock::now();}
                    if (e.work != Work::None) ++pending;
                }
            }
            // Release stale queued label owners promptly even while another label tile is being prepared.
            textJobs.erase(std::remove_if(textJobs.begin(),textJobs.end(),dropTextJob),textJobs.end());
            // Store bound: drop the least recently wanted entries that no frame needs and that have no job.
            if (store.size() > kRawStoreLimit) {
                std::vector<std::pair<std::uint64_t, TileId>> idle;
                for (const auto& [id, e] : store)
                    if (e.lastWanted + 2 < renderFrame && e.work == Work::None) idle.push_back({e.lastWanted, id});
                std::sort(idle.begin(), idle.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
                for (std::size_t i = 0; i < idle.size() && store.size() > kRawStoreLimit; ++i) store.erase(idle[i].second);
            }
            if (queued) changed.notify_all();
        }

        double cpuMs = 0;
        VkRenderer::FrameStats stats;
        const bool frameMarkings=markingsVisible.load();renderer->setMarkingsVisible(frameMarkings);renderer->setCamera(cam);
        frameItems=fallback;
        const auto result = renderer->drawTiles(frameItems, targetZoom, 0xFFF9F5EDu, error, cpuMs, stats);
        // Upload backlog draws another frame; all other arrivals and touches wake the condition variable.
        redraw = !pendingUploads.empty() || stats.labels.retry || renderer->fading(); // bounded atlas transfer/retirement backlog; rasters wake by event
        if (result == VkRenderer::Result::Failed) { fail("draw: " + error); renderer.reset(); releaseResults(pendingUploads); continue; }
        if (result == VkRenderer::Result::Retry) { redraw = true; continue; }
        if (result == VkRenderer::Result::Recreate) {
            refreshFadeScene=true; // physical extent/pre-rotation may have changed; reproject retained world content
            if (!renderer->recreateSwapchain(error)) { fail("swapchain: " + error); renderer.reset(); releaseResults(pendingUploads); continue; }
            redraw = true;
            continue;
        }
        // Only a presented frame becomes the comparison/continuity baseline. A retry or out-of-date swapchain did not
        // show this camera; treating it as presented would compare rectangles from two different views as stationary.
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (frameGeneration == surfaceGeneration && !goneRequested)
                completeSurfaceRedrawLocked(frameRedrawTicket, "presented");
            for(const auto& id:shown){auto it=store.find(id);if(it==store.end()||!it->second.waiting)continue;
                it->second.waiting=false;const double waited=msSince(it->second.wantedSince);++secShown;secWaitMax=std::max(secWaitMax,waited);
                if(waited>1000&&slowLogs<10){++slowLogs;diag::log("slow tile %s on screen after ms=%.0f builds=%u",tileName(id).c_str(),waited,it->second.builds);}
            }
        }
        // Log the actual presented option, not a newer UI value that may have arrived while this frame waited.
        if(lastMarkingsPresented!=int(frameMarkings)){
            lastMarkingsPresented=frameMarkings;diag::log("markings presented visible=%d lanes=%zu crosswalks=%zu",
                frameMarkings?1:0,stats.detailLanes,stats.detailCrosswalks);
        }
        // Purpose: expose actual displayed3D state/geometry through the existing bounded uploader, no polling.
        // Invocation: successful demanded presentation; contract: emit once per mode change, then existing summary cadence.
        // Verification: Actions3D/off phases reject a flag-only scene with no solid triangles.
        static int lastOblique=-1;
        if(lastOblique!=int(cam.oblique)){
            lastOblique=cam.oblique;
            diag::log("buildings presented oblique=%d triangles=%zu",cam.oblique?1:0,stats.solidTriangles);
        }
        lastCover = std::move(nowCover);
        lastCam = cam;
        haveLastCam = true;
        lastPending = pending;
        committedPlaces=std::move(selectedPlaces);
        for(std::size_t layer=0;layer<kMeshLayers;++layer)previousRects[layer]=std::move(rects[layer]);
        // Eviction AFTER the frame is recorded: a tile drawn this frame or uploaded in the last 2 frames is never dropped.
        const std::size_t keep = kMeshLayers * static_cast<std::size_t>((9 + cam.widthPx / 512) * (9 + cam.heightPx / 512));
        const auto evicted = renderer->evict(keep, kGpuBudget);
        lastEvicted.clear();
        for (const auto& ev : evicted) lastEvicted.insert(ev.id);
        secEvicted += evicted.size();
        for (const auto& ev : evicted) { if (ev.far) ++secEvictFar; secEvictBytes += ev.bytes; }

        ++frames;
        const auto presentedAt = Clock::now();
        const bool active = touching.load();
        if (lastPresent != Clock::time_point{} && active && wasActive) {
            const double gap = std::chrono::duration<double, std::milli>(presentedAt - lastPresent).count();
            gapMax = std::max(gapMax, gap);
            if (gap > 50) ++hitches;
        }
        lastPresent = presentedAt;
        wasActive = active;
        secondCpu.push_back(cpuMs);
        for (std::size_t i = 0; i < secondVkStages.size(); ++i)
            secondVkStages[i] = std::max(secondVkStages[i], stats.wallStages[i]);
        secondDetailDraws[0] = std::max(secondDetailDraws[0], stats.detailSurfaces);
        secondDetailDraws[1] = std::max(secondDetailDraws[1], stats.detailLanes);
        secondDetailDraws[2] = std::max(secondDetailDraws[2], stats.detailCrosswalks);
        secondLoop.push_back(msSince(loopStart));
        secondFallbackMax = std::max(secondFallbackMax, fallbackCount);
        if (frames <= 3) diag::log("frame %d presented cpu ms=%.2f tiles=%zu", frames, cpuMs, stats.tiles);
        if (renderer->takeJustPresentedScene() && !loggedFirstTileFrame) {
            loggedFirstTileFrame = true;
            diag::log("tile frame ms since start=%.0f", msSince(startClock));
        }
        if (Clock::now() - secondStart >= std::chrono::seconds(1)) {
            const double elapsed = std::chrono::duration<double>(Clock::now() - secondStart).count();
            std::sort(secondCpu.begin(), secondCpu.end());
            std::sort(secondLoop.begin(), secondLoop.end());
            // fallback = the most wanted-tile pieces drawn from another level in any one frame of this second.
            // Purpose: identify the actual wall-time owner behind the observed software-Vulkan frame gaps.
            // Invocation: existing once-per-second render diagnostics. Contract: maxima of disjoint frame intervals;
            // existing bounded uploader, no new timer/UI update, no GPU timestamp or CPU attribution claim.
            // Verification: next Actions tour and uploaded phone log; all frame/coverage acceptance stays intact.
            diag::log("vk stage wall ms max fence=%.2f acquire=%.2f record=%.2f submit=%.2f present=%.2f",
                      secondVkStages[0], secondVkStages[1], secondVkStages[2], secondVkStages[3], secondVkStages[4]);
            // Existing bounded upload/cadence, no extra timer or per-frame logging; counts prove submitted labels.
            // Actual command/quad counts expose batching through the existing bounded auto-uploader.
            diag::log("labels draw roads=%zu places=%zu pois=%zu shields=%zu quads=%zu pending=%zu atlas MB=%.2f uploadedBytes=%zu drawCalls=%zu submittedQuads=%zu",stats.labels.roads,
                      stats.labels.places,stats.labels.pois,stats.labels.shields,stats.labels.quads,stats.labels.pending,stats.labels.atlasBytes/1048576.0,stats.labels.uploadedBytes,stats.labels.drawCalls,stats.labels.submittedQuads);
            diag::log("footprints draw parts=%zu",stats.footprints);
            diag::log("buildings presented oblique=%d triangles=%zu",cam.oblique?1:0,stats.solidTriangles);
            diag::log("frames n=%zu cpu ms p50=%.2f max=%.2f zoom=%.2f data z=%d wanted base=%zu roads=%zu drawn=%zu fallback=%zu "
                      "gpu tiles=%zu pending=%zu loop ms p50=%.2f max=%.2f gap max ms=%.0f hitches=%d", secondCpu.size(),
                      secondCpu[secondCpu.size() / 2], secondCpu.back(), cam.zoom, data.empty() ? -1 : data[0].z, wanted[0].size(),
                      wanted[1].size(), stats.tiles, secondFallbackMax, renderer->tileCount(), pending,
                      secondLoop[secondLoop.size() / 2], secondLoop.back(), gapMax, hitches);
            diag::log("pipeline uploads=%zu upload ms=%.1f waiting=%zu restyled=%zu evicted=%zu gpu MB base=%.2f roads=%.2f "
                      "cover exact=%zu below=%zu above=%zu blank=%zu blank max=%zu drops=%zu still=%zu shown=%zu wait max ms=%.0f detail MB=%.2f buildings MB=%.2f text MB=%.2f",
                      secUploads, secUploadMs, pendingUploads.size(), secRestyled, secEvicted, renderer->layerBytes(0) / 1048576.0,
                      renderer->layerBytes(1) / 1048576.0, lastCov.exact, lastCov.descendants, lastCov.ancestorRegions,
                      lastCov.blankRegions, secBlankMax, secDrops, secDropsStill, secShown, secWaitMax, renderer->layerBytes(2) / 1048576.0,
                      renderer->layerBytes(3)/1048576.0,stats.labels.gpuBytes/1048576.0);
            diag::log("coverage base pct=%.4f roads pct=%.4f lost still px=%.3f revision=%llu pending=%zu touch=%d",
                      coveragePct[0], coveragePct[1], lostPixels, static_cast<unsigned long long>(revision), pending, active ? 1 : 0);
            if (secEvicted)
                diag::log("memory evict far=%zu budget=%zu freed MB=%.2f gpu tiles=%zu", secEvictFar, secEvicted - secEvictFar,
                          secEvictBytes / 1048576.0, renderer->tileCount());
            // Purpose: retain actual colour-draw evidence beside decoded counts, once per existing summary interval.
            // Contract: per-frame maxima; no new timer, UI work or log sink. Verification: tour requires all three kinds.
            diag::log("detail draw surfaces=%zu lanes=%zu crosswalks=%zu", secondDetailDraws[0], secondDetailDraws[1], secondDetailDraws[2]);
            if (!lastCov.blankNames.empty()) {
                std::string names;
                for (const auto& n : lastCov.blankNames) names += (names.empty() ? "" : ", ") + n;
                diag::log("blank tiles (nothing above or below on the GPU): %s", names.c_str());
            }
            Counters c;
            std::size_t netQ, localQ, textQ;
            {
                std::lock_guard<std::mutex> l(mutex);
                c = counters;
                counters = Counters{};
                netQ = netJobs.size();
                localQ = localJobs.size();
                textQ = textPending.size();
            }
            diag::log("loading net queue=%zu local queue=%zu fetch started=%llu done=%llu KB=%.0f failed=%llu ms max=%.0f disk hit=%llu "
                      "miss=%llu bad=%llu write=%llu KB=%.0f fail=%llu builds=%llu duplicate=%llu ms max=%.0f loads=%llu ms max=%.0f "
                      "restyles=%llu ms max=%.1f stale dropped=%llu text pending=%zu", netQ, localQ, c.fetchStarted, c.fetched, c.fetchBytes / 1024.0,
                      c.fetchFailed, c.fetchMsMax, c.diskHits, c.diskMisses, c.diskBad, c.diskWrites, c.diskWriteBytes / 1024.0,
                      c.diskWriteFails, c.builds, c.duplicateBuilds, c.buildMsMax, c.loads, c.loadMsMax, c.restyles, c.restyleMsMax,
                      c.staleDropped, textQ);
            const double cpuNow = processCpuSeconds();
            const double cpuPct = (cpuNow - lastCpuSeconds) / std::max(1e-3, std::chrono::duration<double>(Clock::now() - lastCpuAt).count()) * 100.0;
            diag::log("process rss MB=%.0f cpu %%=%.0f thermal=%d headroom=%.2f log dropped=%llu log posts failed=%llu", rssMb(), cpuPct,
                      thermal.now(), thermal.room(), diag::dropped(), diag::failedPosts());
            // Purpose: keep per-thread CPU percentages meaningful after event-driven idle gaps and HOME/resume.
            // Invocation: existing bounded diagnostics only; no new wakeup or UI work. Contract: counter delta divided
            // by the measured steady-clock interval, never by five presumed render-summary ticks.
            // Verification: compare logged interval/percentages with TourTest's independent /proc samples on Actions.
            const auto threadAt = Clock::now();
            const double threadSeconds = std::chrono::duration<double>(threadAt - lastThreadAt).count();
            if (threadSeconds >= 5.0) {
                diag::log("threads cpu %% %s interval s=%.3f", threadCpu(threadLast, threadSeconds).c_str(), threadSeconds);
                lastThreadAt = threadAt;
            }
            (void)elapsed;
            lastCpuSeconds = cpuNow;
            lastCpuAt = Clock::now();
            secondCpu.clear();
            secondVkStages.fill(0);
            secondDetailDraws.fill(0);
            secondLoop.clear();
            secondFallbackMax = 0;
            gapMax = 0; hitches = 0; dropLogs = 0; slowLogs = 0;
            secUploads = secRestyled = secEvicted = secDrops = secDropsStill = secShown = secBlankMax = 0;
            secEvictFar = secEvictBytes = 0;
            secUploadMs = secWaitMax = 0;
            lostPixels = 0;
            secondStart = Clock::now();
        }
        // The small overlay follows the first frame, at most one moving summary per second, and the settled result.
        // This cadence is UI policy, not an iOS rendering rule; it never schedules a map frame or a background timer.
        if (lastStatusAt == Clock::time_point{} || presentedAt - lastStatusAt >= std::chrono::seconds(1) ||
            (!active && pending == 0 && !redraw)) {
            std::lock_guard<std::mutex> l(mutex);
            char text[160];
            std::snprintf(text, sizeof text, "zoom %.2f, data z%d, tiles %zu (+%zu pending), last cpu %.2f ms", cam.zoom,
                          data.empty() ? -1 : data[0].z, stats.tiles, pending, cpuMs);
            frameLine = text;
            publishStatusLocked();
            lastStatusAt = presentedAt;
        }
    }
}
}  // namespace

void start(AAssetManager* assets, const std::string& device, const std::string& diagUrl, const std::string& buildId,
           const std::string& tileCacheDir,const std::function<void()>& initializeText) {
    {
        std::lock_guard<std::mutex> l(mutex);
        if (started) return;
        started = true;
        startClock = Clock::now();
        cacheDir = tileCacheDir;   // before any worker thread exists (they are started by the load thread below)
        // Screen density for line widths (points -> pixels): dpi / 160, Android's definition of one density-independent point.
        if (AConfiguration* config = AConfiguration_new()) {
            AConfiguration_fromAssetManager(config, assets);
            const int dpi = AConfiguration_getDensity(config);
            AConfiguration_delete(config);
            if (dpi > 0 && dpi < 0xfffe) density = static_cast<float>(dpi) / 160.f;
        }
    }
    std::string pem;
    if (AAsset* a = AAssetManager_open(assets, "cacert.pem", AASSET_MODE_BUFFER)) {
        const auto* data = static_cast<const char*>(AAsset_getBuffer(a));
        if (data) pem.assign(data, static_cast<std::size_t>(AAsset_getLength(a)));
        AAsset_close(a);
    }
    const bool netReady = net::init(pem);
    diag::start(diagUrl, device, buildId);
    diag::log("session start device=%s build=%s caBytes=%zu density=%.2f upload=%s", device.c_str(), buildId.c_str(), net::caBytes(), density,
              diagUrl.empty() ? "off" : "on");
    if (pem.empty()) { fail("CA bundle asset missing"); return; }
    if (!netReady) { fail("curl_global_init failed"); return; }
    // Initialize short JNI class binding after TLS/auto-upload; core-load owns all asset/font initialization.
    // The synchronous callback retains no JNI environment after start returns. Verification: Actions startup/error path.
    try {initializeText();}catch(const std::exception& e){fail(std::string("text initialization: ")+e.what());return;}
    if (!cacheDir.empty() && mkdir(cacheDir.c_str(), 0700) != 0 && errno != EEXIST) {
        diag::log("disk cache off: mkdir %s: %s", cacheDir.c_str(), std::strerror(errno));   // the map still works, from the network
        std::lock_guard<std::mutex> l(mutex);
        cacheDir.clear();
    }
    // The render thread is the only owner of window references; surface()/surfaceGone() check renderRunning so that a
    // failed start can never leave a window reference held or a surfaceGone() waiting for a thread that does not exist.
    try {
        { std::lock_guard<std::mutex> l(mutex); renderRunning = true; }
        std::thread(renderLoop).detach();
    } catch (const std::exception& e) {
        { std::lock_guard<std::mutex> l(mutex); renderRunning = false; }
        fail(std::string("render thread: ") + e.what());
        return;
    }
    try {
        std::thread(load).detach();
    } catch (const std::exception& e) {
        fail(std::string("load thread: ") + e.what());
    }
}

void surface(ANativeWindow* window, int width, int height) {
    std::lock_guard<std::mutex> l(mutex);
    diag::log("surface %dx%d window=%p", width, height, static_cast<void*>(window));
    if (!renderRunning) {               // startup failed: nothing will ever draw into or release it
        ANativeWindow_release(window);
        return;
    }
    ++surfaceGeneration;
    completeSurfaceRedrawLocked(redrawRequested, "superseded");
    if (window == currentWindow || window == pendingWindow) {
        ANativeWindow_release(window);   // same window: only the size changed
        resized = true;
    } else {
        if (pendingWindow) ANativeWindow_release(pendingWindow);
        pendingWindow = window;
    }
    changed.notify_all();
}

void surfaceGone() {
    std::unique_lock<std::mutex> l(mutex);
    if (!renderRunning || (!currentWindow && !pendingWindow)) return;
    ++surfaceGeneration; // invalidate any in-flight acknowledgement before requesting actual release
    goneRequested = true; goneDone = false;
    changed.notify_all();
    // Android: after surfaceDestroyed returns the surface must not be touched, so this waits for the real release (no
    // give-up timeout). NOT time-bounded overall: image acquire waits at most 1 s, but fence waits and the device-idle wait
    // in teardown have no timeout (a hung GPU would hang here, which is logged every second, rather than use a dead surface).
    for (int seconds = 1; !released.wait_for(l, std::chrono::seconds(1), [] { return goneDone; }); ++seconds)
        diag::log("surfaceGone still waiting for the render thread (%d s)", seconds);
}

std::uint64_t requestSurfaceRedraw() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!renderRunning || goneRequested || (!currentWindow && !pendingWindow)) {
        diag::log("surface redraw skipped: no live render surface");
        return 0;
    }
    const auto ticket = ++redrawRequested;
    dirty = true;
    changed.notify_all();
    diag::log("surface redraw requested ticket=%llu generation=%llu", static_cast<unsigned long long>(ticket),
              static_cast<unsigned long long>(surfaceGeneration));
    return ticket;
}

void awaitSurfaceRedraw(std::uint64_t ticket) {
    std::unique_lock<std::mutex> lock(mutex);
    surfaceRedrawn.wait(lock, [&] { return redrawCompleted >= ticket; });
}

std::string status() {
    std::lock_guard<std::mutex> l(mutex);
    return publishedStatus;
}

// Purpose: event-driven JNI status delivery. Invocation: NativeCore's single process-owned background waiter.
// Contract: releases mutex while waiting; no timeout, Activity reference or rendering work. Pause suppresses delivery;
// resume wakes the predicate and replays the latest different snapshot. The existing status() remains a nonblocking read.
// Verification: Actions lifecycle scenarios and tour; no UI-thread caller may invoke this blocking API.
std::string awaitStatus(const std::string& previous) {
    std::unique_lock<std::mutex> l(mutex);
    statusChanged.wait(l, [&] { return resumed && publishedStatus != previous; });
    return publishedStatus;
}

// Purpose: Android onTrimMemory -> render thread (memory list item 2). Invocation: UI thread via JNI; only records the
// highest pending level and wakes the render loop, no GPU or cache work on the caller.
void trimMemory(int level) {
    {
        std::lock_guard<std::mutex> l(mutex);
        trimRequest = std::max(trimRequest, level);
    }
    changed.notify_all();
    diag::log("memory trim requested level=%d", level);
}

void setResumed(bool value) {
    std::uint64_t seq;
    {
        std::lock_guard<std::mutex> l(mutex);
        resumed = value;
        if(!value)for(auto& [id,e]:store)e.waiting=false;
        if (value) dirty = true;   // wake a retained surface after an indefinite background wait
        seq = ++traceSeq;   // same lock as admit(): the log order of lifecycle vs admissions is exact
    }
    changed.notify_all();
    statusChanged.notify_one();
    diag::log("lifecycle resumed=%d seq=%llu", value ? 1 : 0, static_cast<unsigned long long>(seq));
}

void textRasterReady(){
    {std::lock_guard<std::mutex> guard(mutex);dirty=true;}
    changed.notify_all();
}

// Called on ConnectivityManager's callback thread, possibly often (capability updates); logs the first 20 only.
// Raw pointers from the map surface's touch listener (UI thread). The camera moves here; the render thread draws.
// Logged: start and end of each gesture with the resulting camera (CI scenario 3 reads these).
void touch(int action, int count, const int* ids, const float* xs, const float* ys) {
    static int events = 0;
    static int maxPointers = 0;
    const bool moved = camera.touch(action, count, ids, xs, ys);
    touching.store(action != 1 && action != 3);   // ACTION_UP / ACTION_CANCEL end the gesture
    if (action == 0) { events = 0; maxPointers = 0; diag::log("gesture start"); }
    ++events;
    maxPointers = std::max(maxPointers, count);
    // The final UP/CANCEL is a real state change even when its coordinates equal the last MOVE: publish the settled
    // frame/status once rather than relying on an idle render heartbeat to notice that the gesture ended.
    if (moved || action == 1 || action == 3) {
        { std::lock_guard<std::mutex> l(mutex); dirty = true; }
        changed.notify_all();
    }
    if (action == 1 || action == 3) {
        const CameraState c = camera.snapshot();
        diag::log("gesture end events=%d pointers max=%d camera zoom=%.3f centre=%.7f,%.7f data z=%d", events, maxPointers, c.zoom,
                  c.cx, c.cy, selectorLevel(c.zoom) - 1);
    }
}

void networkChanged() {
    std::uint64_t epoch;
    {
        std::lock_guard<std::mutex> l(mutex);
        epoch = ++networkEpoch;
    }
    changed.notify_all();
    if (epoch <= 20) diag::log("network: default network usable (event %llu)", static_cast<unsigned long long>(epoch));
}
void setMarkingsVisible(bool visible) {
    if(markingsVisible.exchange(visible)==visible)return;
    {std::lock_guard<std::mutex> lock(mutex);dirty=true;}
    diag::log("map markings visible=%d",visible?1:0);
    changed.notify_all();
}
void setOblique(bool enabled) {
    if(!camera.setOblique(enabled))return;
    {std::lock_guard<std::mutex> lock(mutex);dirty=true;}
    diag::log("map oblique enabled=%d",enabled?1:0);changed.notify_all();
}
}  // namespace iosmaps::core
