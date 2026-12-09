package com.iosmaps.renderer.demo;

import com.iosmaps.renderer.demo.MapScene.Scene;
import com.iosmaps.renderer.demo.MapScene.Tile;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;

/** Purpose: Build 2 Step 6a — plan the full ordered FLAT map for the Vulkan map pass (native VulkanMapPass)
 * with the SAME shared policy the GLES renderer uses, so a Vulkan frame can be compared against GLES:
 * MapRenderCoordinator.holdOrSwitch (whole-view hold), the MapFlatLayers ordered stack, and the GLES
 * NativeGpuRenderer tx/ty/unit placement, clip (left, 1-bottom, right, 1-top) and TilePath.lodFor choice.
 * Name in the app: "Vulkan map" — the Debug Vulkan clear test when live key TESTAPP_VK_MAP=1 (VulkanMapSurface).
 * Invocation: VulkanMapSurface's render worker, once per draw: plan() -> session.render() -> afterRender().
 * Contract: render-worker only. A tile is ready (prepare true) only when every flat path of it (and, in Map mode
 * with the iOS look, its building fill/outline) is PUBLISHED by the native queue — never merely queued; the
 * native side additionally skips any draw whose binding is not published. Upload work per frame is bounded by TIME
 * (user 2026-12-10: take everything only if it does not lag): TESTAPP_VK_UPLOAD_MS (default 4 = the GLES
 * UPLOAD_TIME_BUDGET_NS that a phone trace set; Unity asyncUploadTimeSlice pattern). Offers stop once the frame spent
 * it (always >=1 offer) or at the first busy answer; the rest of the slice goes to native reservations via mapFrame.
 * Step 6b (2026-12-10): the GLES fades, ported from NativeGpuRenderer.onDrawFrame with the same TESTAPP_TILE_FADE_MS clock
 * (0 = off), FADE_EASE curve and TESTAPP_FADE_FROM_DRAWN key: per-tile fade-ins (classifyFades: the new tile and its own
 * ground on a transparent layer, blended over its predecessors inside the tile's projected bounds) and the whole-scene
 * cross-fade (holdOrSwitch's transitionFrom on an opaque layer, blended over everything). Native: VulkanFadeLayer.
 * Step 9 (2026-12-10): Satellite mode = the GLES pure-raster branch (NativeGpuRenderer: no vector/label/tree/fade path):
 * SatelliteTiles.draw through VulkanSatelliteGpu after mapFrame, on the grey clear, camera = the scene's pitch/bearing.
 * Not yet: 3D ground/detail/buildings/trees, labels, navigation, glass, Flyover. A not-ready tile shows last frame's
 * drawn tiles clipped to its area (the GLES held-tile path).
 * LOD copies are offered on first use; until one is published the full path draws (the copies differ by at
 * most TESTAPP_LOD_PX device px, so this is invisible). Residency is NATIVE (VulkanMapPass, 2026-12-09, user: "move more
 * of what Java did into the C++"): each frame starts with mapBegin (native drops stale incomplete tiles, Codex F4), every
 * tile the frame may use is touched (native never evicts a tile touched this frame or the previous one), the native cache
 * evicts least-recently-touched whole tiles above TESTAPP_VK_CACHE_MB / TESTAPP_VK_MAX_PATHS (set at session creation, F2)
 * and on onTrimMemory (mapTrim), and reports their keys; Java only forgets what native evicted and drops its own records
 * of tiles with nothing resident natively. The native queue frees a retired id only after its last submit fence. A tile
 * with a FAILED path ends the Vulkan map (F1, GLES parity: backend falls back to GLES); another frame is requested while native uploads are pending or something was
 * just published (F3, native pending bits).
 * Visual: the same Map-mode flat map as GLES (ground, land cover, water, footprints, roads, surfaces, lanes,
 * crosswalks, points), with the GLES tile and zoom fades.
 * Verification: javac with the app sources (host); pixels and GLES parity via the emulator CI gate (pending).
 */
