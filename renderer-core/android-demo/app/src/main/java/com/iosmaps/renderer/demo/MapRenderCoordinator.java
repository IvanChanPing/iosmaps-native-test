package com.iosmaps.renderer.demo;

import com.iosmaps.renderer.demo.MapScene.Scene;
import com.iosmaps.renderer.demo.MapScene.Tile;
import java.util.IdentityHashMap;

/** Purpose: share the existing map coverage, fades, building retention and preload policy.
 * Invocation: one backend render owner invokes the inherited frame-planning methods.
 * Contract: one coordinator per backend generation; only immutable scenes cross threads.
 * prepare must preserve the backend's upload budget and pin resources used this frame;
 * true means this tile can draw now (including the existing distant-building fallback),
 * never merely that an upload has been queued. ready3d checks full preload readiness.
 * API handles, submission, destruction and CPU-release/reload callbacks stay in the backend.
 * Context-loss reset discards coverage references exactly as before; no policy timings change.
 * Visual: the existing complete-cohort switch, shared fade and near/far building behavior.
 * Verification: host parsing, symbol-based type comparison and existing real-data checks;
 * Android presentation is exercised separately in the later CI/phone test.
 */
abstract class MapRenderCoordinator {
    int width, height;
    int deferredThisFrame;
    boolean terrain;

    /** Purpose/Invocation: bounded backend preparation during cohort/render planning.
     * Contract: render-owner-only, idempotent for resident tiles, preserving readiness
     * and current-frame residency. Verification: GLES implementation retained unchanged. */
    abstract boolean prepare(Tile tile, Scene scene);

    /** Purpose/Invocation: observe required 3D resources for the host's tilt preload gate.
     * Contract: false for missing data/resources/materials; no queued-ticket promotion.
     * Verification: original GLES token/material predicate retained in ready3d. */
    abstract boolean ready3d(Tile tile);

