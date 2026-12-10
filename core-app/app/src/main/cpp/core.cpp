// core.cpp — see core.hpp.
#include "core.hpp"
#include "apple_tiles.hpp"
#include "camera.hpp"
#include "diag.hpp"
#include "net.hpp"
#include "scene.hpp"
#include "style.hpp"
#include "vk_renderer.hpp"
#include "vmp4.hpp"
#include <android/configuration.h>
#include <openssl/sha.h>
#include <algorithm>
#include <array>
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

using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

std::mutex mutex;
std::condition_variable changed, released;
bool started = false;
bool renderRunning = false;   // the render thread exists (guarded by mutex)
// Status (guarded by mutex).
std::string stage = "starting", loadLine, tileLine, decodeLine, gpuLine, frameLine, errorLine;
// Render-thread inputs (guarded by mutex).
ANativeWindow* pendingWindow = nullptr;
ANativeWindow* currentWindow = nullptr;
bool resized = false, goneRequested = false, goneDone = false;
bool dirty = false;   // camera moved or new tile geometry arrived: the render thread draws a frame
float density = 1.f;  // screen pixels per point (AConfiguration dpi / 160), set in start()
Camera camera((START_X + 0.5) / (1 << START_Z), (START_Y + 0.5) / (1 << START_Z), START_ZOOM);   // own mutex

// Slice 3a tile store (guarded by mutex). Charter rule 1: the store keeps RAW tile bytes; decoded CPU geometry exists only
// between a worker's build and the renderer's upload (then freed). A new surface rebuilds GPU geometry from these bytes.
using Raw = std::shared_ptr<const std::vector<std::uint8_t>>;
using TileId = VkRenderer::TileId;
std::shared_ptr<const apple::Manifest> service;          // current manifest (tilesets + auth); replaced on refresh
std::shared_ptr<const style::Sheet> sheet;               // parsed stylesheet
bool manifestRefreshWanted = false;                      // a tile was refused kTileRefusalsBeforeNewManifest times in a row
struct Entry {
    enum class State { Idle, Queued, Fetching, Ready, Failed } state = State::Idle;
    Raw raw;
    bool building = false;           // a worker is decoding + styling it
    std::uint64_t lastWanted = 0;    // render frame number that last needed it
    std::size_t rank = 0;            // position in that frame's centre-first list (fetch priority)
};
std::map<TileId, Entry> store;
struct Job { TileId id; bool fetch; };
std::vector<Job> jobs;
struct Built { TileId id; int styleZoom; std::shared_ptr<const SceneGeometry> geometry; };
std::vector<Built> built;          // geometry waiting for the render thread's upload
std::uint64_t renderFrame = 0;     // render-thread frame counter (store bookkeeping)
Clock::time_point startClock = Clock::now();   // set again in start(); "tile frame ms since start" (charter rule 5)
// OURS (no iOS source for the count): after this many refusals in a row (401/403/429/5xx) the tile request stops reusing
// the same token and the load fetches a fresh manifest, so a revoked token or version cannot keep the map retrying forever.
constexpr int kTileRefusalsBeforeNewManifest = 4;
std::uint64_t networkEpoch = 0;   // bumped by networkChanged(); wakes getWithRetry's back-off (guarded by mutex)
bool resumed = false;             // MainActivity between onResume and onPause; requests only start while true (guarded by mutex)
std::uint64_t traceSeq = 0;       // orders lifecycle changes and request admissions in the log (guarded by mutex)

