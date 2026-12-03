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
 * Contract: one worker/request at a time, including GPU contour preparation before
 * publication; latest viewport replaces unsent work;
 * completed offscreen tiles may cache but never move the camera. UI owns cache.
 * Capacity is 32 decoded tiles for this host; no unbounded queue or cache. Errors
 * retry after10s and surface in status. Close cancels network, worker and callbacks.
 * Verification: source/parse checks only; real Android pan path pending compilation.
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
    private final LruCache<TileKey, NativeMapGeometry> cache = new LruCache<TileKey, NativeMapGeometry>(CACHE_BYTES) {
        @Override protected int sizeOf(TileKey key, NativeMapGeometry value) {
            return (int) Math.min(Integer.MAX_VALUE, Math.max(1, value.byteSize()));
        }
    };
    private final java.util.Set<TileKey> inFlight = new java.util.HashSet<>();
    /** Read by workers: keys the camera still wants (replaced, never mutated, on each update). */
    private volatile java.util.Set<TileKey> wantedSnapshot = java.util.Collections.emptySet();
    private final Map<TileKey, Long> failures = new HashMap<>();
    private Map<TileKey, NativeMapGeometry> pinned = new HashMap<>();
    private List<TileKey> sceneKeys = new ArrayList<>();
    private List<DrawTile> scene = new ArrayList<>();
    private long dataGeneration;
    private long sceneGeneration = -1;
    private List<TileKey> wanted = new ArrayList<>();
    private List<TileKey> visibleWanted = new ArrayList<>();
    private final Listener listener;
    private boolean closed;
    private String revision;
    private final Runnable retry = this::pump;

    public TileStore(AssetManager assets, java.io.File diskCache, Listener listener) {
        this.source = new NativeTileClient(assets);
        this.source.setDiskCache(diskCache);
        this.listener = listener;
    }
    public int levelFor(int desired) { return source.levelFor(desired); }
    /** Purpose: give the idle-only Flyover experiment priority behind all map loads.
     * Invocation: UI-only prewarm callback. Contract: includes border work, retries
     * and missing visible tiles; no worker reads the UI-owned cache or sets.
     * Verification: source caller review; Android scheduling untested. */
    public boolean hasPendingLoads() {
        if (closed || !inFlight.isEmpty()) return true;
        for (TileKey key : visibleWanted) if (get(key) == null) return true;
        return false;
    }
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
     * Verification: shared adapter host checks; Android execution remains pending.
     */
    public List<DrawTile> coverage(List<TileKey> requested) {
        if (!closed && sceneGeneration == dataGeneration && sceneKeys.equals(requested)) return scene;
        Map<TileKey, NativeMapGeometry> resident = new HashMap<>(pinned);
        resident.putAll(cache.snapshot());
        List<DrawTile> draws = new ArrayList<>();
        Map<TileKey, NativeMapGeometry> nextPins = new HashMap<>();
        if (!closed && !resident.isEmpty() && !requested.isEmpty()) {
            List<TileKey> keys = new ArrayList<>(resident.keySet());
            int[] plan = NativeCoverage.plan(requested, keys);
            for (int i = 0; i < plan.length; i += 7) {
                TileKey key = keys.get(plan[i + 1]);
                NativeMapGeometry geometry = resident.get(key);
                draws.add(new DrawTile(plan[i], key, geometry, plan, i));
                nextPins.put(key, geometry);
            }
        }
        pinned = nextPins;
        sceneKeys = new ArrayList<>(requested);
        sceneGeneration = dataGeneration;
        scene = java.util.Collections.unmodifiableList(draws);
        return scene;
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
    public void update(List<TileKey> keys, List<TileKey> visible) {
        wanted = new ArrayList<>(keys);
        wantedSnapshot = java.util.Collections.unmodifiableSet(new java.util.HashSet<>(keys));
        visibleWanted = new ArrayList<>(visible);
        long nowMs = SystemClock.uptimeMillis(); failures.values().removeIf(until -> until <= nowMs);
        pump();
    }
    private void pump() {
        if (closed) return;
        main.removeCallbacks(retry);
        long now = SystemClock.uptimeMillis();
        long wait = Long.MAX_VALUE;
        for (TileKey key : wanted) {
            if (inFlight.size() >= WORKERS) break;
            if (get(key) != null || inFlight.contains(key)) continue;
            long until = failures.getOrDefault(key, 0L);
            if (until > now) { wait = Math.min(wait, until - now); continue; }
            inFlight.add(key);
            boolean visibleAtStart = visibleWanted.contains(key);
            long queued = SystemClock.uptimeMillis();
            worker.execute(() -> {
                NativeMapGeometry geometry = null;
                String error = null;
                boolean skippedTile = false;
                long started = SystemClock.uptimeMillis(), prepared = 0;
                boolean fromDecodedCache = false;
                try {
                    // Permanent decoded cache first (Claude 2026-12-01): no download, no decode, already GPU-packed.
                    geometry = source.readDecoded(key);
                    fromDecodedCache = geometry != null;
                    if (geometry == null) {
                        geometry = source.fetch(key, () -> wantedSnapshot.contains(key));
                        long t = System.nanoTime(); geometry.prepareGpu(); prepared = System.nanoTime() - t;
                    }
                } catch (NativeTileClient.TileSkipped skip) { skippedTile = true; error = "skipped";
                } catch (IOException | RuntimeException failure) {
                    StackTraceElement[] at = failure.getStackTrace();   // DEBUG: class + origin (a null message hid the cause)
                    error = failure + (at.length > 0 ? " @" + at[0] : "");
                }
                NativeMapGeometry result = geometry;
                String failure = error;
                boolean skipped = skippedTile;
                DiagLog.log(String.format(java.util.Locale.US, "done %d/%d/%d %s wait=%dms total=%dms prepMs=%.1f bytes=%d %s",
                        key.z, key.x, key.y, visibleAtStart ? "visible" : "prefetch", started - queued,
                        SystemClock.uptimeMillis() - queued, prepared / 1e6, result == null ? 0 : result.byteSize(),
                        failure == null ? (fromDecodedCache ? "ok decodedCache" : "ok") : skipped ? "SKIP" : "FAIL " + failure));
                main.post(() -> {
                    inFlight.remove(key);
                    if (closed) return;
                    if (result != null) {
                        if (!java.util.Objects.equals(revision, source.revision())) {
                            cache.evictAll(); pinned.clear(); revision = source.revision();
                        }
                        cache.put(key, result);
                        dataGeneration++;
                        failures.remove(key);
                        listener.changed(visibleWanted.contains(key) ? "Native map · drag to pan, pinch to zoom" : null);
                    } else if (!skipped) {
                        failures.put(key, SystemClock.uptimeMillis() + 10000);
                        if (visibleWanted.contains(key)) listener.changed("Tile unavailable: " + failure);
                    }
                    pump();
                });
                if (result != null && !fromDecodedCache) source.writeDecoded(key, result);   // after the hand-off
            });
        }
        if (wait != Long.MAX_VALUE) main.postDelayed(retry, wait);
    }
    public void close() {
        closed = true;
        main.removeCallbacksAndMessages(null);
        source.close(); worker.shutdownNow(); cache.evictAll(); pinned.clear(); wanted.clear(); failures.clear();
        visibleWanted.clear();
        sceneKeys.clear(); scene = java.util.Collections.emptyList(); sceneGeneration = -1;
    }
}