    // Purpose: preserve retained GPU geometry while sampling the selected palette and units.
    // Invocation: one selected exact/fallback tile in the immutable scene.
    // Contract: Apple mode samples immutable conditional variants; current mode keeps
    // the earlier base colors. Width/color sampling never changes packed path topology.
    // Inherited limits: style zoom uses the prior 256-point-tile estimate, current
    // road groups keep feature order while Apple mode sorts within layer by PID104,
    // and widths are treated as points. PINE surfaces retain PID104
    // order after roads; native cross-layer ordering is not established. Lane widths
    // retain the prior metre interpretation and solid rendering of all lane kinds;
    // the absent native dash/double textures are not invented here. White crosswalks
    // retain the prior half-period affine stripe hypothesis and user-chosen colour.
    // See docs/IOSMAPS_RENDERER_IOS_LOOK_PLAN_CLAUDE.md for these preexisting limits.
    // Verification: formulas compared to preimage NativeMapView painter owners.
    java.util.List<Tile> lastDrawn = java.util.Collections.emptyList();
    /** Tile cross-fade: parked 2026-12-01 (build-10 log 10-20 ms, worst 107.6 ms per fading frame), user liked it and
     *  felt no lag; re-enabled 2026-12-03 on request, live key TESTAPP_TILE_FADE_MS (0 = off). */
    long fadeNs = 300_000_000L;
    static final java.util.ArrayList<Tile> NO_TILES = new java.util.ArrayList<>(0);
    static final long FADE_NS = 300_000_000L;
    static final android.view.animation.PathInterpolator FADE_EASE =
            new android.view.animation.PathInterpolator(0f, 0f, 0.25f, 1f);
    static final class Fade {
        long start = -1; final java.util.List<Tile> under;
        Fade(java.util.List<Tile> under) { this.under = under; }
    }
    final IdentityHashMap<NativeMapGeometry, Fade> fades = new IdentityHashMap<>();
    java.util.List<Tile> prevTiles;
    final IdentityHashMap<NativeMapGeometry, Boolean> prevGeometries = new IdentityHashMap<>();
    double prevX0, prevY0, prevX1, prevY1;
    java.util.ArrayList<Tile> classifyFades(Scene s, long now) {
        java.util.ArrayList<Tile> fading = new java.util.ArrayList<>();
        IdentityHashMap<NativeMapGeometry, Boolean> present = new IdentityHashMap<>();
        double hw = width / 2.0 / s.unit, hh = height / 2.0 / s.unit;
        for (Tile t : s.tiles) {
            present.put(t.geometry, Boolean.TRUE);
            Fade f = fades.get(t.geometry);
            if (f == null && prevTiles != null && !prevGeometries.containsKey(t.geometry)) {
                double x0 = t.x + t.left * t.span, x1 = t.x + t.right * t.span;
                double y0 = t.y + t.top * t.span, y1 = t.y + t.bottom * t.span;
                double nowArea = overlap(x0, y0, x1, y1, s.x - hw, s.y - hh, s.x + hw, s.y + hh);
                double before = overlap(x0, y0, x1, y1, prevX0, prevY0, prevX1, prevY1);
                if (nowArea > 0 && before >= 0.5 * nowArea) {
                    java.util.ArrayList<Tile> under = new java.util.ArrayList<>();
                    for (Tile p : prevTiles) {
                        double px0 = p.x + p.left * p.span, px1 = p.x + p.right * p.span;
                        double py0 = p.y + p.top * p.span, py1 = p.y + p.bottom * p.span;
                        double ix0 = Math.max(x0, px0), ix1 = Math.min(x1, px1), iy0 = Math.max(y0, py0), iy1 = Math.min(y1, py1);
                        if (ix1 <= ix0 || iy1 <= iy0 || p.geometry == t.geometry) continue;
                        under.add(new Tile(p.geometry, p.x, p.y, p.span, (float) ((ix0 - p.x) / p.span),
                                (float) ((iy0 - p.y) / p.span), (float) ((ix1 - p.x) / p.span), (float) ((iy1 - p.y) / p.span)));
                    }
                    f = new Fade(under);
                    fades.put(t.geometry, f);
                }
            }
            if (f != null) fading.add(t);
        }
        fades.keySet().retainAll(present.keySet());
        return fading;
    }
    static double overlap(double ax0, double ay0, double ax1, double ay1, double bx0, double by0, double bx1, double by1) {
        double w = Math.min(ax1, bx1) - Math.max(ax0, bx0), h = Math.min(ay1, by1) - Math.max(ay0, by0);
        return w > 0 && h > 0 ? w * h : 0;
    }
    void rememberFrame(Scene s, java.util.List<Tile> visible) {
        prevTiles = visible; prevGeometries.clear();
        for (Tile t : visible) prevGeometries.put(t.geometry, Boolean.TRUE);
        double hw = width / 2.0 / s.unit, hh = height / 2.0 / s.unit;
        prevX0 = s.x - hw; prevX1 = s.x + hw; prevY0 = s.y - hh; prevY1 = s.y + hh;
    }
    long perfHeld, perfFadeUnderMiss, perfHoldFrames, perfHoldSwitches, perfHoldTimeouts, perfHoldNoCover;
    long perfHoldMixed;   // frames the old view was kept whole because the new plan was a per-tile mix
    long perfCoverFades, perfEmptyFrames, perfEmptyScene, perfEmptyNoFade;
    long perfHoldWaitTiles, perfHoldDataWaitTiles, perfHoldGpuWaitTiles, perfHoldTargets, perfSceneFades;