final class VulkanMapPlanner extends MapRenderCoordinator {
    static final int BACKGROUND = 0xfff9f5ed;   // GLES begin() clear / groundTile land colour
    static final int SATELLITE_GREY = 0xff515151;   // SatelliteTiles GLES clear glClearColor(0.3176) = 81/255 between photos
    private static final long NONE = 0, QUEUED = 1, PUBLISHED = 2, FAILED = 3;
    private static final int MAX_TILES = 256;   // initial capacity only: the tile cap/eviction is native (VulkanMapPass)

    // Per resident tile: path states keyed by TilePath.gpuId (no boxing per draw) and the paths it owns.
    private static final class Cached extends MapLayerOrder {
        final LongLongMap states = new LongLongMap();
        final ArrayList<TilePath> owned = new ArrayList<>();
        long frame, key;                 // key = NativeMapGeometry.gpuId + 1, the native tile key
        int resident;                    // owned paths still queued or published natively
        boolean uploaded;                // every flat path published
        BuildingFootprints footprints;
        boolean footprintsReleased, drawFootprints;
    }
    private final LinkedHashMap<Long, Cached> cache = new LinkedHashMap<>(MAX_TILES, 0.75f, true);
    private final HashMap<Long, Cached> byPath = new HashMap<>();   // gpuId -> owner, for event dispatch only
    private final Runnable again;
    private final float[] widths = new float[2];
    private final MapFlatLayers.PathSink<Cached> sink = this::path;
    private VulkanClearSession session;
    private long frame, queued;
    private int pendingPaths, failedPaths;   // per prepare(): paths of the tile not yet published / failed
    private long offerNanosFrame, uploadBudgetNs;   // render-thread time spent offering this frame / this frame's slice
    private int offersFrame;
    private boolean busyFrame;
    private double lodTilePx = Double.MAX_VALUE;
    private volatile boolean trimRequested;
    // Ordered draw lists for this frame (12 floats per draw, see VulkanClearSession.mapFrame): the main pass and the fade layer.
    private static final class DrawList {
        long[] ids = new long[1024];
        float[] values = new float[1024 * 12];
        int[] colours = new int[1024];
        int count;
        void add(long id, int colour, float tx, float ty, float unit, float radius, float l, float t, float r, float b,
                 float sa, float sb, float sc, float on) {
            if (count == ids.length) {
                ids = Arrays.copyOf(ids, count * 2); colours = Arrays.copyOf(colours, count * 2);
                values = Arrays.copyOf(values, count * 2 * 12);
            }
            int v = count * 12;
            values[v] = tx; values[v + 1] = ty; values[v + 2] = unit; values[v + 3] = radius;
            values[v + 4] = l; values[v + 5] = t; values[v + 6] = r; values[v + 7] = b;
            values[v + 8] = sa; values[v + 9] = sb; values[v + 10] = sc; values[v + 11] = on;
            ids[count] = id; colours[count] = colour; count++;
        }
    }
    private static final int LAYER_NONE = 0, LAYER_TILES = 1, LAYER_OUTGOING = 2;   // native VulkanMapLayer*
    private final DrawList main = new DrawList(), layer = new DrawList();
    private boolean toLayer;            // render()/path() currently fill the fade layer
    private int layerKind;
    private float[] composites = new float[16 * 9];   // blends: alpha, tx, ty, unit, clip[4], full
    private int compositeCount;
    private boolean animating;          // a fade is still running: draw another frame

    private final VulkanSatelliteGpu satGpu;   // this session's Satellite-mode texture/quad sink

    VulkanMapPlanner(Runnable again, VulkanSatelliteGpu satellite) { this.again = again; this.satGpu = satellite; }

    /** Leaving Satellite mode (VulkanMapSurface.releaseSatellite): free this session's satellite textures, on the worker. */
    void releaseSatellite(SatelliteTiles raster) { raster.release(satGpu, true); }

