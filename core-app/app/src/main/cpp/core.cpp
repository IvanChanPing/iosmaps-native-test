// core.cpp — see core.hpp.
#include "core.hpp"
#include "apple_tiles.hpp"
#include "diag.hpp"
#include "net.hpp"
#include "scene.hpp"
#include "vk_renderer.hpp"
#include "vmp4.hpp"
#include <algorithm>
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
constexpr int TILE_Z = 14, TILE_X = 4823, TILE_Y = 6158;   // first tile: Hudson River + west Manhattan (W 50s-60s)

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
std::shared_ptr<const SceneGeometry> scene;   // built scene waiting for the render thread (it takes and clears it)
bool sceneChanged = false;
// Charter rule 1: the cache keeps RAW tile bytes; decoded CPU geometry lives only until the renderer has uploaded it.
// A new surface asks for the scene again (sceneWanted) and the load thread rebuilds it from these bytes.
std::shared_ptr<const std::vector<std::uint8_t>> rawTile;
bool sceneWanted = false;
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

// Decodes the raw tile and builds the draw-ready scene (load thread only). The decoded tile is freed on return; the scene
// lives until the renderer has uploaded it (vk_renderer frees it there and logs the CPU bytes still held, which must be 0).
std::shared_ptr<const SceneGeometry> buildScene(const std::vector<std::uint8_t>& raw, const char* why) {
    const auto d0 = Clock::now();
    const auto tile = decodeVectorTile(raw.data(), raw.size(), TILE_Z);
    const double decodeMs = msSince(d0);
    const auto s0 = Clock::now();
    auto built = std::make_shared<SceneGeometry>(buildFirstTileScene(tile));
    const double sceneMs = msSince(s0);
    diag::log("decode ms=%.1f lines shapes=%zu points=%zu features=%zu polygons shapes=%zu points=%zu features=%zu (%s)",
              decodeMs, tile.lines.shapes.size(), tile.lines.xy.size() / 2, tile.lines.attrs.size() - 1,
              tile.polygons.shapes.size(), tile.polygons.xy.size() / 2, tile.polygons.attrs.size() - 1, why);
    diag::log("scene ms=%.1f vertices=%zu batches=%zu rings=%zu segments=%zu raw tile bytes kept=%zu since start ms=%.0f",
              sceneMs, built->vertices.size() / 4, built->batches.size(), built->polygonRings, built->lineSegments,
              raw.size(), msSince(startClock));
    char text[200];
    std::snprintf(text, sizeof text, "decode %.1f ms: %zu lines, %zu polygons; scene %.1f ms, %zu vertices", decodeMs,
                  tile.lines.shapes.size(), tile.polygons.shapes.size(), sceneMs, built->vertices.size() / 4);
    std::lock_guard<std::mutex> l(mutex);
    decodeLine = text;
    return built;
}

void load() {
    try {
        net::Response t;
        for (int round = 1;; ++round) {
            setStage("manifest");
            const auto m = getWithRetry(MANIFEST_URL, {}, "manifest");
            if (m.status != 200) { fail("manifest HTTP " + std::to_string(m.status) + " " + m.error); return; }
            const auto manifest = apple::readManifest(m.body.data(), m.body.size());
            const auto& base = manifest.base;
            diag::log("manifest parsed style=%d version=%s zooms=%d tokenBytes=%zu", base.style, base.version.c_str(),
                      __builtin_popcount(base.zooms), manifest.tokenBytes);
            if (!base.covers(TILE_Z)) diag::log("note: base zoom list lacks z%d; requesting anyway", TILE_Z);
            {
                std::lock_guard<std::mutex> l(mutex);
                loadLine = "manifest " + std::to_string(m.body.size()) + " B in " + std::to_string(static_cast<int>(m.seconds * 1000)) + " ms";
            }
            setStage("tile");
            const auto request = apple::tileRequest(base, TILE_Z, TILE_X, TILE_Y);
            t = getWithRetry(request.url, request.headers, "tile 14/4823/6158 style 1", kTileRefusalsBeforeNewManifest);
            if (t.status == 200) break;
            const bool refused = t.status == 401 || t.status == 403 || t.status == 429 || t.status >= 500;
            if (!refused) { fail("tile HTTP " + std::to_string(t.status) + " " + t.error); return; }
            diag::log("tile refused %d times in a row (last HTTP %ld); fetching a fresh manifest and token (round %d)",
                      kTileRefusalsBeforeNewManifest, t.status, round + 1);
        }
        {
            std::lock_guard<std::mutex> l(mutex);
            tileLine = "tile " + std::to_string(TILE_Z) + "/" + std::to_string(TILE_X) + "/" + std::to_string(TILE_Y) + " " +
                       std::to_string(t.body.size()) + " B in " + std::to_string(static_cast<int>(t.seconds * 1000)) + " ms";
        }
        setStage("decode");
        const auto raw = std::make_shared<const std::vector<std::uint8_t>>(std::move(t.body));
        auto first = buildScene(*raw, "first");
        {
            std::lock_guard<std::mutex> l(mutex);
            rawTile = raw;
            scene = std::move(first); sceneChanged = true; stage = "drawing";
        }
        changed.notify_all();
        // From here this thread only rebuilds the scene from the raw bytes when a new surface needs it (process lifetime).
        for (;;) {
            {
                std::unique_lock<std::mutex> l(mutex);
                changed.wait(l, [] { return sceneWanted; });
                sceneWanted = false;
            }
            auto again = buildScene(*raw, "rebuilt from the raw tile for a new surface");
            {
                std::lock_guard<std::mutex> l(mutex);
                scene = std::move(again); sceneChanged = true;
            }
            changed.notify_all();
        }
    } catch (const std::exception& e) {
        fail(std::string("load: ") + e.what());
    }
}