    /** Purpose: wait for the desired visible cohort, not a resolved list containing ready fallbacks.
     * Invocation: one pre-pass per vector GL frame; required exact data and prepare's full GPU readiness
     * must both pass before promotion. CPU/name arrivals do not restart a target's monotonic deadline.
     * Contract: TESTAPP_SCENE_HOLD_MS (1500, 0 disables) releases a pending generation once; uploads retain
     * their existing budget. Superseding targets discard pending membership, never freeze the camera.
     * Uncovered pan edges draw incoming fallbacks below the retained cohort. Startup/timeout remains progressive.
     * Visual: zoom replacement has one shared TESTAPP_TILE_FADE_MS (300) clock, including 3D geometry.
     * Verification: source/parser and host invariant checks; phone pixels, timing and memory remain untested. */
    Tile[] complete;
    Tile[] transitionFrom;
    Object holdTarget;
    long holdSince, transitionStart;
    int holdMode = -1;
    boolean holdAppleColors, holdReleased, holdComplete, sceneFadeEnabled;
    Scene holdOrSwitch(Scene incoming) {
        long now = System.nanoTime();
        if (holdMode != incoming.mode || holdAppleColors != incoming.appleColors) {
            resetSceneHold(); holdMode = incoming.mode; holdAppleColors = incoming.appleColors;
        }
        if (!sceneFadeEnabled || now - transitionStart >= fadeNs) transitionFrom = null;
        if (incoming.demand == null || incoming.mode == NativeMapView.MODE_FLYOVER) return incoming;
        if (holdTarget != incoming.demand.target) {
            holdTarget = incoming.demand.target; holdSince = now;
            holdReleased = false; holdComplete = false; perfHoldTargets++;
        }
        double holdMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_SCENE_HOLD_MS", 1500d);
        java.util.ArrayList<Tile> waiting = new java.util.ArrayList<>();
        for (Tile t : incoming.required) {
            if (t.geometry == null) { waiting.add(t); perfHoldDataWaitTiles++; }
            else if (!prepare(t, incoming)) { waiting.add(t); perfHoldGpuWaitTiles++; }
        }
        perfHoldWaitTiles += waiting.size();
        boolean drawsReady = true;
        for (Tile t : incoming.tiles) if (!prepare(t, incoming)) drawsReady = false;
        if (waiting.isEmpty() && drawsReady && (transitionFrom == null || sameTiles(complete, incoming.tiles))) {
            if (!sameTiles(complete, incoming.tiles) && complete != null && sceneFadeEnabled && !holdReleased) {
                transitionFrom = heldTiles(incoming); transitionStart = now; perfSceneFades++;
            }
            if (!holdComplete) { perfHoldSwitches++; holdComplete = true; }
            complete = incoming.tiles;
            return incoming;
        }
        boolean expired = !Double.isFinite(holdMs) || !(holdMs > 0d)
                || now - holdSince >= (long) (holdMs * 1_000_000d);
        if (holdReleased || expired) {
            if (!holdReleased && Double.isFinite(holdMs) && holdMs > 0d) perfHoldTimeouts++;
            holdReleased = true; complete = null; transitionFrom = null;
            return incoming;
        }
        deferredThisFrame++; // includes missing CPU data: keep the hold deadline observable without tile callbacks
        if (complete == null) {
            if (drawsReady && incoming.tiles.length > 0) complete = incoming.tiles;
            return incoming;
        }
        if (!covers(complete, waiting)) {
            perfHoldNoCover++;
            // All one level or all another (user 2026-12-08): when the old view cannot cover the new one, show the incoming
            // view whole (TileStore made it one uniform stand-in level) instead of old tiles plus new stand-ins at the edges.
            if (TileStore.uniformCover() && drawsReady && incoming.tiles.length > 0) {
                if (incoming.demand.uniformUp != -1) {
                    // Cross-fade the whole picture (Claude 2026-12-08, user: "how do they DO that... take the best ideas
                    // from every product"). Sources read: Leaflet GridLayer fades each new tile in over 200 ms while the
                    // old level stays underneath; OpenLayers Tile.js transition=250 ms easeIn, keeping the fallback
                    // beneath the fading tile (renderer/canvas/TileLayer.js); MapLibre raster fade 300 ms; Google patent
                    // US8937627 switches all tiles together once the new level is complete. This uncovered (zoom-out)
                    // swap used to pop with no fade; it now runs the existing whole-scene TESTAPP_TILE_FADE_MS fade from
                    // the old view. A fade already running is kept (no restart mid-fade). Diag: gl coverFades.
                    if (sceneFadeEnabled && transitionFrom == null && complete != null && !sameTiles(complete, incoming.tiles)) {
                        transitionFrom = complete; transitionStart = now; perfSceneFades++; perfCoverFades++;
                    }
                    complete = incoming.tiles; return incoming;
                }
                // Zoom-out (Claude 2026-12-08, user: "zoom out also needs to switch all at once, not one tile at a time";
                // phone log 006e428 48.1-49.0 s: holdNoCover 20 of 31 frames). Zooming out, the old view never covers the
                // new one and no single coarser level is complete yet, so the incoming plan is a per-tile mix (uniformUp
                // -1) and swapping to it showed tiles arriving one by one. Like iOS PendingSceneLogic, keep showing the old
                // view whole (no new pieces at its edges) until a one-level plan exists, then swap at once (above). The
                // TESTAPP_SCENE_HOLD_MS timeout above still releases it. Diag: gl holdMixed.
                boolean oldReady = true;
                for (Tile t : complete) if (!prepare(t, incoming)) { oldReady = false; break; }
                if (oldReady) { perfHoldMixed++; perfHoldFrames++; return new Scene(incoming, complete); }
            }
        }
        for (Tile t : complete) if (!prepare(t, incoming)) return incoming;   // complete view must still be drawable
        perfHoldFrames++;
        return new Scene(incoming, heldTiles(incoming));
    }
    /** Purpose/Invocation: retain old coverage while adding exposed pan edges underneath, for holds and fades.
     * Contract: use the existing union test; never admit a covered replacement early. Camera stays incoming.
     * Visual: new edge fallbacks remain visible. Verification: host source checks; device pan test pending. */
    Tile[] heldTiles(Scene incoming) {
        java.util.ArrayList<Tile> held = new java.util.ArrayList<>(complete.length + 4);
        java.util.List<Tile> completeList = java.util.Arrays.asList(complete);
        for (Tile t : incoming.tiles) if (!coveredBy(t, completeList)) held.add(t);   // ready or not: per-tile no-flash path
        java.util.Collections.addAll(held, complete);
        return held.toArray(new Tile[0]);
    }
    /** Purpose/Invocation: compare presented cohorts before starting a shared transition.
     * Contract: metadata-only copies retain gpuId; names cannot restart identical geometry/clips.
     * Verification: actual publication/caller review and host source checks; UI pending. */
    static boolean sameTiles(Tile[] a, Tile[] b) {
        if (a == b) return true;
        if (a == null || b == null || a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) {
            Tile x = a[i], y = b[i];
            if (x.geometry.gpuId != y.geometry.gpuId || x.x != y.x || x.y != y.y || x.span != y.span
                    || x.left != y.left || x.top != y.top || x.right != y.right || x.bottom != y.bottom) return false;
        }
        return true;
    }
    /** Purpose/Invocation: discard presentation references on context loss or mode/palette changes.
     * Contract: no GPU calls; old names cannot seed a new context's fade. Verification: lifecycle source review. */
    void resetSceneHold() {
        complete = transitionFrom = null; holdTarget = null; holdSince = transitionStart = 0;
        holdReleased = holdComplete = false; holdMode = -1;
        lastDrawn = java.util.Collections.emptyList(); prevTiles = null; prevGeometries.clear(); fades.clear();
    }
    /** True when every waiting tile's area is covered by the union of the tiles in {@code view}.
     *  Fix 2026-12-04 (user video 01:47:41, 4.4-4.6 s, rotated pinch): the old test required {@code view} to fill its
     *  whole bounding rectangle. A rotated view's tile set is an L/staircase shape, never a full rectangle, so the
     *  whole-view hold was refused every time (log holdFrames=0) and each tile faded in on its own: a pale half-faded
     *  tile with a slanted (rotated) edge next to the old view. Now the exact union is tested (rectangle subtraction). */
    static boolean covers(Tile[] view, java.util.List<Tile> waiting) {
        if (view.length == 0) return false;
        java.util.List<Tile> list = java.util.Arrays.asList(view);
        for (Tile t : waiting) if (!coveredBy(t, list)) return false;
        return true;
    }
    /** World-space area of {@code t} (its clip) lies inside the union of the clips of {@code view}. */
    static boolean coveredBy(Tile t, java.util.List<Tile> view) {
        java.util.ArrayList<double[]> rest = new java.util.ArrayList<>();
        rest.add(new double[] { t.x + t.left * t.span, t.y + t.top * t.span, t.x + t.right * t.span, t.y + t.bottom * t.span });
        double eps = t.span * 1e-9;
        for (Tile v : view) {
            if (rest.isEmpty()) return true;
            double vx0 = v.x + v.left * v.span, vy0 = v.y + v.top * v.span, vx1 = v.x + v.right * v.span, vy1 = v.y + v.bottom * v.span;
            java.util.ArrayList<double[]> next = new java.util.ArrayList<>();
            for (double[] r : rest) {
                if (vx1 <= r[0] + eps || vx0 >= r[2] - eps || vy1 <= r[1] + eps || vy0 >= r[3] - eps) { next.add(r); continue; }
                // r minus v: up to four strips (left, right, top, bottom of the overlap)
                double ix0 = Math.max(r[0], vx0), ix1 = Math.min(r[2], vx1), iy0 = Math.max(r[1], vy0), iy1 = Math.min(r[3], vy1);
                if (ix0 - r[0] > eps) next.add(new double[] { r[0], r[1], ix0, r[3] });
                if (r[2] - ix1 > eps) next.add(new double[] { ix1, r[1], r[2], r[3] });
                if (iy0 - r[1] > eps) next.add(new double[] { ix0, r[1], ix1, iy0 });
                if (r[3] - iy1 > eps) next.add(new double[] { ix0, iy1, ix1, r[3] });
            }
            rest = next;
        }
        return rest.isEmpty();
    }   // fadeUnderMiss: fading-tile predecessors that could not draw (= background showed)
    // Distance detail (Claude 2026-12-08, user: "far tiles at tilt should be treated as if they were even farther away ...
    // not change what tile we use but how detailed it is drawn"). MapLibre tile_cover.cpp (TileLodMode::Distance) compares
    // camera-to-tile with camera-to-centre distance; here depthScale = screen size of the tile's NEAREST corner relative to
    // the screen centre (camera as TileLod.project: D = (h/2)/tan(fov/2), den = D + sin(pitch) * forward offset).
    // 1 straight down, < 1 toward the horizon, > 1 below the centre. Effective zoom = style zoom + log2(depthScale).
    double depthScale(Scene s, Tile tile) {
        if (s.pitch <= 0f) return 1;
        double d = (height / 2.0) / Math.tan(Math.toRadians(NavProjection.FOV_DEG) / 2);
        double sb = Math.sin(s.bearing), cb = Math.cos(s.bearing), minUp = Double.MAX_VALUE;
        for (int i = 0; i < 4; i++) {
            double wx = tile.x + ((i == 1 || i == 2) ? tile.span : 0), wy = tile.y + (i >= 2 ? tile.span : 0);
            double ox = (wx - s.x) * s.unit, oyUp = -(wy - s.y) * s.unit;
            minUp = Math.min(minUp, sb * ox + cb * oyUp);
        }
        double den = d + Math.sin(s.pitch) * minUp;
        return den <= d * 1e-3 ? 1e3 : d / den;
    }
    // Full 3D street detail (raised sidewalks, kerbs, 3D crosswalks) only where the effective zoom is at least
    // TESTAPP_DETAIL_MIN_DRAW_Z (default 15, same line as buildings); farther tiles draw the flat versions of the same
    // roads/paths/sidewalks over the 3D ground. Which tiles are used is unchanged.
    boolean nearDetail(Scene s, Tile tile) {
        double z = Math.log(16.0 * s.unit / s.density) / Math.log(2) + Math.log(depthScale(s, tile)) / Math.log(2);
        return z >= com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_DETAIL_MIN_DRAW_Z", 15d);
    }
    // Existing buildings never vanish while the view changes (Claude 2026-12-08, user: "when zoom and pan sometimes the
    // building layer would disappear and then reappear ... I don't want the existing buildings to disappear").
    // VERIFIED cause (phone log 2026-12-08 12:34Z, build 60eeb44, 3D): cacheDiag uniformUp=2 at 90.4 s and 97.5 s = the
    // whole view was drawn from stand-in tiles two levels coarser (z12) while z14 loaded; Apple 3D buildings exist only on
    // z14 tiles (NativeTileClient BUILDING_MAP_LEVEL), so every building left the screen until the switch back.
    // How others do it: 3DTilesRenderer LRUCache.markUsed keeps every tile still in use from eviction, and Cesium keeps
    // rendering already-loaded tiles until their replacements are ready ("would cause a part of the model ... to suddenly
    // vanish, only to reappear a moment later"); MapLibre retains loaded tiles while replacements load.
    // Here: a tile whose buildings drew last frame keeps drawing ITS BUILDINGS (and trees) while no drawn tile with
    // buildings covers its area, it is still on the GPU, and for at most TESTAPP_BUILDING_KEEP_MS (3000; 0 = off).
    // The ground/roads still follow the scene; only the 3D layer is carried over. gl3d keptBuildingDraws/Tiles.
    java.util.ArrayList<Tile> keptBuildings = new java.util.ArrayList<>();
    final java.util.IdentityHashMap<NativeMapGeometry, Long> buildingMissingSince = new java.util.IdentityHashMap<>();
    long perfKeptBuildingDraws;
    java.util.List<Tile> withKeptBuildings(Scene s, java.util.List<Tile> drawn) {
        double keepMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDING_KEEP_MS", 3000d);
        java.util.ArrayList<Tile> withBuildings = new java.util.ArrayList<>();
        for (Tile t : drawn) if (t.geometry != null && (terrain ? t.geometry.hasTerrainMesh() : t.geometry.buildings.length > 0)) withBuildings.add(t);
        if (!(keepMs > 0)) { keptBuildings = withBuildings; buildingMissingSince.clear(); return drawn; }
        long now = System.nanoTime();
        java.util.ArrayList<Tile> out = new java.util.ArrayList<>(drawn);
        java.util.ArrayList<Tile> next = new java.util.ArrayList<>(withBuildings);
        java.util.IdentityHashMap<NativeMapGeometry, Boolean> present = new java.util.IdentityHashMap<>();
        for (Tile t : withBuildings) { present.put(t.geometry, Boolean.TRUE); buildingMissingSince.remove(t.geometry); }
        for (Tile k : keptBuildings) {
            if (present.containsKey(k.geometry)) continue;
            boolean covered = false;
            for (Tile t : withBuildings)
                if (t.x <= k.x + 1e-9 && t.y <= k.y + 1e-9 && t.x + t.span >= k.x + k.span - 1e-9 && t.y + t.span >= k.y + k.span - 1e-9) { covered = true; break; }
            if (covered) { buildingMissingSince.remove(k.geometry); continue; }
            Long since = buildingMissingSince.get(k.geometry);
            if (since == null) { since = now; buildingMissingSince.put(k.geometry, since); }
            if (now - since > (long) (keepMs * 1e6)) { buildingMissingSince.remove(k.geometry); continue; }
            if (!prepare(k, s)) { buildingMissingSince.remove(k.geometry); continue; }   // also marks it used: no GPU eviction
            out.add(k); next.add(k); present.put(k.geometry, Boolean.TRUE); perfKeptBuildingDraws++;
        }
        buildingMissingSince.keySet().retainAll(present.keySet());
        keptBuildings = next;
        return out;
    }
    // Purpose (Claude 2026-12-07, user: "buildings appear before the camera tilts"): after each 3D frame, how many of the
    // exact on-screen tiles still lack their 3D layers on the GPU. NativeMapView holds the Map->3D tilt until this is 0.
    volatile int pending3d;
    volatile long frames3d;
    int pending3d() { return pending3d; }
    long frames3d() { return frames3d; }
    void countPending3d(Scene s) {
        int pending = 0;
        for (Tile t : s.required) {
            if (!ready3d(t)) pending++;
        }
        pending3d = pending; frames3d++;
    }
}