    /** Native publication results: +id published, -id failed (id = gpuId + 1). Unknown ids were evicted. */
    void events(long[] events) {
        if (events == null) return;
        for (long e : events) {
            long gpu = Math.abs(e) - 1;
            Cached item = byPath.get(gpu);
            if (item == null) continue;
            long st = item.states.get(gpu);
            if (st != QUEUED) continue;
            item.states.put(gpu, e > 0 ? PUBLISHED : FAILED);
            queued--;
            if (e < 0) item.resident--;   // native forgot it (failed/cancelled)
            if (e > 0) perfPublished++; else perfFailed++;
        }
    }
    /** Native evicted these tile keys (LRU, stale incomplete, trim): forget their records; their ids are retired natively. */
    private void evicted(long[] keys) {
        if (keys == null) return;
        for (long key : keys) {
            Cached item = cache.remove(key - 1);
            if (item == null) continue;
            for (TilePath p : item.owned) {
                if (item.states.get(p.gpuId) == QUEUED) queued--;
                byPath.remove(p.gpuId);
            }
            perfEvicted++;
        }
    }
    /** After session.render (the native pump ran): read publications/failures and evictions. True = draw another frame:
     *  native bit0 = something was published since the last call (adopt it, incl. LOD copies — Codex F3), bit1 = uploads
     *  still queued/filling, or this frame deferred a tile. */
    boolean afterRender(VulkanClearSession value) {
        events(value.mapEvents()); evicted(value.mapEvicted());
        return value.mapPending() != 0 || deferredThisFrame > 0 || animating;
    }
    void trimMemory() { trimRequested = true; }