void renderLoop() {
    std::unique_ptr<VkRenderer> renderer;
    int frames = 0;
    bool redraw = false;
    for (;;) {
        ANativeWindow* newWindow = nullptr;
        ANativeWindow* oldWindow = nullptr;   // replaced window; released after the renderer that used it is gone
        bool takeResize = false, takeGone = false;
        std::shared_ptr<const SceneGeometry> newScene;
        {
            std::unique_lock<std::mutex> l(mutex);
            changed.wait(l, [&] { return pendingWindow || resized || goneRequested || sceneChanged || redraw; });
            newWindow = pendingWindow; pendingWindow = nullptr;
            // Handed over in the same locked step: at every moment the window this thread may use is currentWindow, so
            // surfaceGone() can never see "no window" while a renderer is being built on one.
            if (newWindow) { oldWindow = currentWindow; currentWindow = newWindow; }
            takeResize = resized; resized = false;
            takeGone = goneRequested; goneRequested = false;
            if (sceneChanged) { newScene = std::move(scene); scene.reset(); sceneChanged = false; }   // core keeps no copy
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
            std::lock_guard<std::mutex> l(mutex);
            gpuLine = renderer->describe() + " init " + std::to_string(static_cast<int>(msSince(t0))) + " ms";
            if (!newScene && rawTile) { sceneWanted = true; changed.notify_all(); }   // load thread rebuilds it from raw bytes
            takeResize = false;
            redraw = true;
        }
        if (!renderer) { redraw = false; continue; }
        if (takeResize) {
            std::string error;
            if (!renderer->recreateSwapchain(error)) { fail("swapchain: " + error); renderer.reset(); continue; }
            redraw = true;
        }
        if (newScene) { renderer->setScene(std::move(newScene)); redraw = true; }   // moved: the renderer holds the only reference
        if (!redraw) continue;
        std::string error;
        double cpuMs = 0;
        const auto result = renderer->draw(error, cpuMs);
        redraw = false;
        if (result == VkRenderer::Result::Failed) { fail("draw: " + error); renderer.reset(); continue; }
        if (result == VkRenderer::Result::Retry) { redraw = true; continue; }
        if (result == VkRenderer::Result::Recreate) {
            if (!renderer->recreateSwapchain(error)) { fail("swapchain: " + error); renderer.reset(); continue; }
            redraw = true;
            if (result != VkRenderer::Result::Presented) continue;
        }
        ++frames;
        if (frames <= 3) diag::log("frame %d presented cpu ms=%.2f", frames, cpuMs);
        if (renderer->takeJustPresentedScene()) diag::log("tile frame ms since start=%.0f", msSince(startClock));
        std::lock_guard<std::mutex> l(mutex);
        char text[96];
        std::snprintf(text, sizeof text, "frames %d, last cpu %.2f ms", frames, cpuMs);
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
    }
    std::string pem;
    if (AAsset* a = AAssetManager_open(assets, "cacert.pem", AASSET_MODE_BUFFER)) {
        const auto* data = static_cast<const char*>(AAsset_getBuffer(a));
        if (data) pem.assign(data, static_cast<std::size_t>(AAsset_getLength(a)));
        AAsset_close(a);
    }
    const bool netReady = net::init(pem);
    diag::start(diagUrl, device, buildId);
    diag::log("session start device=%s build=%s caBytes=%zu upload=%s", device.c_str(), buildId.c_str(), net::caBytes(),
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