void setStage(const std::string& s) { std::lock_guard<std::mutex> l(mutex); stage = s; }
void fail(const std::string& what) {
    diag::log("ERROR %s", what.c_str());
    std::lock_guard<std::mutex> l(mutex);
    errorLine = what; stage = "failed";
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
net::Response getWithRetry(const std::string& url, const net::Headers& headers, const char* what, int maxRefusals = 0) {
    net::Response r;
    int refusals = 0;
    for (int attempt = 1;; ++attempt) {
        std::uint64_t epoch;
        { std::lock_guard<std::mutex> l(mutex); epoch = networkEpoch; }
        const std::uint64_t seq = admit(what, attempt);
        diag::log("%s attempt=%d start seq=%llu", what, attempt, static_cast<unsigned long long>(seq));
        r = net::get(url, headers);
        diag::log("%s attempt=%d status=%ld bytes=%zu ms=%.0f %s", what, attempt, r.status, r.body.size(), r.seconds * 1000,
                  r.error.c_str());
        if (r.status == 200) return r;
        const bool refused = r.status == 401 || r.status == 403 || r.status == 429 || r.status >= 500;
        if (refused && maxRefusals > 0 && ++refusals >= maxRefusals) return r;
        if (!refused) refusals = 0;
        const bool transient = (r.status == 0 && r.retryable) || refused;
        if (!transient) return r;
        const int waitS = std::min(15, 1 << std::min(attempt - 1, 4));
        std::unique_lock<std::mutex> l(mutex);
        stage = std::string(what) + ": retry " + std::to_string(attempt) + " (" + r.error.substr(0, 60) + ")";
        changed.wait_for(l, std::chrono::seconds(waitS), [&] { return networkEpoch != epoch; });
    }   // the next admit() holds the request while the activity is paused (foreground only)
}

bool refusedStatus(long status) { return status == 401 || status == 403 || status == 429 || status >= 500; }

const char* layerName(std::uint8_t layer) { return layer == 0 ? "base" : "roads"; }
std::string tileName(const TileId& id) {
    char t[64];
    std::snprintf(t, sizeof t, "%d/%u/%u %s", id.key.z, id.key.x, id.key.y, layerName(id.layer));
    return t;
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
        std::lock_guard<std::mutex> l(mutex);
        sheet = std::move(parsed);
    }
    {
        std::lock_guard<std::mutex> l(mutex);
        service = std::move(manifest);
        manifestRefreshWanted = false;
        // Tiles refused under the old token get another try with the new one.
        for (auto& [id, e] : store) if (e.state == Entry::State::Failed) e.state = Entry::State::Idle;
        stage = "drawing";
        dirty = true;
    }
    changed.notify_all();
    return true;
}

// Decodes one raw tile and styles it (worker thread). Logs decode + style evidence with the tile name on every line, because
// several workers log at the same time (core_style_check.py groups by that name).
std::shared_ptr<const SceneGeometry> buildTile(const TileId& id, const std::vector<std::uint8_t>& raw, const style::Sheet& styles,
                                               int zoom) {
    const std::string name = tileName(id);
    const auto d0 = Clock::now();
    const auto tile = decodeVectorTile(raw.data(), raw.size(), static_cast<unsigned>(id.key.z));
    const double decodeMs = msSince(d0);
    diag::log("decode ms=%.1f tile %s lines shapes=%zu points=%zu features=%zu polygons shapes=%zu points=%zu features=%zu",
              decodeMs, name.c_str(), tile.lines.shapes.size(), tile.lines.xy.size() / 2, tile.lines.attrs.size() - 1,
              tile.polygons.shapes.size(), tile.polygons.xy.size() / 2, tile.polygons.attrs.size() - 1);
    const auto s0 = Clock::now();
    SceneStats stats;
    auto geometry = std::make_shared<SceneGeometry>(id.layer == 0 ? buildAreaTile(tile, styles, zoom, stats)
                                                                  : buildRoadTile(tile, styles, zoom, stats));
    const double sceneMs = msSince(s0);
    if (id.layer == 0) {
        diag::log("style [%s] zoom=%d polygons features=%zu unmatched=%zu invisible=%zu", name.c_str(), zoom, stats.polygonFeatures,
                  stats.polygonUnmatched, stats.polygonInvisible);
        // One line per distinct attribute list with its feature count (a tile can have hundreds of identical ones; one line
        // each flooded the 3000-line upload queue and pushed out the lines that matter). core_style_check.py sums the counts.
        std::map<std::string, std::size_t> unmatchedCounts;
        for (const auto& attrs : stats.unmatchedPolygons) ++unmatchedCounts[attrs];
        for (const auto& [attrs, count] : unmatchedCounts)
            diag::log("style [%s] unmatched polygon attrs=%s count=%zu", name.c_str(), attrs.c_str(), count);
    } else {
        diag::log("style [%s] zoom=%d roads features=%zu unmatched=%zu invisible=%zu", name.c_str(), zoom, stats.roadFeatures,
                  stats.roadUnmatched, stats.roadInvisible);
        for (const auto& line : stats.roadClasses) diag::log("style [%s] road %s", name.c_str(), line.c_str());
    }
    diag::log("tile scene [%s] ms=%.1f vertices=%zu batches=%zu rings=%zu segments=%zu raw bytes=%zu", name.c_str(), sceneMs,
              geometry->vertices.size() / 4, geometry->batches.size(), geometry->polygonRings, geometry->lineSegments, raw.size());
    return geometry;
}

