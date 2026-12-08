package com.iosmaps.renderer.demo;

import android.content.res.AssetManager;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.LruCache;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** Purpose: coalesce camera-driven native tile requests and reuse decoded tiles.
 * Invocation: NativeMapView updates visible keys on UI thread after camera/size changes.
 * Contract: six base workers prepare geometry before publication; one independent
 * name worker enriches immutable resident tiles. Latest viewport replaces unsent work
 * and cancels unwanted network calls. UI owns bounded caches, pins and retry state.
 * Failed names never suppress base publication or disk persistence. Base/name retries
 * use bounded backoff; close cancels both stages, transports and callbacks.
 * Verification: source/parser and host data checks; Android pan/recovery remains pending.
 */
// Parallel loader (Claude 2026-12-01, MapLibre-style): up to WORKERS tiles load at once, in the caller's
// priority order (visible centre-first, then the zoomed-out prefetch level, then the border). Only free
// worker slots take new keys, so a camera move replaces everything not yet started. The decoded cache is
// sized in bytes (CACHE_BYTES) instead of 32 tiles. Box measurement with real Apple tiles, 20 keys:
// one-at-a-time 4.03 s to fill vs 6 workers 0.18 s (iosmaps-perf/loadbench.py). Device timing: DiagLog.
public final class TileStore {
    public interface Listener { void changed(String status); }
    private static final int WORKERS = 6;
    /** Keys a caller may request at once (visible + prefetch + border); was the 32-tile cache size. */
    private static final int MAX_REQUEST_KEYS = 96;
    private static final int CACHE_BYTES = (int) Math.min(160L << 20, Runtime.getRuntime().maxMemory() / 4);
    private final NativeTileClient source;
    private final ExecutorService worker = Executors.newFixedThreadPool(WORKERS, runnable -> {
        // Background priority (Claude 2026-12-01): 6 decoders must not take CPU from touch handling and drawing.
        Thread thread = new Thread(() -> {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND);
            runnable.run();
        }, "tile-worker");
        thread.setDaemon(true);
        return thread;
    });
    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService placeWorker = Executors.newSingleThreadExecutor(runnable -> {
        Thread thread = new Thread(() -> {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND);
            runnable.run();
        }, "tile-places");
        thread.setDaemon(true);
        return thread;
    });
    private final LruCache<TileKey, NativeMapGeometry> cache = new LruCache<TileKey, NativeMapGeometry>(CACHE_BYTES) {
        @Override protected int sizeOf(TileKey key, NativeMapGeometry value) {
            return (int) Math.min(Integer.MAX_VALUE, Math.max(1, value.byteSize()));
        }
        @Override protected void entryRemoved(boolean evicted, TileKey key, NativeMapGeometry oldValue,
                NativeMapGeometry newValue) {
            if (evicted && !closed) {
                diagnosticEvicted.put(key, SystemClock.uptimeMillis());
                if (diagnosticEvicted.size() > MAX_REQUEST_KEYS)
                    diagnosticEvicted.remove(diagnosticEvicted.keySet().iterator().next());
                if (diagnosticSamples++ < 32) DiagLog.log("cacheEvictDiag v=1 key=" + key.z + "/" + key.x + "/" + key.y
                        + " wanted=" + wantedSnapshot.contains(key) + " visible=" + visibleSnapshot.contains(key)
                        + " pinned=" + pinned.containsKey(key) + " bytes=" + oldValue.byteSize());
            }
        }
    };
    // Purpose: observe actual LruCache eviction/re-admission, not infer it from disk hits.
    // Invocation: UI-owned cache callback and pump. Contract: 96 key/timestamp pairs, 32 detail samples;
    // platform counters are cumulative and sampled at most once per second. No geometry retained.
    // Verification: source-only analysis; actual phone eviction chronology remains to capture.
    private final java.util.LinkedHashMap<TileKey, Long> diagnosticEvicted = new java.util.LinkedHashMap<>();
    private long diagnosticWindow, diagnosticReloads, diagnosticSamples;
    /** UI thread: running average decoded tile size for not-yet-loaded keys in the pump budget. */
    private long typicalTileBytes = 3L << 20;
    private final TileAdmission admission = new TileAdmission();
    private final java.util.Set<TileKey> inFlight = new java.util.HashSet<>();
    /** Read by workers: keys the camera still wants (replaced, never mutated, on each update). */
    private volatile java.util.Set<TileKey> wantedSnapshot = java.util.Collections.emptySet();
    private final Map<TileKey, TileRetryPolicy> failures = new HashMap<>();
    private final Map<TileKey, TileRetryPolicy> placeFailures = new HashMap<>();
    private volatile java.util.Set<TileKey> visibleSnapshot = java.util.Collections.emptySet();
    private boolean placeInFlight;
    private Map<TileKey, NativeMapGeometry> pinned = new HashMap<>();
    private List<TileKey> sceneKeys = new ArrayList<>();
    private List<DrawTile> scene = new ArrayList<>();
    private long dataGeneration;
    private long sceneGeneration = -1;
    private long desiredGeneration;
    private Object desiredTarget;
    private SceneDemand sceneDemand;
    /** Purpose: carry ideal membership through the unchanged coverage -> Tile -> Scene caller.
     * Invocation: coverage publishes on UI; each newly placed renderer Tile captures that snapshot.
     * Contract: thread-local handoff only, never read mutable TileStore state on GL. Reused Tile arrays
     * retain their own snapshot, even if another viewport publishes on the same UI thread. Missing
     * exact data stays null; optional names, prefetch and border requests do not extend the barrier.
     * Verification: host parse/source checks; gesture/runtime presentation requires device testing. */
    private static final ThreadLocal<SceneDemand> sceneHandoff = new ThreadLocal<>();
    static SceneDemand currentSceneDemand() { return sceneHandoff.get(); }
    /** Purpose: immutable ideal-visible membership and exact-data availability for one camera target.
     * Invocation: coverage after resolving its ordinary draw plan; renderer snapshots this on UI.
     * Contract: target identity spans data/name arrivals; absent or old-revision exact members stay null.
     * No loader/admission/pin changes. Verification: host source/parser checks; device barrier untested. */
    static final class SceneDemand {
        final Object target;
        final long generation;
        final TileKey[] requested;
        final NativeMapGeometry[] exact;
        /** uniformStandIn's choice for this plan: 0 all exact, 1-5 one coarser level, -1 per-tile mix, -2 hook off. */
        final int uniformUp;
        SceneDemand(Object target, long generation, List<TileKey> requested,
                Map<TileKey, NativeMapGeometry> resident, String revision, int uniformUp) {
            this.target = target; this.generation = generation; this.uniformUp = uniformUp;
            this.requested = requested.toArray(new TileKey[0]);
            exact = new NativeMapGeometry[this.requested.length];
            for (int i = 0; i < exact.length; i++) {
                NativeMapGeometry g = resident.get(this.requested[i]);
                if (g != null && (revision == null || revision.equals(g.sourceVersion))) exact[i] = g;
            }
        }
    }
    private List<TileKey> wanted = new ArrayList<>();
    private List<TileKey> visibleWanted = new ArrayList<>();
    private final Listener listener;
    private boolean closed;
    private String revision;
    private final Runnable retry = this::pump;
    // Prefetch hold (Claude 2026-12-04, user: "not make so many requests in the first place"): phone log 05:48 had
    // 471 tile requests in 19 s (up to 70/s) for 41 visible tiles; 73 prefetch tiles downloaded and 69 started tiles
    // were abandoned as the camera moved. Prefetch/border keys now start only after every visible key is loaded and
    // the wanted list has not changed for TESTAPP_PREFETCH_IDLE_MS (live key, default 400; 0 = old behaviour).
    private long lastWantedChange;
    private int prefetchHeld;
    private final Runnable retryPlaces = this::pumpPlaces;

    public TileStore(AssetManager assets, java.io.File diskCache, Listener listener) {
        this.source = new NativeTileClient(assets);
        this.source.setDiskCache(diskCache);
        this.listener = listener;
    }
    public int levelFor(int desired) { return source.levelFor(desired); }
    /** Purpose: share the existing geo-manifest/transport with Satellite.
     * Invocation: NativeMapView creates its raster owner. Contract: TileStore retains close ownership;
     * satellite cancels only its own interest. Verification: lifecycle/caller source review. */
    NativeTileClient satelliteSource() { return source; }
    public NativeMapGeometry get(TileKey key) {
        NativeMapGeometry result = cache.get(key);
        return result != null ? result : pinned.get(key);
    }

    /** Purpose: retain drawable complete tiles across zoom/cache replacement.
     * Invocation: NativeMapView.refreshVisible after request update, UI thread only.
     * Contract: reuse prior scene plus current cache from this revision; replace
     * pins with only selected geometry. Exact then parent, otherwise children;
     * no per-layer publication or network calls. Empty cache skips JNI until loaded.
     * Reuses the immutable plan while requested keys and decoded-data generation
     * match; sub-tile camera motion needs only placement transforms, not JNI/cache copies.
     * Publishes exact visible demand separately from resolved draws. Only changed ideal keys
     * create a target generation; individual data/name arrivals preserve its hold deadline.
     * Verification: shared adapter host checks; Android execution remains pending.
     */
    public List<DrawTile> coverage(List<TileKey> requested) {
        if (!closed && sceneGeneration == dataGeneration && sceneKeys.equals(requested)) {
            sceneHandoff.set(sceneDemand);
            return scene;
        }
        if (sceneDemand == null || !sceneKeys.equals(requested)) {
            desiredTarget = new Object(); desiredGeneration++;
        }
        Map<TileKey, NativeMapGeometry> resident = new HashMap<>(pinned);
        resident.putAll(cache.snapshot());
        List<DrawTile> draws = new ArrayList<>();
        Map<TileKey, NativeMapGeometry> nextPins = new HashMap<>();
        if (!closed && !resident.isEmpty() && !requested.isEmpty()) {
            List<TileKey> keys = new ArrayList<>(resident.keySet());
            List<TileKey> uniform = uniformStandIn(requested, resident);
            if (uniform != null) {
                keys = uniform;   // native fallback then picks exactly this one level (same clip masks as before)
                for (TileKey k : requested) { NativeMapGeometry g = resident.get(k); if (g != null) nextPins.put(k, g); }
            }
            int[] plan = NativeCoverage.plan(requested, keys);
            for (int i = 0; i < plan.length; i += 7) {
                TileKey key = keys.get(plan[i + 1]);
                NativeMapGeometry geometry = resident.get(key);
                draws.add(new DrawTile(plan[i], key, geometry, plan, i));
                nextPins.put(key, geometry);
            }
        }
        if (!closed && memoryPressure < 2) keepAncestors(requested, resident, nextPins);
        if (!closed) keepStandInLevel(requested, resident, nextPins);
        pinned = nextPins;
        sceneKeys = new ArrayList<>(requested);
        sceneGeneration = dataGeneration;
        scene = java.util.Collections.unmodifiableList(draws);
        sceneDemand = new SceneDemand(desiredTarget, desiredGeneration, requested, resident, source.versionKey(),
                closed || resident.isEmpty() || requested.isEmpty() ? -1 : uniformUp);
        sceneHandoff.set(sceneDemand);
        return scene;
    }

    // "All one level or all another" (Claude 2026-12-08, user: "no tiles loading asynchronously"). While any wanted tile
    // is missing, the WHOLE view is drawn from the nearest single coarser level that is fully resident (each wanted key's
    // ancestor `up` levels out), never a per-tile mix of exact tiles, parents and children appearing one by one; the
    // renderer then swaps to the exact cohort in one go (holdOrSwitch). References: GeoJS #1046 A/B layer swap when fully
    // loaded; Cesium Native forbidHoles ("never reveal a part ... missing entirely"); iOS PendingSceneLogic whole-scene swap.
    // No uniform level resident (cold start) -> the previous per-tile fallback. Live hook TESTAPP_UNIFORM_COVER (1/0).
    // Returns the ancestor keys to hand the native selector, or null to use every resident tile. UI thread.
    private int uniformUp = -1;   // last choice for cacheDiag: 0 all exact, 1-5 levels out, -1 none (per-tile fallback)
    private List<TileKey> uniformStandIn(List<TileKey> requested, Map<TileKey, NativeMapGeometry> resident) {
        if (com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_UNIFORM_COVER", 1d) < 0.5) { uniformUp = -2; return null; }
        boolean allExact = true;
        for (TileKey k : requested) if (!resident.containsKey(k)) { allExact = false; break; }
        if (allExact) { uniformUp = 0; return null; }
        for (int up = 1; up <= 5; up++) {
            java.util.LinkedHashSet<TileKey> level = new java.util.LinkedHashSet<>();
            boolean complete = true;
            for (TileKey k : requested) {
                if (k.z - up < 0) { complete = false; break; }
                TileKey ancestor = new TileKey(k.z - up, k.x >> up, k.y >> up);
                if (!resident.containsKey(ancestor)) { complete = false; break; }
                level.add(ancestor);
            }
            if (complete) { uniformUp = up; return new ArrayList<>(level); }
        }
        uniformUp = -1;
        return null;
    }
    static boolean uniformCover() {
        return com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_UNIFORM_COVER", 1d) >= 0.5;
    }

    /** Purpose: immutable source geometry and source-space clip for one draw.
     * Invocation: coverage produces; NativeMapView consumes outside cache lookup.
     * Contract: top-down XYZ clip, strong geometry reference, no shared mutation.
     * Verification: clip coordinates are tested by the native host adapter.
     */
    public static final class DrawTile {
        final int request;
        final TileKey key;
        final NativeMapGeometry geometry;
        final float left, top, right, bottom;
        DrawTile(int request, TileKey key, NativeMapGeometry geometry, int[] plan, int offset) {
            this.request = request; this.key = key; this.geometry = geometry;
            float resolution = plan[offset + 6];
            left = plan[offset + 2] / resolution; top = plan[offset + 3] / resolution;
            right = plan[offset + 4] / resolution; bottom = plan[offset + 5] / resolution;
        }
    }
    // Purpose: expose the existing residency budget to bounded neighbour scheduling.
    // Invocation: NativeMapView plans visible-first requests; no cache-size change.
    // Contract: UI thread; requested prefetch must fit remaining LRU slots.
    // Verification: host request-plan checks; Android timing remains pending.
    public int requestCapacity() { return MAX_REQUEST_KEYS; }

    // Purpose: prioritize visible tiles while preparing nearby content offscreen.
    // Invocation: NativeMapView supplies bounded visible-first keys and visible subset.
    // Contract: latest request lists replace queued work; no speculative tile is drawn.
    // Offscreen arrivals/failures do not trigger visible frames or replace UI status.
    // Verification: caller/parse checks and host plan regression; APK run pending.
    public void update(List<TileKey> keys, List<TileKey> visible) { update(keys, visible, java.util.Collections.emptyList()); }
    // Edge ring at normal priority (Claude 2026-12-08, user: copy Cesium "Forbid Holes"). Cesium Native
    // (TilesetSelection.cpp _visitTileIfNeeded): with forbidHoles a culled sibling is queued at Normal priority, not
    // Preload, so a pan never reveals unloaded ground. Here the one-tile finest-level ring around the view (TileRequestPlan
    // border) is exempt from the idle hold that still delays the coarse prefetch levels; visible tiles stay first in order.
    // With the uniform one-level view this makes pans rarely drop to the coarser stand-in. Hook TESTAPP_RING_NORMAL (1/0).
    private volatile java.util.Set<TileKey> ringSnapshot = java.util.Collections.emptySet();
    private long ringStarted;
    public void update(List<TileKey> keys, List<TileKey> visible, List<TileKey> ring) {
        update(keys, visible, ring, java.util.Collections.emptyList());
    }
    // Stand-in keys (Claude 2026-12-08): the coarse prefetch levels covering the view (z-2, z-4). Like MapLibre's pan
    // tiles they load at normal priority - exempt from the motion idle hold and the low-memory "visible only" hold -
    // so the protected stand-in level (keepStandInLevel) exists before a zoom needs it. Off with TESTAPP_STANDIN_PIN_UP 0.
    private volatile java.util.Set<TileKey> standInSnapshot = java.util.Collections.emptySet();
    // Camera-refresh cost (Claude 2026-12-08, FrameDiag log 6d9ad2d: slowUi update avg 10.1 ms, max 29.7 ms on the UI
    // thread, inside every camera refresh before the frame is published). (a) TESTAPP_PUMP_SKIP_SAME (1): a refresh whose
    // key lists equal the last ones changes nothing here, so it returns before re-planning; completions and the retry
    // timer still pump. (b) TESTAPP_PUMP_DEFER (1): the pump runs as its own main-thread message right after the
    // refresh (coalesced), so publishFrame hands the new camera to the GL thread first. 0 = old behaviour.
    private boolean pumpQueued;
    private final Runnable deferredPump = () -> { pumpQueued = false; pump(); };
    public void update(List<TileKey> keys, List<TileKey> visible, List<TileKey> ring, List<TileKey> standIn) {
        if (com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_PUMP_SKIP_SAME", 1d) >= 0.5
                && keys.equals(wanted) && visible.equals(visibleWanted)
                && ringSnapshot.equals(new java.util.HashSet<>(ring)) && standInSnapshot.equals(new java.util.HashSet<>(standIn))) return;
        standInSnapshot = java.util.Collections.unmodifiableSet(new java.util.HashSet<>(standIn));
        ringSnapshot = java.util.Collections.unmodifiableSet(new java.util.HashSet<>(ring));
        if (!keys.equals(wanted)) lastWantedChange = SystemClock.uptimeMillis();
        wanted = new ArrayList<>(keys);
        wantedSnapshot = java.util.Collections.unmodifiableSet(new java.util.HashSet<>(keys));
        admission.retain(wantedSnapshot);
        visibleWanted = new ArrayList<>(visible);
        visibleSnapshot = java.util.Collections.unmodifiableSet(new java.util.HashSet<>(visible));
        failures.keySet().retainAll(wantedSnapshot);
        reload3dKeys.retainAll(wantedSnapshot);
        placeFailures.keySet().retainAll(visibleSnapshot);
        source.cancelObsolete();
        if (com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_PUMP_DEFER", 1d) >= 0.5) {
            if (!pumpQueued) { pumpQueued = true; main.post(deferredPump); }
        } else pump();
    }
    // Purpose (Claude 2026-12-05, user: "lagged hard and crashed"): one memory budget like MapLibre/Mapbox.
    // Phone log 10:26/14:xx: OutOfMemoryError at the 512 MB heap with the LRU full at 128 MB while visible
    // (pinned) tiles were held OUTSIDE it. Now the LRU shrinks by whatever pinned tiles hold outside it, and
    // when the Java heap itself runs high (70 % / 85 % of max) the LRU drops to 1/2 / 1/4 of its size, prefetch
    // stops and fewer tiles decode at once. Visible tiles always still load. Numbers go to memDiag each second.
    private int memoryPressure;
    // Zoom-out fallback (Claude 2026-12-07, user video 09:18: cream diamonds while zooming out). Phone log session
    // 2c3d0d1: zoomed in, 9-14 visible z14 tiles were pinned OUTSIDE the LRU (142-220 MB), so fitMemoryBudget shrank the
    // LRU to its 8 MB floor and evicted the coarser tiles still wanted (12/1206/1540 evicted at 3.82 s, reloaded 595 ms
    // later when it became visible; holdNoCover 27-81/s, blankRefreshes up to 58/86). Now coarser tiles that are
    // already resident and cover the current view stay pinned as the stand-ins coverage() picks first on zoom-out:
    // nearest ancestors first, at most MAX_ANCESTOR_PINS tiles / ANCESTOR_PIN_BYTES, never under heap pressure 2.
    private static final int MAX_ANCESTOR_PINS = 8;
    private static final long ANCESTOR_PIN_BYTES = 48L << 20;
    private int ancestorPins; private long ancestorPinBytes;
    private void keepAncestors(List<TileKey> requested, Map<TileKey, NativeMapGeometry> resident,
                               Map<TileKey, NativeMapGeometry> pins) {
        int count = 0; long bytes = 0;
        for (int up = 1; up <= 5 && count < MAX_ANCESTOR_PINS; up++) {
            for (TileKey key : requested) {
                if (key.z - up < 0 || count >= MAX_ANCESTOR_PINS) continue;
                TileKey parent = new TileKey(key.z - up, key.x >> up, key.y >> up);
                if (pins.containsKey(parent)) continue;
                NativeMapGeometry geometry = resident.get(parent);
                if (geometry == null) continue;
                long size = Math.max(1, geometry.byteSize());
                if (bytes + size > ANCESTOR_PIN_BYTES) continue;
                pins.put(parent, geometry); count++; bytes += size;
            }
        }
        ancestorPins = count; ancestorPinBytes = bytes;
    }
    // Protected stand-in level (Claude 2026-12-08, user video 00:31: zooming in went near-blank ~1 s because the only
    // complete coarser level was 4 up (cacheDiag uniformUp=4) after memTrim emptied the LRU and the 8-tile ancestor cap
    // filled with 1-up parents). References read 2026-12-08: iOS VectorKit md::World::purge (memory warning ->
    // MapEngine::prune -> purge(0)) trims each layer's geo::MarkedLRUCache only up to its mark, so data the current scene
    // uses survives; MapLibre Native TilePyramid keeps "pan tiles" (prefetchZoomDelta levels out) in its retained set and
    // reduceMemoryUse() only clears the unused cache. Here every requested key's ancestor TESTAPP_STANDIN_PIN_UP levels
    // out (default 2 = iOS getFallbackDataForTile's 2 levels up) stays pinned whatever the heap pressure, so the uniform
    // stand-in is at most that far. A few flat tiles (wanted/16 + edges). 0 = off. Diag: memDiag standInPins/MB.
    private int standInPins; private long standInPinBytes;
    static int standInUp() {
        return (int) Math.max(0, com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_STANDIN_PIN_UP", 2d));
    }
    private void keepStandInLevel(List<TileKey> requested, Map<TileKey, NativeMapGeometry> resident,
                                  Map<TileKey, NativeMapGeometry> pins) {
        int up = standInUp(), count = 0; long bytes = 0;
        if (up > 0) for (TileKey key : requested) {
            if (key.z - up < 0) continue;
            TileKey ancestor = new TileKey(key.z - up, key.x >> up, key.y >> up);
            NativeMapGeometry geometry = resident.get(ancestor);
            if (geometry == null) continue;
            if (pins.put(ancestor, geometry) == null) { count++; bytes += Math.max(1, geometry.byteSize()); }
        }
        standInPins = count; standInPinBytes = bytes;
    }
    private long pinnedOutsideBytes;
    /** Last heap pressure (0/1/2) for the GL thread: at 2 the renderer drops its held/fading old tiles (OOM fix 2026-12-07). */
    private static volatile int pressureLevel;
    static int pressureLevel() { return pressureLevel; }
    // Purpose (Claude 2026-12-07, OOM fix + loading speed): tiles carry their 3D-only layers only while the map is in 3D.
    // Why: Map-mode tiles were 4-25 MB on the Java heap, mostly 3D meshes never drawn there (crash 2 = 14.8 MB terrain
    // mesh). References: iOS VectorKit requests data per layer (LayerDataRequestKey, per-layer budgets in World::purge);
    // MapLibre keeps per-layer buckets. Leaving 3D strips resident tiles (same gpuId, no flat re-upload); entering 3D
    // re-reads only tiles that lack it (pump), keeping the flat tile drawn meanwhile.
    private volatile boolean mode3d;
    public void setMode3d(boolean value) {
        if (closed || value == mode3d) return;
        mode3d = value;
        if (!value) {
            for (Map.Entry<TileKey, NativeMapGeometry> e : cache.snapshot().entrySet())
                if (e.getValue().has3d) cache.put(e.getKey(), e.getValue().without3d());
            for (Map.Entry<TileKey, NativeMapGeometry> e : pinned.entrySet()) e.setValue(e.getValue().without3d());
            dataGeneration++;
        }
        DiagLog.log("memMode v=1 mode3d=" + value);
        pump();
    }
    // Purpose (Claude 2026-12-07, OOM fix): Android memory signal -> drop every decoded tile not on screen.
    // References: MapLibre MapView.onLowMemory -> TilePyramid::reduceMemoryUse (cache.clear); Google Maps SDK docs
    // require forwarding onTrimMemory; iOS didReceiveMemoryWarning -> MapEngine::prune -> World::purge. UI thread.
    // Purpose (Claude 2026-12-07, OOM step 2): MapLibre-style "drop the CPU copy once it is on the GPU" for 3D layers.
    // Why: phone log 1618cba, 3D mode: heap 407-466/512 MB with resident3dMB up to 221 — the terrain meshes and detailed
    // vertices stayed on the Java heap after upload. The GL thread reports (via NativeMapView) when a tile's 3D layers are
    // all on the GPU; the resident copy is swapped for a light copy (same gpuId/token3d). The original object is never
    // mutated, so an in-flight decoded-cache write still saves the full tile. If the GPU later loses them, reload3d marks
    // the key and pump re-reads only the 3D part (disk cache, else network). UI thread only.
    private final java.util.Set<TileKey> reload3dKeys = new java.util.HashSet<>();
    // Idle 3D warm-up (Claude 2026-12-07): Map mode loads tiles flat (no 3D surfaces / finer trees, phone log 025aaef:
    // Java parse 26-373 ms vs 136-858), which made the next switch to 3D re-decode every tile (0.2-1.1 s each, 3D preload
    // timed out with 14 pending). While the flat map is idle and nothing visible is loading, one visible tile at a time
    // is decoded in full and written to the decoded disk cache only (screen untouched), so 3D reads it back fast.
    // Reference: MapLibre/our TESTAPP_PREFETCH_IDLE_MS idle prefetch. Live hook TESTAPP_WARM3D (1 on / 0 off). UI thread.
    private final java.util.Set<TileKey> warmed3d = new java.util.HashSet<>();
    private TileKey warm3dKey;
    // Warm ahead (Claude 2026-12-08, user video 00:31: after tapping 3D, 3dPreload ready=false pending=8 and 12/24 tiles
    // blank). NativeMapView hands the tiles the 3D tilt will show (same per-tile detail rule at the 3D pitch); after the
    // visible ones they are decoded in full into the decoded disk cache too, one at a time while idle, even if not
    // loaded yet. Hook TESTAPP_WARM3D_AHEAD (1/0, read in NativeMapView). Log: warm3d ... ahead.
    private volatile List<TileKey> warm3dAhead = java.util.Collections.emptyList();
    private volatile java.util.Set<TileKey> warm3dAheadSet = java.util.Collections.emptySet();
    public void setWarm3dAhead(List<TileKey> keys) {
        warm3dAhead = new ArrayList<>(keys);
        warm3dAheadSet = java.util.Collections.unmodifiableSet(new java.util.HashSet<>(keys));
    }
    private List<TileKey> warmCandidates() {
        List<TileKey> out = new ArrayList<>(visibleWanted);
        for (TileKey key : warm3dAhead) if (!visibleSnapshot.contains(key)) out.add(key);
        return out;
    }
    private long released3dTiles, released3dBytes, reload3dRequests;
    private TileKey residentKey(NativeMapGeometry g) {
        for (Map.Entry<TileKey, NativeMapGeometry> e : pinned.entrySet())
            if (e.getValue().gpuId == g.gpuId && e.getValue().token3d == g.token3d) return e.getKey();
        for (Map.Entry<TileKey, NativeMapGeometry> e : cache.snapshot().entrySet())
            if (e.getValue().gpuId == g.gpuId && e.getValue().token3d == g.token3d) return e.getKey();
        return null;
    }
    public void release3dCpu(NativeMapGeometry g) {
        if (closed || !mode3d) return;
        TileKey key = residentKey(g);
        if (key == null) return;   // replaced since (newer copy / revision / left 3D): nothing to drop
        NativeMapGeometry cur = pinned.get(key);
        if (cur == null || cur.gpuId != g.gpuId) cur = cache.snapshot().get(key);
        if (cur == null || !cur.has3d || cur.cpu3dReleased) return;
        NativeMapGeometry light = cur.released3dCopy();
        released3dBytes += cur.bytes3d() - light.bytes3d(); released3dTiles++;
        if (pinned.get(key) == cur) pinned.put(key, light);
        if (cache.snapshot().get(key) == cur) cache.put(key, light);
        dataGeneration++;
    }
    public void reload3d(NativeMapGeometry g) {
        if (closed || !mode3d) return;
        TileKey key = residentKey(g);
        if (key == null) return;
        reload3dKeys.add(key); reload3dRequests++;
        pump();
    }
    /** Diagnostics only (once per second): bytes of 3D-only layers held by resident tiles; should be 0 outside 3D mode. */
    private long resident3dBytes() {
        java.util.IdentityHashMap<NativeMapGeometry, Boolean> seen = new java.util.IdentityHashMap<>();
        long total = 0;
        for (NativeMapGeometry g : cache.snapshot().values()) if (seen.put(g, Boolean.TRUE) == null) total += g.bytes3d();
        for (NativeMapGeometry g : pinned.values()) if (seen.put(g, Boolean.TRUE) == null) total += g.bytes3d();
        return total;
    }
    public void trimMemory(int level) {
        if (closed) return;
        long before = cache.size();
        cache.evictAll();
        DiagLog.log("memTrim v=1 level=" + level + " lruFreedMB=" + (before >> 20) + " pinned=" + pinned.size());
    }
    private void fitMemoryBudget() {
        java.util.Map<TileKey, NativeMapGeometry> lru = cache.snapshot();
        long outside = 0;
        for (Map.Entry<TileKey, NativeMapGeometry> e : pinned.entrySet())
            if (!lru.containsKey(e.getKey())) outside += e.getValue().byteSize();
        pinnedOutsideBytes = outside;
        Runtime rt = Runtime.getRuntime();
        long used = rt.totalMemory() - rt.freeMemory(), max = rt.maxMemory();
        memoryPressure = used > max * 0.85 ? 2 : used > max * 0.70 ? 1 : 0;
        pressureLevel = memoryPressure;
        long base = memoryPressure == 2 ? CACHE_BYTES / 4 : memoryPressure == 1 ? CACHE_BYTES / 2 : CACHE_BYTES;
        // Floor (Claude 2026-12-07, loading speed): an 8 MB floor is smaller than one tile, so every tile panned off was
        // evicted at once and reloaded on the way back (reloadAfterEvict 26 in 10 s, phone log 12-07). Keep at least
        // ~6 recently seen tiles (MapLibre keeps a viewport-sized cache) unless the heap is critical.
        long floor = memoryPressure == 2 ? 8L << 20 : Math.max(8L << 20, Math.min(CACHE_BYTES / 2, 6 * typicalTileBytes));
        int target = (int) Math.max(floor, base - outside);
        if (target != cache.maxSize()) cache.resize(target);
    }
    /** Purpose: reserve visible-first decoded bytes without changing LRU recency while planning.
     * Invocation: pump and completed base/name publication, on the UI thread.
     * Contract: known sizes survive eviction while wanted; pending keys reserve their measured
     * size or the existing average. A completion overrides its old resident in this snapshot before
     * weighing replacements. Planning reads one resident snapshot, never disk or workers.
     * Verification: TileAdmissionHostTest covers the recorded variable-size churn and pressure cases. */
    private java.util.Set<TileKey> admittedKeys(TileKey completing, NativeMapGeometry result) {
        Map<TileKey, NativeMapGeometry> resident = new HashMap<>(pinned);
        resident.putAll(cache.snapshot());
        if (result != null) resident.put(completing, result);
        return admission.plan(wanted, visibleSnapshot, cache.maxSize(), typicalTileBytes, key -> {
            NativeMapGeometry geometry = resident.get(key);
            return geometry == null ? 0 : geometry.byteSize();
        });
    }

    /** Purpose: prevent completed speculative work from evicting current coverage or starting a reload loop.
     * Invocation: matching base results and visible name enrichment, on the UI thread.
     * Contract: learn actual bytes before rechecking current demand/budget; reject obsolete or over-budget
     * prefetch without publishing a scene. Visible and already selected fallback results are pinned before
     * LruCache.put can trim them, including a visible tile larger than the current pressure budget.
     * Visual: keep available map coverage while replacement buffers prepare; no fade/style changes.
     * Verification: admission host checks and Java parsing; actual phone blanking remains untested. */
    private boolean publish(TileKey key, NativeMapGeometry result) {
        if (!wantedSnapshot.contains(key)) return false;
        admission.remember(key, result.byteSize());
        if (!visibleSnapshot.contains(key) && (memoryPressure > 0 || !admittedKeys(key, result).contains(key))) return false;
        if (visibleSnapshot.contains(key) || pinned.containsKey(key)) pinned.put(key, result);
        cache.put(key, result);
        dataGeneration++;
        return true;
    }

    /** Purpose: load the admitted visible-first working set without repeatedly estimating evicted tiles.
     * Invocation: camera changes, completion callbacks and existing retry deadlines, on the UI thread.
     * Contract: preserve worker/backoff/idle limits; completed prefetch must pass publish's actual-size gate.
     * Verification: measured-size admission host cases and source parsing; device runtime remains pending. */
    private void pump() {
        if (closed) return;
        fitMemoryBudget();
        long diagnosticNow = SystemClock.uptimeMillis();
        if (diagnosticNow - diagnosticWindow >= 1000) {
            diagnosticWindow = diagnosticNow;
            DiagLog.log("cacheDiag v=1 bytes=" + cache.size() + " maxBytes=" + cache.maxSize()
                    + " hits=" + cache.hitCount() + " misses=" + cache.missCount() + " evictions=" + cache.evictionCount()
                    + " reloadAfterEvict=" + diagnosticReloads + " wanted=" + wanted.size()
                    + " visible=" + visibleWanted.size() + " pinned=" + pinned.size() + " inFlight=" + inFlight.size()
                    + " prefetchHeld=" + prefetchHeld + " uniformUp=" + uniformUp + " ringStarted=" + ringStarted);
            Runtime rt = Runtime.getRuntime();
            DiagLog.log("memDiag v=1 heapUsedMB=" + ((rt.totalMemory() - rt.freeMemory()) >> 20)
                    + " heapMaxMB=" + (rt.maxMemory() >> 20) + " pressure=" + memoryPressure
                    + " lruMB=" + (cache.size() >> 20) + " lruMaxMB=" + (cache.maxSize() >> 20)
                    + " pinned=" + pinned.size() + " pinnedOutsideMB=" + (pinnedOutsideBytes >> 20)
                    + " inFlight=" + inFlight.size() + " mode3d=" + mode3d + " resident3dMB=" + (resident3dBytes() >> 20)
                    + " rel3dTiles=" + released3dTiles + " rel3dMB=" + (released3dBytes >> 20) + " reload3d=" + reload3dRequests
                    + " ancestorPins=" + ancestorPins + " ancestorPinMB=" + (ancestorPinBytes >> 20)
                    + " standInPins=" + standInPins + " standInPinMB=" + (standInPinBytes >> 20)
                    + " warm3dAhead=" + warm3dAhead.size());
            prefetchHeld = 0;
        }
        main.removeCallbacks(retry);
        long now = TileRetryPolicy.now();
        long wait = Long.MAX_VALUE;
        // Reserve the same measured working set before IO and again before completion publication.
        java.util.Set<TileKey> admitted = admittedKeys(null, null);
        long idleMs = (long) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_PREFETCH_IDLE_MS", 400d);
        long sinceChange = SystemClock.uptimeMillis() - lastWantedChange;
        boolean visiblePending = false;
        for (TileKey key : wanted) {
            if (inFlight.size() >= (memoryPressure == 2 ? 2 : WORKERS)) break;
            boolean isVisible = visibleSnapshot.contains(key);
            boolean isStandIn = standInUp() > 0 && standInSnapshot.contains(key);
            if (!isVisible && !isStandIn && memoryPressure > 0) { prefetchHeld++; continue; }   // low memory: visible tiles only
            boolean ringNormal = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_RING_NORMAL", 1d) >= 0.5;
            boolean isRing = ringNormal && ringSnapshot.contains(key);
            if (!isVisible && !isRing && !isStandIn && idleMs > 0 && (visiblePending || sinceChange < idleMs)) {
                // Hold all non-visible keys; a visible completion re-pumps, motion ending is a timed re-pump.
                prefetchHeld++;
                if (!visiblePending) wait = Math.min(wait, idleMs - sinceChange);
                if (ringNormal) continue;   // keep scanning: the edge ring sits after the held coarse prefetch levels
                break;
            }
            if (!admitted.contains(key)) { prefetchHeld++; continue; }
            NativeMapGeometry resident = get(key);
            String expected = source.versionKey();
            boolean currentRevision = resident != null && (expected == null || expected.equals(resident.sourceVersion));
            boolean keep3d = mode3d;
            boolean needs3dReload = keep3d && currentRevision && resident.cpu3dReleased && reload3dKeys.contains(key);
            if (currentRevision && (!keep3d || resident.has3d) && !needs3dReload) continue;
            // 3D mode, flat-only resident tile: add just its 3D layers to it (same gpuId; flat stays drawn meanwhile).
            NativeMapGeometry upgradeBase = currentRevision ? resident : null;
            if (inFlight.contains(key)) { if (isVisible) visiblePending = true; continue; }
            TileRetryPolicy priorFailure = failures.get(key);
            long until = priorFailure == null ? 0 : priorFailure.until;
            if (until > now) { wait = Math.min(wait, until - now); continue; }
            if (isVisible) visiblePending = true;
            if (ringSnapshot.contains(key)) ringStarted++;
            inFlight.add(key);
            Long evictedAt = diagnosticEvicted.remove(key);
            if (evictedAt != null) {
                diagnosticReloads++;
                if (diagnosticSamples++ < 32) DiagLog.log("cacheReloadDiag v=1 key=" + key.z + "/" + key.x + "/" + key.y
                        + " afterMs=" + (SystemClock.uptimeMillis() - evictedAt)
                        + " visible=" + visibleSnapshot.contains(key));
            }
            boolean visibleAtStart = visibleWanted.contains(key);
            long queued = SystemClock.uptimeMillis();
            worker.execute(() -> {
                NativeMapGeometry geometry = null;
                String error = null;
                long serverRetryAfter = 0;
                boolean skippedTile = false;
                long started = SystemClock.uptimeMillis(), prepared = 0;
                boolean fromDecodedCache = false;
                try {
                    // Permanent decoded cache first (Claude 2026-12-01): no download, no decode, already GPU-packed.
                    geometry = source.readDecoded(key, keep3d);
                    if (geometry != null && upgradeBase != null && geometry.has3d) geometry = upgradeBase.with3dFrom(geometry);
                    fromDecodedCache = geometry != null;
                    if (geometry == null) {
                        geometry = source.fetch(key, () -> wantedSnapshot.contains(key), keep3d);
                        long t = System.nanoTime(); geometry.prepareGpu(); prepared = System.nanoTime() - t;
                    }
                } catch (NativeTileClient.TileSkipped skip) { skippedTile = true; error = "skipped";
                } catch (IOException | RuntimeException failure) {
                    if (failure instanceof NativeTileClient.HttpFailure)
                        serverRetryAfter = ((NativeTileClient.HttpFailure) failure).retryAfterMillis;
                    StackTraceElement[] at = failure.getStackTrace();   // DEBUG: class + origin (a null message hid the cause)
                    error = failure + (at.length > 0 ? " @" + at[0] : "");
                }
                NativeMapGeometry result = error == null ? geometry : null;
                String failure = error;
                boolean skipped = skippedTile;
                long retryAfter = serverRetryAfter;
                DiagLog.log(String.format(java.util.Locale.US, "done %d/%d/%d %s wait=%dms total=%dms prepMs=%.1f bytes=%d b3d=%d up3d=%b %s",
                        key.z, key.x, key.y, visibleAtStart ? "visible" : "prefetch", started - queued,
                        SystemClock.uptimeMillis() - queued, prepared / 1e6, result == null ? 0 : result.byteSize(),
                        result == null ? 0 : result.bytes3d(), upgradeBase != null,
                        failure == null ? (fromDecodedCache ? "ok decodedCache" : "ok") : skipped ? "SKIP" : "FAIL " + failure));
                main.post(() -> {
                    inFlight.remove(key);
                    if (closed) return;
                    String current = source.versionKey();
                    boolean matching = result != null && (current == null || current.equals(result.sourceVersion));
                    if (matching) {
                        if (!java.util.Objects.equals(revision, result.sourceVersion)) {
                            // Keep old-revision stand-ins until their own replacements arrive.
                            // pump checks sourceVersion before treating residency as load-complete.
                            revision = result.sourceVersion;
                            admission.clear();
                            placeFailures.clear();
                        }
                        // Not in 3D now: publish the flat-only copy (the full tile still goes to the disk cache below).
                        NativeMapGeometry shown = mode3d ? result : result.without3d();
                        typicalTileBytes = (typicalTileBytes * 7 + shown.byteSize()) / 8;
                        failures.remove(key);
                        if (shown.has3d && !shown.cpu3dReleased) reload3dKeys.remove(key);
                        if (publish(key, shown))
                            listener.changed(visibleWanted.contains(key) ? "Native map · drag to pan, pinch to zoom" : null);
                    } else if (result == null && !skipped && wantedSnapshot.contains(key)) {
                        failures.put(key, new TileRetryPolicy(failures.get(key), TileRetryPolicy.now(), retryAfter));
                        if (visibleWanted.contains(key)) listener.changed("Tile unavailable: " + failure);
                    }
                    pump();
                });
                if (result != null && !fromDecodedCache) source.writeDecoded(key, result);   // after the hand-off
            });
        }
        if (!mode3d && warm3dKey == null && memoryPressure == 0 && inFlight.isEmpty()
                && com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_WARM3D", 1d) >= 0.5) {
            if (idleMs > 0 && sinceChange < idleMs) wait = Math.min(wait, idleMs - sinceChange);
            else for (TileKey key : warmCandidates()) {
                boolean ahead = !visibleSnapshot.contains(key);
                if (warmed3d.contains(key) || (!ahead && get(key) == null)) continue;
                final TileKey warmKey = key;
                final String aheadTag = ahead ? " ahead" : "";
                warm3dKey = warmKey;
                worker.execute(() -> {
                    long started = SystemClock.uptimeMillis();
                    String outcome;
                    try {
                        if (source.hasFullDecoded(warmKey)) outcome = "cached";
                        else {
                            NativeMapGeometry full = source.fetch(warmKey,
                                    () -> wantedSnapshot.contains(warmKey) || warm3dAheadSet.contains(warmKey), true);
                            source.writeDecoded(warmKey, full);
                            outcome = "built";
                        }
                    } catch (NativeTileClient.TileSkipped skipped) { outcome = "skipped";
                    } catch (IOException | RuntimeException failed) { outcome = "fail:" + failed.getClass().getSimpleName(); }
                    String result = outcome;
                    DiagLog.log("warm3d v=1 key=" + warmKey.z + "/" + warmKey.x + "/" + warmKey.y + aheadTag + " " + result
                            + " ms=" + (SystemClock.uptimeMillis() - started));
                    main.post(() -> {
                        warm3dKey = null;
                        if (!"skipped".equals(result)) { if (warmed3d.size() > 4096) warmed3d.clear(); warmed3d.add(warmKey); }
                        if (!closed) pump();
                    });
                });
                break;
            }
        }
        if (wait != Long.MAX_VALUE) main.postDelayed(retry, wait);
        pumpPlaces();
    }

    /** Purpose: schedule optional names independently so a failed shared parent cannot hold map coverage.
     * Invocation: after base/viewport changes and the dedicated retry timer; UI thread only.
     * Contract: one active name job, no queued stale jobs. Worker creates immutable metadata copies;
     * completion must match the captured resident tile, source revision and current visible interest.
     * Geometry remains pinned/drawable on failure. New metadata invalidates coverage identity but
     * preserves prepared paths and GPU IDs. Shared publication pins visible metadata before LRU trimming.
     * Disk persistence belongs only to the base stage.
     * Verification: peer-reviewed cache/renderer ownership; device click-path remains pending. */
    private void pumpPlaces() {
        if (closed) return;
        main.removeCallbacks(retryPlaces);
        if (placeInFlight) return;
        long now = TileRetryPolicy.now(), wait = Long.MAX_VALUE;
        for (TileKey key : visibleWanted) {
            NativeMapGeometry base = get(key);
            if (base == null || base.placeSourcesComplete) continue;
            String expected = source.versionKey();
            if (expected != null && !expected.equals(base.sourceVersion)) continue;
            TileRetryPolicy prior = placeFailures.get(key);
            if (prior != null && prior.until > now) { wait = Math.min(wait, prior.until - now); continue; }
            placeInFlight = true;
            placeWorker.execute(() -> {
                NativeMapGeometry enriched = null;
                boolean skipped = false;
                try { enriched = source.enrichPlaces(key, base, () -> visibleSnapshot.contains(key)); }
                catch (NativeTileClient.TileSkipped cancelled) { skipped = true; }
                catch (IOException | RuntimeException failure) {
                    DiagLog.log("places " + key.z + "/" + key.x + "/" + key.y + " fail=" + failure);
                }
                NativeMapGeometry result = enriched;
                boolean cancelled = skipped;
                main.post(() -> {
                    placeInFlight = false;
                    if (closed) return;
                    if (visibleSnapshot.contains(key) && get(key) == base) {
                        String current = source.versionKey();
                        if (result != null && (current == null || current.equals(result.sourceVersion))) {
                            publish(key, result);
                            if (result.placeSourcesComplete) placeFailures.remove(key);
                            else placeFailures.put(key, new TileRetryPolicy(placeFailures.get(key), TileRetryPolicy.now(), 0));
                            listener.changed(null);
                        } else {
                            // A dataset transition must not spin on an old cached tile or erase its coverage.
                            // The next base request for this key fetches the new revision while the old tile stays pinned.
                            placeFailures.put(key, new TileRetryPolicy(placeFailures.get(key), TileRetryPolicy.now(), 0));
                            if (!cancelled) DiagLog.log("places retry scheduled " + key.z + "/" + key.x + "/" + key.y);
                        }
                    }
                    pump();
                });
            });
            return;
        }
        if (wait != Long.MAX_VALUE) main.postDelayed(retryPlaces, wait);
    }
    /** Purpose/Invocation: close the UI-owned store and its existing workers/callbacks.
     * Contract: clear only this store's active thread-local handoff; published scenes stay immutable.
     * Verification: lifecycle source review and host parsing; Android detach remains untested. */
    public void close() {
        closed = true;
        main.removeCallbacksAndMessages(null);
        wantedSnapshot = java.util.Collections.emptySet(); visibleSnapshot = java.util.Collections.emptySet();
        source.close(); worker.shutdownNow(); placeWorker.shutdownNow();
        cache.evictAll(); pinned.clear(); wanted.clear(); failures.clear(); placeFailures.clear();
        diagnosticEvicted.clear();
        admission.clear();
        visibleWanted.clear();
        if (sceneHandoff.get() == sceneDemand) sceneHandoff.remove();
        sceneDemand = null; desiredTarget = null;
        sceneKeys.clear(); scene = java.util.Collections.emptyList(); sceneGeneration = -1;
    }
}
