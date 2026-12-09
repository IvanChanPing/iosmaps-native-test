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
 * Step 7b (2026-12-10): 3D mode raised buildings = the GLES NativeGpuRenderer upload3d / ready3d / drawBuildingPass port
 * (terrain 32-byte meshes with TESTAPP_TERRAIN, else legacy 12-byte; zoom/tall/tiny filters, rise ease, per-tile AO radius,
 * material-colour hold, kept buildings, the 3D preload counters, buildings inside the outgoing fade layer, release on leaving
 * 3D, Java 3D copies released after upload and re-read when native dropped them). Native: VulkanMapPass building passes.
 * Step 7d (2026-12-10): 3D trees = the GLES drawTileTrees port (per tile group: LOD by projected height, TESTAPP_TREE_LOD0_PX /
 * LOD1_PX / MIN_PX / TEXTURES / TREES, landmark light, each tile's trees right before its buildings; shared meshes under
 * TREE_MESH_TILE, instances re-sent when a tile's tree set changes, kept on leaving 3D like GLES; "vktree" diag line).
 * Not yet: 3D detailed surfaces / ground raster (roads stay flat in 3D), labels, navigation, glass, Flyover.
 * A not-ready tile shows last frame's drawn tiles clipped to its area (the GLES held-tile path).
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
        // Step 7b 3D buildings (GLES Cached buildingsId/terrainBuildingsId/token3dFor/ready3d/...): one native building id
        // from the building id space, its publication state, and the GLES per-tile 3D bookkeeping.
        long buildingId, buildingState;
        boolean buildingTerrain, ready3d, releaseSent, lateBuildings;
        Object token3dFor, reloadAskedFor;
        long riseStart;
        long[] buildingMaterials;
        int[] buildingColours;
        // Step 7d: native ids / states of this tile's tree groups (GLES treeInstanceIds) and the instance set they came from.
        NativeMapGeometry.TreeInstances treeSet;
        long[] treeIds, treeStates;
    }
    // Step 7d trees: library meshes are shared by every tile, so they live under one native tile key that no tile uses
    // (gpuId + 1 never reaches it), touched every 3D frame; GLES keeps treeMeshes for the session, here native may evict them
    // outside 3D and they are offered again when needed. Instance lists use their tile's key.
    static final long TREE_MESH_TILE = Long.MAX_VALUE;
    private static final class TreeMesh { long id, state; }
    private final HashMap<String, TreeMesh> treeMeshes = new HashMap<>();
    private final HashMap<Long, Object> byTree = new HashMap<>();   // native tree id -> TreeMesh, or the Cached owning instances
    private final LinkedHashMap<Long, Cached> cache = new LinkedHashMap<>(MAX_TILES, 0.75f, true);
    private final HashMap<Long, Cached> byPath = new HashMap<>();   // gpuId -> owner, for event dispatch only
    private final HashMap<Long, Cached> byBuilding = new HashMap<>();   // native building id -> owner (events, eviction)
    // Building ids never meet path ids (TilePath.gpuId + 1, small): they start at 2^62 (native rejects 0; VulkanResourceQueue
    // sameKind rejects a kind clash).
    private long nextBuildingId = 1L << 62;
    private boolean lastMode3d, groundRelative = true, buildingRising;
    private final java.util.function.Consumer<NativeMapGeometry> uploaded3d, missing3d;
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

    /** uploaded3d / missing3d = NativeMapView's TileStore.release3dCpu / reload3d posts (the GLES setTile3dCallbacks pair). */
    VulkanMapPlanner(Runnable again, VulkanSatelliteGpu satellite, java.util.function.Consumer<NativeMapGeometry> uploaded3d,
                     java.util.function.Consumer<NativeMapGeometry> missing3d) {
        this.again = again; this.satGpu = satellite; this.uploaded3d = uploaded3d; this.missing3d = missing3d;
        // GLES NativeGpuRenderer.setRenderAgain does the same: a resolved building material colour asks for a frame.
        TreeAssets.INSTANCE.setRenderAgain(again);
    }

    /** Leaving Satellite mode (VulkanMapSurface.releaseSatellite): free this session's satellite textures, on the worker. */
    void releaseSatellite(SatelliteTiles raster) { raster.release(satGpu, true); }

    /** Native publication results: +id published, -id failed (id = gpuId + 1). Unknown ids were evicted. */
    void events(long[] events) {
        if (events == null) return;
        for (long e : events) {
            Object tree = byTree.get(Math.abs(e));
            if (tree != null) { treeEvent(tree, e); continue; }   // Step 7d: tree mesh or tile instances
            Cached owner = byBuilding.get(Math.abs(e));
            if (owner != null) {   // a building mesh (Step 7b): same queue, its own id space
                if (owner.buildingId != Math.abs(e) || owner.buildingState != QUEUED) continue;
                owner.buildingState = e > 0 ? PUBLISHED : FAILED;
                queued--;
                if (e < 0) owner.resident--;
                if (e > 0) perfPublished++; else perfFailed++;
                continue;
            }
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
            if (key == TREE_MESH_TILE) {   // Step 7d: native dropped the shared tree meshes (outside 3D); offer again when needed
                for (TreeMesh m : treeMeshes.values()) { if (m.state == QUEUED) queued--; byTree.remove(m.id); }
                treeMeshes.clear(); perfEvicted++;
                continue;
            }
            Cached item = cache.remove(key - 1);
            if (item == null) continue;
            forgetTrees(item, true);   // native retired the tile's tree instances with it
            for (TilePath p : item.owned) {
                if (item.states.get(p.gpuId) == QUEUED) queued--;
                byPath.remove(p.gpuId);
            }
            if (item.buildingId != 0) {   // native retired the tile's building mesh with it
                if (item.buildingState == QUEUED) queued--;
                byBuilding.remove(item.buildingId);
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
        mainBuildings.clear(); layerBuildings.clear(); lightingSet = false; buildingRising = false;
        mainTrees.clear(); layerTrees.clear();
        if (scene != null && scene.mode != NativeMapView.MODE_SATELLITE) {
            frame++;
            // GLES onDrawFrame: TESTAPP_TERRAIN (default 1) = terrain 32-byte building meshes in 3D; 1 = objects stand on the flat
            // map, 2 = absolute heights. Leaving 3D frees every tile's 3D GPU data (GLES release3dAll, OOM fix 2026-12-07).
            double terrainKey = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TERRAIN", 1d);
            terrain = scene.mode == NativeMapView.MODE_3D && terrainKey > 0d;
            groundRelative = terrainKey < 1.5d;
            if (scene.mode != NativeMapView.MODE_3D && lastMode3d) release3dAll();
            lastMode3d = scene.mode == NativeMapView.MODE_3D;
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
            if (scene.mode == NativeMapView.MODE_3D) session.mapTouch(TREE_MESH_TILE);   // Step 7d: shared tree meshes stay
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
                ArrayList<Tile> outDrawn = new ArrayList<>(outgoing.tiles.length);
                for (Tile t : outgoing.tiles) { if (render(t, outgoing, styles, z)) outDrawn.add(t); else perfFadeUnderMiss++; }
                // GLES drawOutgoingScene: in 3D the old scene's buildings are drawn inside the opaque layer too.
                if (outgoing.mode == NativeMapView.MODE_3D) buildingPass(outgoing, outDrawn, layerBuildings, layerTrees);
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
            // GLES: 3D draws the raised buildings after the flat tiles (kept buildings included) and counts preload readiness.
            if (s.mode == NativeMapView.MODE_3D) {
                buildingPass(s, withKeptBuildings(s, drawn), mainBuildings, mainTrees);
                countPending3d(s);
            }
            // Blends in the GLES composite order: fading tiles (own eased clock), then the outgoing scene over everything.
            boolean animate = transitionFrom != null || buildingRising;   // GLES: rising buildings keep frames coming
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
        if (mainBuildings.count > 0 || layerBuildings.count > 0)   // after mapFrame, which clears the previous frame's buildings
            session.mapBuildings(frameLighting, Arrays.copyOf(mainBuildings.ids, mainBuildings.count),
                    Arrays.copyOf(mainBuildings.values, mainBuildings.count * 5), Arrays.copyOf(mainBuildings.counts, mainBuildings.count),
                    Arrays.copyOf(mainBuildings.palette, mainBuildings.colours), Arrays.copyOf(layerBuildings.ids, layerBuildings.count),
                    Arrays.copyOf(layerBuildings.values, layerBuildings.count * 5), Arrays.copyOf(layerBuildings.counts, layerBuildings.count),
                    Arrays.copyOf(layerBuildings.palette, layerBuildings.colours));
        if (mainTrees.count > 0 || layerTrees.count > 0)   // Step 7d: after mapFrame, which clears the previous frame's trees
            session.mapTrees(Arrays.copyOf(mainTrees.meshes, mainTrees.count), Arrays.copyOf(mainTrees.instances, mainTrees.count),
                    Arrays.copyOf(mainTrees.values, mainTrees.count * 6), Arrays.copyOf(mainTrees.flags, mainTrees.count),
                    Arrays.copyOf(mainTrees.before, mainTrees.count), Arrays.copyOf(layerTrees.meshes, layerTrees.count),
                    Arrays.copyOf(layerTrees.instances, layerTrees.count), Arrays.copyOf(layerTrees.values, layerTrees.count * 6),
                    Arrays.copyOf(layerTrees.flags, layerTrees.count), Arrays.copyOf(layerTrees.before, layerTrees.count));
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
        // GLES prepare: 3D layers only in 3D mode; a far tile (depthScale below TESTAPP_SECTION_SCALE, 0.5) draws flat now and its
        // buildings rise in when published (horizon sections); near tiles wait so the view appears together.
        if (s.mode == NativeMapView.MODE_3D && !upload3d(item, g)) {
            deferredThisFrame++;
            if (!(depthScale(s, tile) < com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_SECTION_SCALE", 0.5d))) return false;
            item.lateBuildings = true; perfSectionTiles++;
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
    /** GLES ready3d (3D preload gate): terrain = this content's building mesh published and its material colours resolved;
     *  legacy = no buildings or the mesh published. Detailed surfaces / ground raster are not Vulkan layers yet (Step 7c). */
    @Override boolean ready3d(Tile t) {
        NativeMapGeometry g = t.geometry;
        Cached c = g == null ? null : cache.get(g.gpuId);
        return c != null && (terrain
                ? g.has3d && c.ready3d && c.token3dFor == g.token3d && !materialsLoading(c)
                : g.buildings.length == 0 || c.buildingState == PUBLISHED);
    }
    private static boolean materialsLoading(Cached c) {
        if (c.buildingMaterials == null) return false;
        for (long id : c.buildingMaterials) if (TreeAssets.INSTANCE.materialPending(id)) return true;
        return false;
    }

    /** GLES upload3d for the layers Vulkan draws (terrain or legacy building mesh). True = ready. A rejected/failed mesh is
     *  terminal like a failed path (GLES addBuildings throws -> renderer failure -> fallback). */
    private boolean upload3d(Cached item, NativeMapGeometry g) {
        if (!terrain) {
            if (g.buildings.length == 0) return true;
            if (item.buildingId != 0 && item.buildingTerrain) { retireBuilding(item); item.token3dFor = null; item.ready3d = false; }   // TESTAPP_TERRAIN changed live
            long st = offerBuilding(item, g.buildings, false);
            if (st == FAILED) failBuilding(item);
            return st == PUBLISHED;
        }
        if (!g.has3d) return true;   // a flat-only copy (same gpuId) must never undo the 3D upload
        if (item.buildingId != 0 && !item.buildingTerrain) { retireBuilding(item); item.token3dFor = null; }   // legacy mesh from TERRAIN=0
        if (item.token3dFor != g.token3d) {   // first 3D upload, or this gpuId now carries different 3D content
            retireBuilding(item);
            item.ready3d = false; item.releaseSent = false; item.token3dFor = null;
            if (g.cpu3dReleased) {   // the Java copy was dropped after an earlier upload: ask TileStore to re-read, draw flat
                if (item.reloadAskedFor != g.token3d) {
                    item.reloadAskedFor = g.token3d; perfReload3d++;
                    if (missing3d != null) missing3d.accept(g);
                }
                return true;
            }
            item.token3dFor = g.token3d;
        }
        if (g.terrainBuildings.length > 0 || item.buildingId != 0) {
            long st = offerBuilding(item, g.terrainBuildings, true);
            if (st == FAILED) failBuilding(item);
            if (st != PUBLISHED) return false;
        }
        item.ready3d = true;
        if (!g.cpu3dReleased && !item.releaseSent) {   // native holds the mesh: TileStore may drop the Java copy (GLES step 2)
            item.releaseSent = true;
            if (uploaded3d != null) uploaded3d.accept(g);
        }
        return true;
    }
    private void failBuilding(Cached item) {
        DiagLog.log("vkmap fatal reason=failed_buildings tile=" + item.key + " terrain=" + item.buildingTerrain);
        throw new IllegalStateException("vk_map_failed_path");
    }
    /** Offer a tile's building mesh once (same per-frame time slice and back-pressure as paths). Returns its state. */
    private long offerBuilding(Cached item, byte[] mesh, boolean terrainMesh) {
        if (item.buildingId != 0) return item.buildingState;
        if (busyFrame) return NONE;
        if (offersFrame > 0 && offerNanosFrame >= uploadBudgetNs) { busyFrame = true; perfSliceStops++; return NONE; }
        long id = ++nextBuildingId;
        long offerStart = System.nanoTime();
        int result = session.mapOfferBuildings(item.key, id, mesh, terrainMesh);
        offerNanosFrame += System.nanoTime() - offerStart;
        if (result == 0) { busyFrame = true; perfBusy++; return NONE; }
        offersFrame++;
        item.buildingId = id; item.buildingTerrain = terrainMesh;
        if (result < 0) { item.buildingState = FAILED; perfRejected++; return FAILED; }
        item.buildingState = QUEUED; byBuilding.put(id, item); item.resident++; queued++; perfOffered++;
        if (terrainMesh) {   // GLES: material ids right after the upload, colours prefetched (dark-flash fix)
            item.buildingMaterials = session.mapBuildingMaterials(id);
            item.buildingColours = new int[item.buildingMaterials.length];
            for (long m : item.buildingMaterials) TreeAssets.INSTANCE.materialColour(m, 16f);
        }
        return QUEUED;
    }
    /** Retire a tile's building mesh natively (freed after its last reader's fence) and forget it here. */
    private void retireBuilding(Cached item) {
        if (item.buildingId == 0) return;
        if (item.buildingState == QUEUED || item.buildingState == PUBLISHED) {
            session.mapRetire(new long[]{item.buildingId}); item.resident--;
            if (item.buildingState == QUEUED) queued--;
        }
        byBuilding.remove(item.buildingId);
        item.buildingId = 0; item.buildingState = NONE; item.buildingMaterials = null; item.buildingColours = null;
    }
    /** GLES release3dAll: leaving 3D frees every resident tile's 3D GPU data; flat paths stay. */
    private void release3dAll() {
        int freed = 0;
        for (Cached item : cache.values()) {
            if (item.buildingId != 0) freed++;
            retireBuilding(item);
            item.token3dFor = null; item.ready3d = false; item.releaseSent = false; item.lateBuildings = false; item.riseStart = 0;
        }
        DiagLog.log("mem3d v=1 vk released3dTiles=" + freed);
    }

    // Building draws for one frame (5 floats each: tx, ty, unit, lift, aoRadius) + per-draw palette (ARGB, material order).
    private static final class BuildingList {
        long[] ids = new long[64];
        float[] values = new float[64 * 5];
        int[] counts = new int[64];
        int[] palette = new int[256];
        int count, colours;
        /** Per-frame reset: both logical lengths (draws and palette colours) go to 0, arrays kept. Native buildingDraws
         *  requires sum(counts) == palette length, so a stale colours would throw map_buildings_palette_left (Codex review). */
        void clear() { count = 0; colours = 0; }
        void add(long id, float tx, float ty, float unit, float lift, float ao, int[] pal) {
            if (count == ids.length) {
                ids = Arrays.copyOf(ids, count * 2); counts = Arrays.copyOf(counts, count * 2); values = Arrays.copyOf(values, count * 10);
            }
            int n = pal == null ? 0 : pal.length;
            if (colours + n > palette.length) palette = Arrays.copyOf(palette, Math.max(palette.length * 2, colours + n));
            if (n > 0) System.arraycopy(pal, 0, palette, colours, n);
            int v = count * 5;
            values[v] = tx; values[v + 1] = ty; values[v + 2] = unit; values[v + 3] = lift; values[v + 4] = ao;
            ids[count] = id; counts[count] = n; count++; colours += n;
        }
    }
    private final BuildingList mainBuildings = new BuildingList(), layerBuildings = new BuildingList();
    // Step 7d tree draws for one frame (see VulkanClearSession.mapTrees): mesh/instance ids, 6 floats, flags, building index.
    private static final class TreeList {
        long[] meshes = new long[64], instances = new long[64];
        float[] values = new float[64 * 6];
        int[] flags = new int[64], before = new int[64];
        int count;
        void clear() { count = 0; }
        void add(long mesh, long inst, float tx, float ty, float unit, float lift, float ambient, float sun, int flag, int at) {
            if (count == meshes.length) {
                meshes = Arrays.copyOf(meshes, count * 2); instances = Arrays.copyOf(instances, count * 2);
                values = Arrays.copyOf(values, count * 12); flags = Arrays.copyOf(flags, count * 2); before = Arrays.copyOf(before, count * 2);
            }
            int v = count * 6;
            values[v] = tx; values[v + 1] = ty; values[v + 2] = unit; values[v + 3] = lift; values[v + 4] = ambient; values[v + 5] = sun;
            meshes[count] = mesh; instances[count] = inst; flags[count] = flag; before[count] = at; count++;
        }
    }
    private final TreeList mainTrees = new TreeList(), layerTrees = new TreeList();
    private final float[] daVinciUniforms = new float[16], frameLighting = new float[16];
    private boolean lightingSet;

    /** GLES drawBuildingPass: per tile its trees first (Step 7d, drawTileTrees), then the zoom / tall / tiny filters, rise ease,
     *  configureDaVinci (per-tile AO radius), material colours (hold the tile while any is loading) and one building draw. */
    private void buildingPass(Scene s, java.util.List<Tile> drawn, BuildingList out, TreeList trees) {
        java.util.IdentityHashMap<NativeMapGeometry, Boolean> done = new java.util.IdentityHashMap<>();
        double distance = (height / 2.0) / Math.tan(Math.toRadians(NativeGpuRenderer.BUILDING_FOV_DEG) / 2);
        float zoom = (float) (Math.log(16.0 * s.unit / s.density) / Math.log(2));
        boolean buildingsOn = zoom >= com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDINGS_MIN_Z", 15d);
        double tallPxMin = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDING_TALL_PX", 32d);
        double tinyPx = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDING_MIN_PX", 2d);
        double riseMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDING_RISE_MS", 1000d);
        long nowNs = System.nanoTime();
        buildingRising = false;
        boolean treesOn = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREES", 1d) > 0d;
        for (Tile tile : drawn) {
            NativeMapGeometry g = tile.geometry;
            boolean hasTrees = treesOn && g.trees.groupAsset.length > 0;
            if (g.trees.count() > 0 || !g.trees.error.isEmpty()) noteTreeTile(g);
            if (((terrain ? !g.hasTerrainMesh() : g.buildings.length == 0) && !hasTrees) || done.put(g, Boolean.TRUE) != null) continue;
            Cached item = cache.get(g.gpuId);
            if (item == null) continue;
            float unit = (float) (s.unit * tile.span);
            float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
            float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
            // GLES: a tile's trees are drawn right before its buildings, in the same depth pass.
            if (hasTrees) tileTrees(item, g.trees, tx, ty, unit, distance, depthScale(s, tile), out.count, trees);
            if (item.buildingId == 0 || item.buildingState != PUBLISHED || (terrain && item.token3dFor != g.token3d)) continue;
            double yc = tile.y + tile.span / 2;
            double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * yc / 4096.0)));
            double metres = tile.span * 40075016.686 / 4096.0 * Math.cos(lat);
            float tallest = g.tallestBuildingMetres();
            double tallPx = Float.isNaN(tallest) ? Double.NaN : tallest * unit / metres * depthScale(s, tile);
            if (tallPx < tinyPx) { perfTinyTiles++; continue; }
            if (!buildingsOn) {
                if (Double.isNaN(tallPx)) continue;
                if (tallPx < tallPxMin) continue;
                perfTallTiles++;
            }
            float rise = 1f;
            if (item.lateBuildings && riseMs > 0) {
                if (item.riseStart == 0) item.riseStart = nowNs;
                double t = Math.min(1, (nowNs - item.riseStart) / (riseMs * 1e6));
                rise = (float) (1 - Math.pow(1 - t, 3));   // GLES ease-out
                if (t < 1) buildingRising = true;
            }
            configureDaVinci(s, tile, unit, zoom);
            if (terrain && item.buildingMaterials != null) {
                boolean materialsLoading = false;
                for (int m = 0; m < item.buildingMaterials.length; m++) {
                    item.buildingColours[m] = TreeAssets.INSTANCE.materialColour(item.buildingMaterials[m], zoom);
                    if (item.buildingColours[m] == 0 && TreeAssets.INSTANCE.materialPending(item.buildingMaterials[m])) materialsLoading = true;
                }
                if (materialsLoading) { perfMaterialWait++; continue; }   // GLES dark-flash fix: hold until colours exist
            }
            out.add(item.buildingId, tx, ty, unit, (float) (unit / metres / distance) * rise, daVinciUniforms[8],
                    terrain ? item.buildingColours : null);
        }
    }
    // Step 7d: GLES drawTileTrees port. One draw per (model, material map) group: instances offered once per tile instance
    // set (outside the vertex time slice like GLES, but never past a busy queue), LOD from the group's projected mean
    // height (TESTAPP_TREE_LOD0_PX 60 / LOD1_PX 20, under TESTAPP_TREE_MIN_PX 1.5 skipped), mesh = TreeAssets.mesh (null while
    // TreeAssets loads; it asks for a frame), landmark light (non-generic DVas) TESTAPP_LANDMARK_AMBIENT/SUN 0.83/0.51, trees
    // TESTAPP_TREE_AMBIENT/SUN 0.62/0.38, height mode = GLES uTerrain (instances are always elevated). A rejected or failed
    // tree upload is terminal like a failed path. Counters go to the once-per-second "vktree" line.
    private long treeTilesSeen, treeTileErrors, treeGroupsDrawn, treeInstancesDrawn, treeGroupsPending, perfFarTreeSkip;
    private final long[] treeLodDraws = new long[TreeAssets.LODS];
    private String treeFirstError = "";
    private final java.util.Set<NativeMapGeometry> treeTilesNoted = java.util.Collections.newSetFromMap(new java.util.WeakHashMap<>());
    private void noteTreeTile(NativeMapGeometry g) {
        if (!treeTilesNoted.add(g)) return;
        treeTilesSeen++;
        if (!g.trees.error.isEmpty()) { treeTileErrors++; if (treeFirstError.isEmpty()) treeFirstError = g.trees.error; }
    }
    private void tileTrees(Cached item, NativeMapGeometry.TreeInstances t, float tx, float ty, float unit, double distance,
                           double depth, int before, TreeList out) {
        if (item.treeSet != t) {   // first trees of this tile, or a different instance set (new 3D content): send them again
            retireTrees(item);
            item.treeSet = t; item.treeIds = new long[t.groupBytes.length]; item.treeStates = new long[t.groupBytes.length];
        }
        com.iosmaps.rea.flyover.FlyoverRules rules = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        int variant = TreeAssets.variant(), zoom = TreeAssets.colourZoom();
        double lod0 = rules.dbl("TESTAPP_TREE_LOD0_PX", 60d), lod1 = rules.dbl("TESTAPP_TREE_LOD1_PX", 20d);
        boolean textured = rules.dbl("TESTAPP_TREE_TEXTURES", 1d) >= 0.5;
        double minPx = rules.dbl("TESTAPP_TREE_MIN_PX", 1.5d);
        int heightMode = terrain ? (groundRelative ? 1 : 2) : 0;
        for (int i = 0; i < t.groupBytes.length; i++) {
            long inst = treeInstances(item, t, i);
            if (inst == FAILED) failTrees(item, "instances");
            double px = t.groupMeanHeight[i] * unit * depth;
            if (px < minPx) { perfFarTreeSkip++; continue; }
            int lod = px >= lod0 ? 0 : px >= lod1 ? 1 : 2;
            String key = TreeAssets.key(t.groupAsset[i], t.groupMap[i], variant, zoom);
            TreeMesh mesh = treeMesh(key + "/" + lod, key, t.groupAsset[i], t.groupMap[i], variant, zoom, lod);
            if (mesh != null && mesh.state == FAILED) failTrees(item, "mesh");
            if (mesh == null || mesh.state != PUBLISHED || inst != PUBLISHED) { treeGroupsPending++; continue; }
            boolean landmark = (t.groupAsset[i] >>> 32) != 0x11080000L;
            float ambient = (float) rules.dbl(landmark ? "TESTAPP_LANDMARK_AMBIENT" : "TESTAPP_TREE_AMBIENT", landmark ? 0.83 : 0.62);
            float sun = (float) rules.dbl(landmark ? "TESTAPP_LANDMARK_SUN" : "TESTAPP_TREE_SUN", landmark ? 0.51 : 0.38);
            out.add(mesh.id, item.treeIds[i], tx, ty, unit, (float) (unit / distance), ambient, sun,
                    heightMode | (textured ? 4 : 0), before);
            treeGroupsDrawn++; treeLodDraws[lod]++; treeInstancesDrawn += t.groupBytes[i].length / 28;
        }
    }
    /** Offer one tile group's instance list once; returns its state. */
    private long treeInstances(Cached item, NativeMapGeometry.TreeInstances t, int i) {
        if (item.treeIds[i] != 0) return item.treeStates[i];
        if (busyFrame) return NONE;
        long id = ++nextBuildingId;
        long offerStart = System.nanoTime();
        int result = session.mapOfferTreeInstances(item.key, id, t.groupBytes[i]);
        offerNanosFrame += System.nanoTime() - offerStart;
        if (result == 0) { busyFrame = true; perfBusy++; return NONE; }
        offersFrame++; item.treeIds[i] = id;
        if (result < 0) { item.treeStates[i] = FAILED; perfRejected++; return FAILED; }
        item.treeStates[i] = QUEUED; byTree.put(id, item); item.resident++; queued++; perfOffered++;
        return QUEUED;
    }
    /** Offer one shared tree mesh (with its atlas) once; null = not offered yet (TreeAssets loading or busy queue). */
    private TreeMesh treeMesh(String meshKey, String key, long asset, long map, int variant, int zoom, int lod) {
        TreeMesh m = treeMeshes.get(meshKey);
        if (m != null) return m;
        byte[] bytes = TreeAssets.INSTANCE.mesh(key, asset, map, variant, zoom, lod);
        if (bytes == null || busyFrame) return null;
        long id = ++nextBuildingId;
        long offerStart = System.nanoTime();
        int result = session.mapOfferTreeMesh(TREE_MESH_TILE, id, bytes, TreeAssets.INSTANCE.atlas(key));
        offerNanosFrame += System.nanoTime() - offerStart;
        if (result == 0) { busyFrame = true; perfBusy++; return null; }
        offersFrame++;
        m = new TreeMesh(); m.id = id; treeMeshes.put(meshKey, m);
        if (result < 0) { m.state = FAILED; perfRejected++; return m; }
        m.state = QUEUED; byTree.put(id, m); queued++; perfOffered++;
        return m;
    }
    private void treeEvent(Object tree, long e) {
        long id = Math.abs(e);
        if (tree instanceof TreeMesh) {
            TreeMesh m = (TreeMesh) tree;
            if (m.id != id || m.state != QUEUED) return;
            m.state = e > 0 ? PUBLISHED : FAILED; queued--;
        } else {
            Cached owner = (Cached) tree;
            if (owner.treeIds == null) return;
            int i = 0;
            while (i < owner.treeIds.length && owner.treeIds[i] != id) i++;
            if (i == owner.treeIds.length || owner.treeStates[i] != QUEUED) return;
            owner.treeStates[i] = e > 0 ? PUBLISHED : FAILED; queued--;
            if (e < 0) owner.resident--;
        }
        if (e > 0) perfPublished++; else perfFailed++;
    }
    private void failTrees(Cached item, String what) {
        DiagLog.log("vkmap fatal reason=failed_trees what=" + what + " tile=" + item.key);
        throw new IllegalStateException("vk_map_failed_path");
    }
    /** Retire a tile's tree instance lists natively (freed after their last reader's fence) and forget them here. */
    private void retireTrees(Cached item) {
        if (item.treeIds == null) return;
        long[] live = new long[item.treeIds.length];
        int n = 0;
        for (int i = 0; i < item.treeIds.length; i++) {
            long st = item.treeStates[i];
            if (item.treeIds[i] != 0 && (st == QUEUED || st == PUBLISHED)) {
                live[n++] = item.treeIds[i]; item.resident--;
                if (st == QUEUED) queued--;
            }
        }
        if (n > 0) session.mapRetire(Arrays.copyOf(live, n));
        forgetTrees(item, false);
    }
    /** Forget a tile's tree records only. countQueued = native evicted them (their QUEUED uploads leave the queued count here). */
    private void forgetTrees(Cached item, boolean countQueued) {
        if (item.treeIds != null)
            for (int i = 0; i < item.treeIds.length; i++) {
                if (item.treeIds[i] == 0) continue;
                byTree.remove(item.treeIds[i]);
                if (countQueued && item.treeStates[i] == QUEUED) queued--;
            }
        item.treeSet = null; item.treeIds = null; item.treeStates = null;
    }
    /** GLES configureDaVinci (same live keys and formula). Uniform 8 (AO radius) is per tile and goes on each draw; the rest
     *  depends only on the zoom and rules, so the frame's lighting is taken from the first tile that draws. */
    private void configureDaVinci(Scene s, Tile tile, float unit, float zoom) {
        com.iosmaps.rea.flyover.FlyoverRules r = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        daVinciUniforms[0] = (float) r.dbl(zoom < 12 ? "TESTAPP_LIGHT_AZIMUTH_LOW" : "TESTAPP_LIGHT_AZIMUTH", zoom < 12 ? 240 : 270);
        daVinciUniforms[1] = (float) r.dbl(zoom < 14 ? "TESTAPP_LIGHT_ALTITUDE_LOW" : "TESTAPP_LIGHT_ALTITUDE", zoom < 14 ? 65 : 70);
        int direct = (int) r.dbl("TESTAPP_LIGHT_COLOUR", 0xdedede);
        int ambient = (int) r.dbl("TESTAPP_AMBIENT_COLOUR", 0xb4b4b4);
        for (int k = 0; k < 3; k++) {
            daVinciUniforms[2+k] = ((direct >> (16-8*k)) & 255) / 255f;
            daVinciUniforms[5+k] = ((ambient >> (16-8*k)) & 255) / 255f;
        }
        double tileMetres = tile.span * 40075017.0 / 4096.0;
        double u = r.dbl("TESTAPP_AO_U", -1), q = r.dbl("TESTAPP_AO_Q", -1), c = r.dbl("TESTAPP_AO_C", -1);
        if (u < 0) u = 1.0 / tileMetres;
        if (q < 0) q = zoom;
        if (c < 0) c = (height / 2.0) / Math.tan(Math.toRadians(NativeGpuRenderer.BUILDING_FOV_DEG) / 2) * tileMetres / unit;
        daVinciUniforms[8] = (float) Math.max(0, r.dbl("TESTAPP_AO_RADIUS", 0.07) * u
                * Math.max(0, 0.125*q-0.875) * Math.max(250, 0.5*c));
        daVinciUniforms[9] = (float) Math.max(0, Math.min(1, r.dbl("TESTAPP_AO_INTENSITY", 0.5)));
        daVinciUniforms[10] = r.dbl("TESTAPP_LIGHTING", 1) > 0 ? 1 : 0;
        daVinciUniforms[11] = r.dbl("TESTAPP_AO", 1) > 0 ? 1 : 0;
        daVinciUniforms[12] = r.dbl("TESTAPP_BUILDING_LOOK", 1) > 0 ? 1 : 0;
        daVinciUniforms[13] = (float) r.dbl("TESTAPP_BUILDING_AMBIENT", 0.745);
        daVinciUniforms[14] = (float) r.dbl("TESTAPP_BUILDING_SUN", 0.186);
        daVinciUniforms[15] = groundRelative ? 1 : 0;
        if (!lightingSet) { System.arraycopy(daVinciUniforms, 0, frameLighting, 0, 16); lightingSet = true; }
    }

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
            if (item.buildingId != 0) byBuilding.remove(item.buildingId);
            if (item.treeIds != null) for (long id : item.treeIds) if (id != 0) byTree.remove(id);
            entries.remove(); perfSwept++;
        }
    }

    // Once per second through the existing DiagLog uploader (same window as the GLES "gl" line).
    private long perfWindow, perfFrames, perfNanos, perfMax, perfTiles, perfDraws, perfHeld, perfDeferred, perfEvicted;
    private long perfOffered, perfPublished, perfFailed, perfRejected, perfBusy, perfLodPending, perfSkipped;
    private long perfEmptyFrames, perfEmptyScene, perfPressureResets, perfSwept, perfSliceStops, perfOfferMax, perfBlends, perfLayerDraws;
    private long perfBuildingDraws, perfLayerBuildingDraws, perfSectionTiles, perfMaterialWait, perfTallTiles, perfTinyTiles, perfReload3d;
    private void perf(long spent) {
        perfFrames++; perfNanos += spent; perfMax = Math.max(perfMax, spent);
        perfDraws += main.count; perfLayerDraws += layer.count; perfDeferred += deferredThisFrame;
        perfBuildingDraws += mainBuildings.count; perfLayerBuildingDraws += layerBuildings.count;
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
        // Step 7b 3D line (separate record so vkmap stays under one DiagLog record).
        if (lastMode3d || perfBuildingDraws + perfLayerBuildingDraws + perfReload3d > 0)
            DiagLog.log(String.format(java.util.Locale.US,
                    "vkmap3d frames=%d terrain=%d bldgDraws/f=%.1f layerBldgDraws/f=%.1f sectionTiles=%d matWaitTiles=%d tallTiles=%d"
                    + " tinyTiles=%d keptBuildingDraws=%d reload3d=%d pending3d=%d buildingIds=%d rising=%d",
                    perfFrames, terrain ? 1 : 0, (double) perfBuildingDraws / perfFrames, (double) perfLayerBuildingDraws / perfFrames,
                    perfSectionTiles, perfMaterialWait, perfTallTiles, perfTinyTiles, perfKeptBuildingDraws, perfReload3d, pending3d,
                    byBuilding.size(), buildingRising ? 1 : 0));
        // Step 7d: the GLES treeDiag fields, once per second while trees were seen (auto-uploaded DiagLog line).
        if (treeTilesSeen + treeGroupsDrawn + treeGroupsPending > 0)
            DiagLog.log("vktree v=1 tilesSeen=" + treeTilesSeen + " tileErrors=" + treeTileErrors + " groupsDrawn=" + treeGroupsDrawn
                    + " instancesDrawn=" + treeInstancesDrawn + " pending=" + treeGroupsPending + " lod=" + treeLodDraws[0] + "/"
                    + treeLodDraws[1] + "/" + treeLodDraws[2] + " meshes=" + treeMeshes.size() + " treeIds=" + byTree.size()
                    + " farSkip=" + perfFarTreeSkip + " " + TreeAssets.INSTANCE.diag()
                    + (treeFirstError.isEmpty() ? "" : " firstTileErr=" + treeFirstError));
        treeGroupsDrawn = treeInstancesDrawn = treeGroupsPending = perfFarTreeSkip = 0;
        Arrays.fill(treeLodDraws, 0);
        perfBuildingDraws = perfLayerBuildingDraws = perfSectionTiles = perfMaterialWait = perfTallTiles = perfTinyTiles = 0;
        perfReload3d = perfKeptBuildingDraws = 0;
        perfWindow = now; perfFrames = perfNanos = perfMax = perfTiles = perfDraws = perfDeferred = perfHeld = 0;
        perfOffered = perfPublished = perfFailed = perfRejected = perfBusy = perfLodPending = perfSkipped = 0;
        perfEmptyFrames = perfEmptyScene = perfSwept = perfSliceStops = perfOfferMax = perfBlends = perfLayerDraws = 0;
        perfSceneFades = perfCoverFades = perfFadeUnderMiss = 0;
        perfHoldFrames = perfHoldSwitches = perfHoldTimeouts = perfHoldNoCover = perfHoldWaitTiles = 0;
    }
}