// Fetch / build worker (kFetchThreads of them). Takes the job of the best-ranked tile that the latest frame still wants;
// jobs for tiles no frame wants any more are dropped (the tile goes back to Idle and is queued again if wanted later).
void worker() {
    for (;;) {
        Job job;
        std::shared_ptr<const apple::Manifest> svc;
        std::shared_ptr<const style::Sheet> styles;
        Raw raw;
        {
            std::unique_lock<std::mutex> l(mutex);
            changed.wait(l, [] { return !jobs.empty() && service && sheet && !manifestRefreshWanted; });
            std::size_t best = jobs.size();
            for (std::size_t i = 0; i < jobs.size(); ++i) {
                Entry& e = store[jobs[i].id];
                if (e.lastWanted + 2 < renderFrame) {   // stale: not wanted by the last two frames
                    if (jobs[i].fetch) e.state = Entry::State::Idle; else e.building = false;
                    jobs[i] = jobs.back(); jobs.pop_back(); --i;
                    continue;
                }
                if (best == jobs.size() || e.rank < store[jobs[best].id].rank) best = i;
            }
            if (best == jobs.size()) continue;
            job = jobs[best];
            jobs[best] = jobs.back(); jobs.pop_back();
            Entry& e = store[job.id];
            if (job.fetch) e.state = Entry::State::Fetching;
            svc = service; styles = sheet; raw = e.raw;
        }
        try {
            if (job.fetch) {
                const apple::Tileset& set = job.id.layer == 0 ? svc->base : svc->roads;
                const auto request = apple::tileRequest(set, job.id.key.z, static_cast<int>(job.id.key.x), static_cast<int>(job.id.key.y));
                char what[64];
                std::snprintf(what, sizeof what, "tile %d/%u/%u style %d", job.id.key.z, job.id.key.x, job.id.key.y, set.style);
                auto r = getWithRetry(request.url, request.headers, what, kTileRefusalsBeforeNewManifest);
                std::unique_lock<std::mutex> l(mutex);
                Entry& e = store[job.id];
                if (r.status == 200) {
                    raw = std::make_shared<const std::vector<std::uint8_t>>(std::move(r.body));
                    e.raw = raw; e.state = Entry::State::Ready; e.building = true;
                    tileLine = std::string("last tile ") + what + " " + std::to_string(raw->size()) + " B";
                } else if (refusedStatus(r.status)) {
                    e.state = Entry::State::Idle;   // tried again with a fresh manifest and token
                    manifestRefreshWanted = true;
                    l.unlock();
                    diag::log("tile refused %d times in a row (last HTTP %ld); fetching a fresh manifest and token",
                              kTileRefusalsBeforeNewManifest, r.status);
                    changed.notify_all();
                    continue;
                } else {
                    e.state = Entry::State::Failed;
                    l.unlock();
                    diag::log("tile %s failed HTTP %ld %s", tileName(job.id).c_str(), r.status, r.error.c_str());
                    continue;
                }
            }
            if (!raw) { std::lock_guard<std::mutex> l(mutex); store[job.id].building = false; continue; }
            const int zoom = styleZoom(camera.snapshot().zoom);
            auto geometry = buildTile(job.id, *raw, *styles, zoom);
            {
                std::lock_guard<std::mutex> l(mutex);
                store[job.id].building = false;
                built.push_back({job.id, zoom, std::move(geometry)});
                dirty = true;
            }
            changed.notify_all();
        } catch (const std::exception& e) {
            diag::log("ERROR tile %s: %s", tileName(job.id).c_str(), e.what());
            std::lock_guard<std::mutex> l(mutex);
            Entry& entry = store[job.id];
            entry.building = false;
            entry.state = Entry::State::Failed;
        }
    }
}