    /** One frame: hold/switch, prepare + ordered draw list, eviction, then hand everything to the session. */
    void plan(VulkanClearSession value, Scene scene, int w, int h, SatelliteTiles raster) {
        long started = System.nanoTime();
        session = value; width = w; height = h;
        deferredThisFrame = 0; offerNanosFrame = 0; offersFrame = 0; busyFrame = false;
        uploadBudgetNs = (long) (com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_VK_UPLOAD_MS", 4d) * 1_000_000d);
        events(session.mapEvents());
        session.mapBegin(); evicted(session.mapEvicted());   // native dropped stale incomplete tiles (Codex F4)
        if (trimRequested) {
            trimRequested = false;
            int trimmed = session.mapTrim(); evicted(session.mapEvicted());
            DiagLog.log("memTrim v=1 vk evictedTiles=" + trimmed + " tiles=" + cache.size());
        }
        float pitch = 0f, bearing = 0f;
        int background = BACKGROUND;
        boolean satelliteFrame = false;
        main.count = 0; layer.count = 0; compositeCount = 0; layerKind = LAYER_NONE; animating = false; toLayer = false;
        if (scene != null && scene.mode != NativeMapView.MODE_SATELLITE) {
            frame++; terrain = false;
            // Step 6b: the GLES fade clock (NativeGpuRenderer.onDrawFrame): live key TESTAPP_TILE_FADE_MS (300 ms, 0 = off).
            double fadeMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TILE_FADE_MS", 300d);
            sceneFadeEnabled = Double.isFinite(fadeMs) && fadeMs > 0d;
            fadeNs = sceneFadeEnabled ? Math.max(1L, (long) (Math.min(fadeMs, 5000d) * 1_000_000d)) : FADE_NS;
            if (TileStore.pressureLevel() >= 2 && (complete != null || transitionFrom != null || prevTiles != null || !fades.isEmpty())) {
                resetSceneHold(); perfPressureResets++;
            }
            IosRoadStyles styles = IosRoadStyles.loaded();
            float z = (float) (Math.log(16.0 * scene.unit / scene.density) / Math.log(2));
            // Retain everything this frame may use BEFORE any offer can make room (MapLibre retain set; Cesium
            // markStartOfRenderFrame / loaders.gl sentinel: selection marks tiles before any trim): the hold's required
            // cohort, the incoming tiles, the held complete view, last frame's drawn tiles (held-tile fallback) and, for the
            // fades, the outgoing scene and every fading tile's predecessors. An old resident tile coming back into view must
            // not be evicted by an earlier tile's offer in this frame.
            retain(scene.required); retain(scene.tiles); retain(complete); retain(transitionFrom);
            for (Tile t : lastDrawn) retain(t);
            if (prevTiles != null) for (Tile t : prevTiles) retain(t);
            for (Fade f : fades.values()) for (Tile t : f.under) retain(t);
            Scene s = holdOrSwitch(scene);
            long now = System.nanoTime();   // after holdOrSwitch can start the shared transition (as GLES)
            pitch = s.pitch; bearing = s.bearing;
            boolean tileFade = sceneFadeEnabled && transitionFrom == null && (s.demand == null || holdReleased
                    || s.mode == NativeMapView.MODE_FLYOVER);
            if (!tileFade) fades.clear();
            if (transitionFrom != null) {   // GLES drawOutgoingScene: the old view on an opaque layer
                layerKind = LAYER_OUTGOING; toLayer = true;
                Scene outgoing = new Scene(s, transitionFrom);
                for (Tile t : outgoing.tiles) if (!render(t, outgoing, styles, z)) perfFadeUnderMiss++;
                toLayer = false;
            }
            ArrayList<Tile> fading = tileFade ? classifyFades(s, now) : NO_TILES;
            if (!fading.isEmpty()) {   // GLES: each fading tile's own ground, then the tile, on a transparent layer
                layerKind = LAYER_TILES; toLayer = true;
                for (Tile tile : fading) {
                    Fade f = fades.get(tile.geometry);
                    ground(tile, s);
                    if (render(tile, s, styles, z)) { if (f.start < 0) f.start = now; }
                    else f.start = -1;
                }
                toLayer = false;
            }
            ArrayList<Tile> drawn = new ArrayList<>(s.tiles.length);
            for (Tile tile : s.tiles) {
                Fade fade = fading.isEmpty() ? null : fades.get(tile.geometry);
                if (fade != null) {   // the main pass shows the fading tile's predecessors; the layer blends it in on top
                    for (Tile under : fade.under) { if (render(under, s, styles, z)) drawn.add(under); else perfFadeUnderMiss++; }
                    continue;
                }
                if (render(tile, s, styles, z)) { drawn.add(tile); continue; }
                perfHeld++;
                // Same held-tile fallback as GLES: last frame's drawn tiles, clipped to this tile's area.
                double x0 = tile.x + tile.left * tile.span, x1 = tile.x + tile.right * tile.span;
                double y0 = tile.y + tile.top * tile.span, y1 = tile.y + tile.bottom * tile.span;
                for (Tile p : lastDrawn) {
                    if (p.geometry == tile.geometry) continue;
                    Cached ready = cache.get(p.geometry.gpuId);
                    if (ready == null || !ready.uploaded) continue;
                    double px0 = p.x + p.left * p.span, px1 = p.x + p.right * p.span;
                    double py0 = p.y + p.top * p.span, py1 = p.y + p.bottom * p.span;
                    double ix0 = Math.max(x0, px0), ix1 = Math.min(x1, px1), iy0 = Math.max(y0, py0), iy1 = Math.min(y1, py1);
                    if (ix1 <= ix0 || iy1 <= iy0) continue;
                    Tile held = new Tile(p.geometry, p.x, p.y, p.span, (float) ((ix0 - p.x) / p.span),
                            (float) ((iy0 - p.y) / p.span), (float) ((ix1 - p.x) / p.span), (float) ((iy1 - p.y) / p.span));
                    if (render(held, s, styles, z)) drawn.add(held);
                }
            }
            if (drawn.isEmpty()) { if (s.tiles.length == 0) perfEmptyScene++; else perfEmptyFrames++; }
            // Blends in the GLES composite order: fading tiles (own eased clock), then the outgoing scene over everything.
            boolean animate = transitionFrom != null;
            ArrayList<Tile> shown = new ArrayList<>(drawn);
            for (Tile tile : fading) {
                Fade f = fades.get(tile.geometry);
                if (f == null) continue;
                if (f.start < 0) { animate = true; continue; }
                shown.add(tile);
                float t = Math.min(1f, (now - f.start) / (float) fadeNs);
                blend(FADE_EASE.getInterpolation(t), tile, s, false);
                if (t >= 1f) fades.remove(tile.geometry); else animate = true;
            }
            if (transitionFrom != null) {
                float t = Math.min(1f, (now - transitionStart) / (float) fadeNs);
                blend(1f - FADE_EASE.getInterpolation(t), null, s, true);
            }
            // GLES flash fix (2026-12-04): fades start from what was actually on screen (live key TESTAPP_FADE_FROM_DRAWN).
            boolean fromDrawn = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_FADE_FROM_DRAWN", 1d) > 0d;
            if (tileFade) rememberFrame(s, fromDrawn ? shown : Arrays.asList(s.tiles)); else prevTiles = null;
            animating = animate;
            lastDrawn = drawn;
            sweep();
        } else if (scene != null) {
            // Satellite mode, as GLES NativeGpuRenderer: the shared hold restarts on the mode change, the camera takes the
            // scene's pitch/bearing, and SatelliteTiles draws on its grey clear. With no loader yet GLES shows the begin()
            // cream, so the clear only turns grey when a loader exists.
            if (holdMode != scene.mode) { resetSceneHold(); holdMode = scene.mode; }
            pitch = scene.pitch; bearing = scene.bearing;
            if (raster != null) { background = SATELLITE_GREY; satelliteFrame = true; }
        }
        session.mapFrame(pitch, bearing, background, Arrays.copyOf(main.ids, main.count), Arrays.copyOf(main.values, main.count * 12),
                Arrays.copyOf(main.colours, main.count), layerKind, Arrays.copyOf(layer.ids, layer.count),
                Arrays.copyOf(layer.values, layer.count * 12), Arrays.copyOf(layer.colours, layer.count),
                Arrays.copyOf(composites, compositeCount * 9), Math.max(0L, uploadBudgetNs - offerNanosFrame));
        if (satelliteFrame) raster.draw(scene, satGpu);   // uploads + this frame's quads (satFrame after mapFrame)
        perf(System.nanoTime() - started);
    }

    private boolean render(Tile tile, Scene s, IosRoadStyles styles, float z) {
        if (!prepare(tile, s)) return false;
        Cached item = cache.get(tile.geometry.gpuId);
        NativeMapGeometry g = tile.geometry;
        // Placement: exactly NativeGpuRenderer.drawPrepared.
        float unit = (float) (s.unit * tile.span);
        lodTilePx = unit * depthScale(s, tile);
        float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
        float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
        if (s.appleColors && styles != null) item.prepareOrder(g, styles, z);
        // No 3D ground/detail in 6a: groundUnder=false, detailed3d=false (the GLES Map-mode values).
        MapFlatLayers.draw(tile, s, styles, z, g, item, item.drawFootprints ? item.footprints : null,
                tx, ty, unit, false, false, widths, sink);
        perfTiles++;
        return true;
    }

    /** GLES groundTile: the tile's land colour through its clip, painted into the fade layer under the tile (id 0). */
    private void ground(Tile tile, Scene s) {
        float unit = (float) (s.unit * tile.span);
        float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
        float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
        layer.add(0, BACKGROUND, tx, ty, unit, 0, tile.left, 1 - tile.bottom, tile.right, 1 - tile.top, 0, 0, 0, 0);
    }
    /** One GLES composite: a fading tile (its placement; native projects the clip) or the whole screen (outgoing scene). */
    private void blend(float alpha, Tile tile, Scene s, boolean full) {
        if (compositeCount * 9 + 9 > composites.length) composites = Arrays.copyOf(composites, composites.length * 2);
        int v = compositeCount * 9;
        composites[v] = alpha;
        if (tile != null) {
            composites[v + 1] = (float) ((tile.x - s.x) * s.unit + width / 2.0);
            composites[v + 2] = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
            composites[v + 3] = (float) (s.unit * tile.span);
            composites[v + 4] = tile.left; composites[v + 5] = 1 - tile.bottom; composites[v + 6] = tile.right; composites[v + 7] = 1 - tile.top;
        } else for (int k = 1; k < 8; k++) composites[v + k] = 0;
        composites[v + 8] = full ? 1 : 0;
        compositeCount++; perfBlends++;
    }

    /** Same readiness as NativeGpuRenderer.prepare for Map mode, with "uploaded" meaning PUBLISHED. */
    @Override boolean prepare(Tile tile, Scene s) {
        NativeMapGeometry g = tile.geometry;
        Cached item = cache.get(g.gpuId);
        if (item == null) { item = new Cached(); item.key = g.gpuId + 1; cache.put(g.gpuId, item); }
        item.frame = frame;
        session.mapTouch(item.key);   // needed this frame: native never evicts it now or next frame
        if (!item.uploaded) {
            // Offer every path of the tile within this frame's budget, not one at a time.
            pendingPaths = failedPaths = 0;
            track(item, g.water); track(item, g.pointPath);
            for (NativeMapGeometry.PolygonGroup x : g.polygons) track(item, x.path);
            for (NativeMapGeometry.RoadGroup x : g.roads) track(item, x.path);
            for (NativeMapGeometry.SurfaceGroup x : g.surfaces) track(item, x.path);
            for (NativeMapGeometry.LaneGroup x : g.lanes) track(item, x.path);
            for (NativeMapGeometry.Crosswalk x : g.crosswalks) track(item, x.path);
            // Codex F1 + peer review: a FAILED tile path (rejected geometry / failed upload) is TERMINAL for the Vulkan map,
            // exactly as GLES fails the whole renderer on bad geometry (TileGpuRenderer::add throws -> NativeGpuRenderer.fail):
            // never a silent hole, never a settled blank. The reason is uploaded, VulkanSurfaceOwner reports the failure and
            // MapBackendController.vulkanFailure switches to GLES (runtime fallback, as Uno/Flutter do on Android).
            if (failedPaths > 0) {
                DiagLog.log("vkmap fatal reason=failed_path tile=" + item.key + " failed=" + failedPaths + " pending=" + pendingPaths);
                throw new IllegalStateException("vk_map_failed_path");
            }
            if (pendingPaths > 0) { deferredThisFrame++; return false; }
            item.uploaded = true;
        }
        BuildingFootprints footprints = null;
        IosBuildingAppearance buildingLook = IosBuildingAppearance.loaded();
        if (s.mode == NativeMapView.MODE_MAP && s.appleColors && buildingLook != null && g.buildings.length > 0) {
            double waitMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_FOOTPRINT_WAIT_MS", 0d);
            boolean mayWait = !(waitMs > 0d) || !g.footprintsOverdue(System.nanoTime(), (long) (waitMs * 1_000_000d));
            footprints = item.footprints;
            if (footprints == null) {
                footprints = g.takeFootprints();
                if (footprints == null && !g.footprintsFailed()) {
                    g.requestFootprints(again);
                    deferredThisFrame++;
                    if (mayWait) return false;
                }
                item.footprints = footprints;
            }
            if (footprints != null) {
                long fill = stateOf(item, footprints.fill), outline = stateOf(item, footprints.outline);
                // F1 (Codex review 2026-12-10): a rejected or failed footprint upload is terminal like every other tile path.
                // GLES parity: NativeGpuRenderer.upload -> native add() throws on bad geometry -> fail(); here the throw reaches
                // VulkanSurfaceOwner -> MapBackendController -> GLES (Unity: a vital resource that cannot be created is fatal;
                // virglrenderer: a failed upload path falls back to GL). The old branch dropped the whole building layer and
                // published the tile, hiding it. A producer that never built footprints (g.footprintsFailed) still draws the
                // tile without them, as GLES does.
                if (fill == FAILED || outline == FAILED) {
                    DiagLog.log("vkmap fatal reason=failed_footprint tile=" + item.key + " fill=" + fill + " outline=" + outline);
                    throw new IllegalStateException("vk_map_failed_path");
                } else if (fill != PUBLISHED || outline != PUBLISHED) {
                    deferredThisFrame++;
                    if (mayWait) return false;
                    footprints = null;
                }
            }
            // Native holds its own copy once published, so the Java arrays can go (as GLES does after upload).
            if (footprints != null && !item.footprintsReleased) {
                item.footprintsReleased = true;
                footprints.fill.releasePacked(); footprints.outline.releasePacked();
            }
        }
        item.drawFootprints = footprints != null;
        return true;
    }
    /** Vulkan has no 3D layers in 6a. */
    @Override boolean ready3d(Tile tile) { return false; }

    private void retain(Tile[] tiles) { if (tiles != null) for (Tile t : tiles) retain(t); }
    private void retain(Tile t) { if (t != null && t.geometry != null) session.mapTouch(t.geometry.gpuId + 1); }
    /** State of one path after offering it once this frame (an empty path is trivially drawable). */
    private long stateOf(Cached item, TilePath p) { return p.vertexCount() == 0 ? PUBLISHED : offer(item, p); }
    private void track(Cached item, TilePath p) {
        long st = stateOf(item, p);
        if (st == FAILED) failedPaths++; else if (st != PUBLISHED) pendingPaths++;
    }
    /** Offer one path once (bounded per frame). Returns its state after the attempt. */
    private long offer(Cached item, TilePath p) {
        long st = item.states.get(p.gpuId);
        if (st != LongLongMap.MISSING) return st;
        if (busyFrame) return NONE;
        if (p.vertexBytes() == null) { item.states.put(p.gpuId, FAILED); perfFailed++; return FAILED; }   // released copy
        // Time slice: once this frame's offers (JNI copy + native admission) used the budget, the rest waits a frame.
        if (offersFrame > 0 && offerNanosFrame >= uploadBudgetNs) { busyFrame = true; perfSliceStops++; return NONE; }
        long offerStart = System.nanoTime();
        int result = session.mapOffer(item.key, p.gpuId + 1, p);
        offerNanosFrame += System.nanoTime() - offerStart;
        if (result == 0) { busyFrame = true; perfBusy++; return NONE; }
        offersFrame++;
        if (result < 0) { item.states.put(p.gpuId, FAILED); perfRejected++; return FAILED; }
        item.states.put(p.gpuId, QUEUED); item.owned.add(p); byPath.put(p.gpuId, item);
        item.resident++; queued++; perfOffered++;
        return QUEUED;
    }

    // Purpose: the GLES path() choice of copy, then one ordered draw record. Only published ids are listed.
    private void path(Cached item, TilePath path, Tile tile, float tx, float ty, float unit,
                      float radius, int color, float a, float b, float c, float stripe) {
        if (path.vertexCount() == 0) return;
        TilePath full = path;
        double lodPx = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LOD_PX", 1d);
        if (lodPx > 0) path = path.lodFor(lodTilePx, lodPx);
        if (path != full && offer(item, path) != PUBLISHED) { path = full; perfLodPending++; }
        if (item.states.get(path.gpuId) != PUBLISHED) { perfSkipped++; return; }
        (toLayer ? layer : main).add(path.gpuId + 1, color, tx, ty, unit, radius, tile.left, 1 - tile.bottom, tile.right,
                1 - tile.top, a, b, c, stripe);
    }

    // Java records only (GPU residency is native): a tile not used this frame with nothing resident natively (no path admitted
    // yet, or all failed) costs no GPU memory, so its record goes; tiles with resident paths leave only when native evicts.
    private void sweep() {
        Iterator<Cached> entries = cache.values().iterator();
        while (entries.hasNext()) {
            Cached item = entries.next();
            if (item.frame == frame || item.resident > 0) continue;
            for (TilePath p : item.owned) byPath.remove(p.gpuId);
            entries.remove(); perfSwept++;
        }
    }

    // Once per second through the existing DiagLog uploader (same window as the GLES "gl" line).
    private long perfWindow, perfFrames, perfNanos, perfMax, perfTiles, perfDraws, perfHeld, perfDeferred, perfEvicted;
    private long perfOffered, perfPublished, perfFailed, perfRejected, perfBusy, perfLodPending, perfSkipped;
    private long perfEmptyFrames, perfEmptyScene, perfPressureResets, perfSwept, perfSliceStops, perfOfferMax, perfBlends, perfLayerDraws;
    private void perf(long spent) {
        perfFrames++; perfNanos += spent; perfMax = Math.max(perfMax, spent);
        perfDraws += main.count; perfLayerDraws += layer.count; perfDeferred += deferredThisFrame;
        perfOfferMax = Math.max(perfOfferMax, offerNanosFrame);
        long now = System.nanoTime();
        if (perfWindow == 0) perfWindow = now;
        if (now - perfWindow < 1_000_000_000L) return;
        DiagLog.log(String.format(java.util.Locale.US,
                "vkmap frames=%d holdFrames=%d holdSwitches=%d holdTimeouts=%d holdNoCover=%d holdWaitTiles=%d"
                + " planAvgMs=%.2f planMaxMs=%.2f tiles/f=%.1f draws/f=%.0f deferred=%d held=%d"
                + " offered=%d published=%d failed=%d rejected=%d busy=%d queued=%d lodPending=%d skipped=%d"
                + " tiles=%d evicted=%d swept=%d emptyFrames=%d emptyScene=%d pressureResets=%d sliceStops=%d offerMaxMs=%.2f"
                + " blends=%d layerDraws/f=%.0f sceneFades=%d coverFades=%d fadeUnderMiss=%d",
                perfFrames, perfHoldFrames, perfHoldSwitches, perfHoldTimeouts, perfHoldNoCover, perfHoldWaitTiles,
                perfNanos / 1e6 / perfFrames, perfMax / 1e6, (double) perfTiles / perfFrames, (double) perfDraws / perfFrames,
                perfDeferred, perfHeld, perfOffered, perfPublished, perfFailed, perfRejected, perfBusy, queued,
                perfLodPending, perfSkipped, cache.size(), perfEvicted, perfSwept, perfEmptyFrames, perfEmptyScene,
                perfPressureResets, perfSliceStops, perfOfferMax / 1e6, perfBlends, (double) perfLayerDraws / perfFrames, perfSceneFades,
                perfCoverFades, perfFadeUnderMiss));
        perfWindow = now; perfFrames = perfNanos = perfMax = perfTiles = perfDraws = perfDeferred = perfHeld = 0;
        perfOffered = perfPublished = perfFailed = perfRejected = perfBusy = perfLodPending = perfSkipped = 0;
        perfEmptyFrames = perfEmptyScene = perfSwept = perfSliceStops = perfOfferMax = perfBlends = perfLayerDraws = 0;
        perfSceneFades = perfCoverFades = perfFadeUnderMiss = 0;
        perfHoldFrames = perfHoldSwitches = perfHoldTimeouts = perfHoldNoCover = perfHoldWaitTiles = 0;
    }
}