void load() {
    try {
        std::array<std::uint8_t, SHA_DIGEST_LENGTH> sheetDigest{};   // digest of the parsed sheet owned by this load
        if (!refreshService(sheetDigest)) return;
        for (int i = 0; i < kFetchThreads; ++i) std::thread(worker).detach();
        diag::log("tile workers started count=%d", kFetchThreads);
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

// What the render thread draws for one layer: every wanted tile it has on the GPU; for a missing one, iOS's fallback
// (md::TileAdjustmentHelpers::getFallbackDataForTile): the nearest ancestor up to 2 levels up (not below z6), drawn only
// inside the missing tile, else the descendants down to 3 levels that are on the GPU. Charter rule 2: the only mechanism.
void addLayerItems(std::uint8_t layer, const std::vector<TileKey>& wanted, const CameraState& cam, const VkRenderer& renderer,
                   std::vector<VkRenderer::DrawItem>& fallback, std::vector<VkRenderer::DrawItem>& items, std::size_t& fallbackCount) {
    const auto item = [&](const TileKey& key, bool clip, const TileKey& clipKey) {
        VkRenderer::DrawItem it{};
        it.id = {layer, key};
        tileTransform(cam, key, it.transform);
        it.clip = clip;
        tileScreenRect(cam, clipKey, it.rect);
        return it;
    };
    for (const auto& key : wanted) {
        if (renderer.tileStyleZoom({layer, key}) >= 0) { items.push_back(item(key, false, key)); continue; }
        bool covered = false;
        TileKey up = key;
        for (int i = 0; i < 2 && up.z > 6 && !covered; ++i) {
            up = up.parent();
            if (renderer.tileStyleZoom({layer, up}) >= 0) { fallback.push_back(item(up, true, key)); covered = true; ++fallbackCount; }
        }
        for (int depth = 1; depth <= 3 && !covered; ++depth) {
            const std::uint32_t n = 1u << depth;
            bool any = false;
            for (std::uint32_t dy = 0; dy < n; ++dy)
                for (std::uint32_t dx = 0; dx < n; ++dx) {
                    const TileKey child{key.z + depth, (key.x << depth) + dx, (key.y << depth) + dy};
                    if (renderer.tileStyleZoom({layer, child}) >= 0) { fallback.push_back(item(child, false, child)); any = true; }
                }
            if (any) { covered = true; ++fallbackCount; }
        }
    }
}

void renderLoop() {
    std::unique_ptr<VkRenderer> renderer;
    int frames = 0;
    bool redraw = false;
    // Per-second frame statistics (charter rule 4 / plan: frame time logged on the emulator and the phone).
    std::vector<double> secondCpu;
    std::size_t secondFallback = 0;
    auto secondStart = Clock::now();
    bool loggedFirstTileFrame = false;
    for (;;) {
        ANativeWindow* newWindow = nullptr;
        ANativeWindow* oldWindow = nullptr;   // replaced window; released after the renderer that used it is gone
        bool takeResize = false, takeGone = false;
        std::vector<Built> uploads;
        {
            std::unique_lock<std::mutex> l(mutex);
            changed.wait(l, [&] { return pendingWindow || resized || goneRequested || dirty || redraw; });
            newWindow = pendingWindow; pendingWindow = nullptr;
            // Handed over in the same locked step: at every moment the window this thread may use is currentWindow, so
            // surfaceGone() can never see "no window" while a renderer is being built on one.
            if (newWindow) { oldWindow = currentWindow; currentWindow = newWindow; }
            takeResize = resized; resized = false;
            takeGone = goneRequested; goneRequested = false;
            dirty = false;
            uploads.swap(built);   // geometry moves to this thread; the store keeps only raw bytes
        }
        if (takeGone) {
            renderer.reset();
            if (oldWindow) ANativeWindow_release(oldWindow);
            std::lock_guard<std::mutex> l(mutex);
            if (currentWindow) ANativeWindow_release(currentWindow);
            currentWindow = nullptr;
            goneDone = true;
            released.notify_all();
            diag::log("render surface released");
            redraw = false;
            continue;
        }
        if (newWindow) {
            renderer.reset();
            if (oldWindow) ANativeWindow_release(oldWindow);
            auto r = std::make_unique<VkRenderer>(newWindow);
            std::string error;
            const auto t0 = Clock::now();
            if (!r->init(error)) { fail("vulkan: " + error); continue; }
            renderer = std::move(r);
            renderer->setDensity(density);
            std::lock_guard<std::mutex> l(mutex);
            gpuLine = renderer->describe() + " init " + std::to_string(static_cast<int>(msSince(t0))) + " ms";
            takeResize = false;
            redraw = true;
        }
        if (!renderer) { redraw = false; continue; }   // no surface: built geometry is dropped (rebuilt from raw bytes later)
        if (takeResize) {
            std::string error;
            if (!renderer->recreateSwapchain(error)) { fail("swapchain: " + error); renderer.reset(); continue; }
            redraw = true;
        }
        std::string error;
        bool uploadFailed = false;
        for (auto& b : uploads) {
            if (!renderer->uploadTile(b.id, b.styleZoom, std::move(b.geometry), error)) { uploadFailed = true; break; }
        }
        if (uploadFailed) { fail("upload: " + error); renderer.reset(); continue; }
        uploads.clear();

        // Plan the frame: camera -> data tiles -> each layer's resource tiles -> store requests -> draw items.
        camera.setViewport(renderer->logicalWidth(), renderer->logicalHeight(), density);
        const CameraState cam = camera.snapshot();
        const int targetZoom = styleZoom(cam.zoom);
        const auto data = dataTiles(cam);
        std::vector<TileKey> wanted[2];
        std::shared_ptr<const apple::Manifest> svc;
        { std::lock_guard<std::mutex> l(mutex); svc = service; }
        if (svc) {
            for (std::uint8_t layer = 0; layer < 2; ++layer) {
                const apple::Tileset& set = layer == 0 ? svc->base : svc->roads;
                for (const auto& k : data) {
                    int rz; std::uint32_t rx, ry;
                    if (!apple::resourceTile(set, k.z, k.x, k.y, rz, rx, ry)) continue;
                    const TileKey r{rz, rx, ry};
                    if (std::find(wanted[layer].begin(), wanted[layer].end(), r) == wanted[layer].end()) wanted[layer].push_back(r);
                }
            }
        }
        std::size_t pending = 0;
        {
            std::lock_guard<std::mutex> l(mutex);
            ++renderFrame;
            bool queued = false;
            for (std::uint8_t layer = 0; layer < 2; ++layer)
                for (std::size_t i = 0; i < wanted[layer].size(); ++i) {
                    const TileId id{layer, wanted[layer][i]};
                    Entry& e = store[id];
                    e.lastWanted = renderFrame;
                    e.rank = i;
                    if (e.state == Entry::State::Idle) { e.state = Entry::State::Queued; jobs.push_back({id, true}); queued = true; }
                    else if (e.state == Entry::State::Ready && !e.building && renderer->tileStyleZoom(id) != targetZoom) {
                        e.building = true; jobs.push_back({id, false}); queued = true;   // first upload, new style zoom, new surface
                    }
                    if (e.state == Entry::State::Queued || e.state == Entry::State::Fetching || e.building) ++pending;
                }
            // Raw-byte store bound: drop the least recently wanted entries that no frame needs and no worker touches.
            if (store.size() > kRawStoreLimit) {
                std::vector<std::pair<std::uint64_t, TileId>> idle;
                for (const auto& [id, e] : store)
                    if (e.lastWanted + 2 < renderFrame && e.state != Entry::State::Fetching && e.state != Entry::State::Queued && !e.building)
                        idle.push_back({e.lastWanted, id});
                std::sort(idle.begin(), idle.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
                for (std::size_t i = 0; i < idle.size() && store.size() > kRawStoreLimit; ++i) store.erase(idle[i].second);
            }
            if (queued) changed.notify_all();
        }
        std::vector<VkRenderer::DrawItem> fallback, items;
        std::size_t fallbackCount = 0;
        for (std::uint8_t layer = 0; layer < 2; ++layer)
            addLayerItems(layer, wanted[layer], cam, *renderer, fallback, items, fallbackCount);
        fallback.insert(fallback.end(), items.begin(), items.end());   // fallbacks first, real tiles over them
        const std::size_t keep = 2 * static_cast<std::size_t>((9 + cam.widthPx / 512) * (9 + cam.heightPx / 512));
        renderer->evict(keep);

        double cpuMs = 0;
        VkRenderer::FrameStats stats;
        const auto result = renderer->drawTiles(fallback, 0xFFF9F5EDu, error, cpuMs, stats);
        redraw = pending > 0;   // keep drawing while tiles are on their way (their arrival also wakes this thread)
        if (result == VkRenderer::Result::Failed) { fail("draw: " + error); renderer.reset(); continue; }
        if (result == VkRenderer::Result::Retry) { redraw = true; continue; }
        if (result == VkRenderer::Result::Recreate) {
            if (!renderer->recreateSwapchain(error)) { fail("swapchain: " + error); renderer.reset(); continue; }
            redraw = true;
            continue;
        }
        ++frames;
        secondCpu.push_back(cpuMs);
        secondFallback += fallbackCount;
        if (frames <= 3) diag::log("frame %d presented cpu ms=%.2f tiles=%zu", frames, cpuMs, stats.tiles);
        if (renderer->takeJustPresentedScene() && !loggedFirstTileFrame) {
            loggedFirstTileFrame = true;
            diag::log("tile frame ms since start=%.0f", msSince(startClock));
        }
        if (Clock::now() - secondStart >= std::chrono::seconds(1)) {
            std::sort(secondCpu.begin(), secondCpu.end());
            diag::log("frames n=%zu cpu ms p50=%.2f max=%.2f zoom=%.2f data z=%d wanted base=%zu roads=%zu drawn=%zu fallback=%zu "
                      "gpu tiles=%zu pending=%zu", secondCpu.size(), secondCpu[secondCpu.size() / 2], secondCpu.back(), cam.zoom,
                      data.empty() ? -1 : data[0].z, wanted[0].size(), wanted[1].size(), stats.tiles, secondFallback,
                      renderer->tileCount(), pending);
            secondCpu.clear();
            secondFallback = 0;
            secondStart = Clock::now();
        }
        std::lock_guard<std::mutex> l(mutex);
        char text[160];
        std::snprintf(text, sizeof text, "zoom %.2f, data z%d, tiles %zu (+%zu pending), last cpu %.2f ms", cam.zoom,
                      data.empty() ? -1 : data[0].z, stats.tiles, pending, cpuMs);
        frameLine = text;
    }
}
}  // namespace

void start(AAssetManager* assets, const std::string& device, const std::string& diagUrl, const std::string& buildId) {
    {
        std::lock_guard<std::mutex> l(mutex);
        if (started) return;
        started = true;
        startClock = Clock::now();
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
    goneRequested = true; goneDone = false;
    changed.notify_all();
    // Android: after surfaceDestroyed returns the surface must not be touched, so this waits for the real release (no
    // give-up timeout). NOT time-bounded overall: image acquire waits at most 1 s, but fence waits and the device-idle wait
    // in teardown have no timeout (a hung GPU would hang here, which is logged every second, rather than use a dead surface).
    for (int seconds = 1; !released.wait_for(l, std::chrono::seconds(1), [] { return goneDone; }); ++seconds)
        diag::log("surfaceGone still waiting for the render thread (%d s)", seconds);
}

std::string status() {
    std::lock_guard<std::mutex> l(mutex);
    std::string s = "iOS Maps Core — " + stage;
    for (const auto* line : {&loadLine, &tileLine, &decodeLine, &gpuLine, &frameLine, &errorLine})
        if (!line->empty()) s += "\n" + *line;
    return s;
}

void setResumed(bool value) {
    std::uint64_t seq;
    {
        std::lock_guard<std::mutex> l(mutex);
        resumed = value;
        seq = ++traceSeq;   // same lock as admit(): the log order of lifecycle vs admissions is exact
    }
    changed.notify_all();
    diag::log("lifecycle resumed=%d seq=%llu", value ? 1 : 0, static_cast<unsigned long long>(seq));
}

// Called on ConnectivityManager's callback thread, possibly often (capability updates); logs the first 20 only.
// Raw pointers from the map surface's touch listener (UI thread). The camera moves here; the render thread draws.
// Logged: start and end of each gesture with the resulting camera (CI scenario 3 reads these).
void touch(int action, int count, const int* ids, const float* xs, const float* ys) {
    static int events = 0;
    static int maxPointers = 0;
    const bool moved = camera.touch(action, count, ids, xs, ys);
    if (action == 0) { events = 0; maxPointers = 0; diag::log("gesture start"); }
    ++events;
    maxPointers = std::max(maxPointers, count);
    if (moved) {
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
}  // namespace iosmaps::core
