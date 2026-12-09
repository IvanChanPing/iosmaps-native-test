package com.iosmaps.renderer.demo;

import android.content.Context;
import android.widget.FrameLayout;
import android.os.Bundle;
import android.view.GestureDetector;
import android.view.MotionEvent;
import android.view.ScaleGestureDetector;
import android.view.ViewConfiguration;
import java.util.function.Consumer;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;

/**
 * Purpose: embeddable native geometry viewport with finger drag and focal pinch zoom.
 * Invocation: host supplies TileStore; camera/size changes publish visible XYZ keys.
 * Contract: this stable FrameLayout owns input/camera/coverage; one noninteractive
 * rendering child owns its surface/thread through MapGpuBackend. Normal Auto uses GLES;
 * explicit Debug tests can replace it with a diagnostic Vulkan surface. GL owns retained drawing resources, and the
 * existing tile worker prepares immutable paths. Camera uses z12 world tile units.
 * Latest-only snapshots drive on-demand frames, with no animation timer. Resize preserves
 * center and zoom; host saves/restores through Bundle. Limits are demo policy,
 * not recovered Apple camera semantics. TileStore fetches native iOS data only.
 * Visual: pale land, switchable Apple/current polygon, water, road and surface colors, blue points;
 * source styling limitations remain explicit in NativeGpuRenderer's layer owner.
 * Verification: Java parse-only check; actual gestures/rendering await Android build.
 */
public final class NativeMapView extends FrameLayout {
    private volatile MapGpuBackend gpu;
    private final MapBackendController backendController;
    private final android.os.Handler backendUi = new android.os.Handler(android.os.Looper.getMainLooper());
    private long backendGeneration, activeDiagnostic;
    private boolean backendAttached, backendPaused, backendSwitching, replaceRetiredBackend;
    private NavGlLayer.DrawList latestNavigation;
    private float[] latestGlass = new float[0];
    private volatile MapScene.Scene latestScene;
    private Consumer<String> renderErrorListener;
    private String renderFailure;
    private final GestureDetector gestures;
    private final ScaleGestureDetector scales;
    private TileStore tiles;
    private final List<Placement> visible = new ArrayList<>();
    private final List<Placement> drawable = new ArrayList<>();
    private MapScene.Tile[] sceneTiles;
    private List<TileStore.DrawTile> lastCoverage;
    private int coverageLevel = -1, coverageLeft, coverageRight, coverageTop, coverageBottom;
    private int[] coverageLod;   // TileLod {z,rawX,y} triples of the current visible set; null = single-level path
    private boolean refreshQueued;
    private long uiNanosSum, uiNanosMax;   // DEBUG perf: declared before frameRefresh (JLS 8.3.3 forward-reference rule)
    private final Runnable frameRefresh = () -> {
        long started = System.nanoTime();
        refreshQueued = false;
        updateVisible();
        publishFrame();
        long spent = System.nanoTime() - started;   // DEBUG perf: main-thread cost of one camera refresh
        uiNanosSum += spent; uiNanosMax = Math.max(uiNanosMax, spent);
    };
    private double centerX = 1205.5;
    private double centerY = 1539.5;
    private float zoom = 1f;
    private float previousFocusX;
    private float previousFocusY;
    // Camera pitch + 3D button (Claude 2026-12-01; user: "allow it to be tilted but do not always have tilt", "camera tilt
    // can be happening with fingers", and a button that turns the iOS Flyover 3D on/off over the map). pitch is radians,
    // 0 = flat top-down (default, also after restart). Two-finger vertical drag tilts. MAX_PITCH and TILT_DEG_PER_DP are
    // OUR values (Apple's limits not read yet). FOV must equal NativeGpuRenderer.BUILDING_FOV_DEG / tile_gpu kFovDeg (30).
    static final float MAX_PITCH = (float) Math.toRadians(60);
    private static final float TILT_DEG_PER_DP = 0.25f;
    private float pitch;
    // Camera bearing (Claude 5zer 2026-12-02; user: "the ability to spin the camera with fingers"). Radians, 0 = north up.
    // Two-finger twist rotates the map about the fingers' centre once the twist passes ROTATE_START_DEG (so a plain
    // pinch never rotates by accident; then it follows the fingers 1:1). Reset puts it back to 0. Not saved across restarts.
    private float bearing;
    private static final float ROTATE_START_DEG = 12f;
    private boolean rotating; private float rotateAccum, lastAngle;
    private int mode = MODE_MAP;
    private boolean appleColors = true; // UI-owned palette choice, copied into every immutable GL scene.
    private boolean resourceLoading;
    private LiveFlyover live;   // created by the first setMode(MODE_FLYOVER)
    private SatelliteTiles satellite;
    private SatelliteTiles.Placement[] satelliteScene = new SatelliteTiles.Placement[0];
    private final double[] ground = new double[2];
    private final int touchSlop;

    public NativeMapView(Context context) {
        super(context);
        maxZoom = 256f * context.getResources().getDisplayMetrics().density;
        touchSlop = ViewConfiguration.get(context).getScaledTouchSlop();
        DiagLog.log("camera maxZoom=" + maxZoom + " (Apple VKCameraController maximumZoomLevel 21 @256pt tiles)");
        gpu = createGles(backendGeneration);
        // OOM step 2 (2026-12-07): GL thread -> UI thread notices; TileStore drops / re-reads a tile's Java 3D copy.
        addView(gpu.view(), new FrameLayout.LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT));
        backendController = new MapBackendController(context);
        backendController.setBackendChanged(this::reconcileBackend);
        setContentDescription("Native map. Drag to pan. Pinch to zoom.");
        setFocusable(true);

        scales = new ScaleGestureDetector(context,
                new ScaleGestureDetector.SimpleOnScaleGestureListener() {
                    @Override public boolean onScaleBegin(ScaleGestureDetector detector) {
                        pinchedThisGesture = true;
                        previousFocusX = detector.getFocusX();
                        previousFocusY = detector.getFocusY();
                        return true;
                    }
                    @Override public boolean onScale(ScaleGestureDetector detector) {
                        if (pinchTracking) return true;   // two-finger pinch is handled by trackPinch (no dead zone)
                        zoomAnchored(previousFocusX, previousFocusY, detector.getFocusX(), detector.getFocusY(),
                                zoom * detector.getScaleFactor());
                        previousFocusX = detector.getFocusX();
                        previousFocusY = detector.getFocusY();
                        refreshVisible();
                        return true;
                    }
                });
        gestures = new GestureDetector(context, new GestureDetector.SimpleOnGestureListener() {
            @Override public boolean onDown(MotionEvent event) { stopMotion(); return true; }
            @Override public boolean onFling(MotionEvent first, MotionEvent current, float vx, float vy) {
                // No fling after a pinch (Claude 2026-12-01): lifting the fingers at the end of a pinch reports a
                // velocity, and gliding then moved the map past where the fingers left it.
                if (scales.isInProgress() || pinchedThisGesture) return false;
                return startGlide(vx, vy);
            }
            @Override public boolean onScroll(MotionEvent first, MotionEvent current,
                                              float dx, float dy) {
                if (!scales.isInProgress() && current.getPointerCount() == 1) {
                    // Keep the ground point under the finger (tilted camera); pitch 0 = the old dx/unit, dy/unit exactly.
                    groundOffset(current.getX() + dx, current.getY() + dy, ground);
                    double ax = ground[0], ay = ground[1];
                    groundOffset(current.getX(), current.getY(), ground);
                    centerX += (ax - ground[0]) / unit();
                    centerY += (ay - ground[1]) / unit();
                    refreshVisible();
                }
                return true;
            }
            @Override public boolean onDoubleTap(MotionEvent event) {
                zoomAt(2f, event.getX(), event.getY());
                return true;
            }
            @Override public boolean onSingleTapUp(MotionEvent event) {
                performClick();
                return true;
            }
            // Tap on the map (2026-12-06, alternate routes): confirmed single taps only, so double-tap zoom never selects.
            @Override public boolean onSingleTapConfirmed(MotionEvent event) {
                if (tapListener != null && !pinchedThisGesture) tapListener.onTap(event.getX(), event.getY());
                return true;
            }
            // Long-press = choose a destination (nav 2026-12-05): reports the ground point under the finger.
            @Override public void onLongPress(MotionEvent event) {
                if (longPressListener == null || pinchedThisGesture) return;
                double[] ll = screenToLatLng(event.getX(), event.getY());
                if (ll != null) longPressListener.onLongPress(ll[0], ll[1]);
            }
        });
    }

    // Purpose: replace the tile provider without reusing the previous provider's plan.
    // Invocation: MapActivity attaches its TileStore after creating the map view.
    // Contract: UI thread; force window/plan refresh even if XYZ bounds are identical.
    // Visual: the next frame uses the replacement provider's available coverage.
    // Verification: source/parse checks; provider replacement on-device unverified.
    public void setTileStore(TileStore value) {
        tiles = value;
        if (value != null) value.setMode3d(mode == MODE_3D);
        coverageLevel = -1; coverageLod = null;
        lastCoverage = null;
        refreshVisible();
    }
    private double unit() { return 512.0 * zoom; }
    // Apple max zoom (REA VectorKit 2026-12-01): -[VKCameraController maximumZoomLevel] = 21.0 and
    // maximumZoomLevelForTileSize: = 21 + log2(internalTileSize/tileSize). World here = 4096*512*zoom px
    // = 2^21*zoom px; Apple z21 at 256-pt tiles = 256*2^21 pt -> zoom = 256*density. Deeper than the
    // data's deepest level overzooms that level (TileStore.levelFor). Was a hard 64 (= ~z17.2 at 3.5x).
    private final float maxZoom;
    private float clampZoom(float value) {
        return Float.isFinite(value) ? Math.max(1f / 4096f, Math.min(maxZoom, value)) : 1f;
    }

    // Purpose: zoom controls and double tap share one focal-anchor transformation.
    // Invocation: UI thread only; factor must be finite and positive.
    // Contract: preserves the world point beneath the supplied screen coordinate.
    // Verification: source equation review; runtime gesture path unverified.
    public void zoomAt(float factor, float x, float y) {
        if (!Float.isFinite(factor) || factor <= 0) return;
        float base = zooming ? zoomTo : zoom;   // repeated taps stack on the running animation's target
        gliding = false; removeCallbacks(flingStep);
        zoomFrom = zoom; zoomTo = clampZoom(base * factor); zoomFocusX = x; zoomFocusY = y;
        zoomStart = android.os.SystemClock.uptimeMillis();
        zooming = true;
        removeCallbacks(zoomStep);
        postOnAnimation(zoomStep);
    }
    // The original instant focal-anchor zoom, now one animation step.
    private void applyZoomAt(float target, float x, float y) {
        zoomAnchored(x, y, x, y, target);
        refreshVisible();
    }

    public void resetCamera() { stopMotion(); centerX = 1205.5; centerY = 1539.5; zoom = 1f; pitch = 0f; bearing = 0f; refreshVisible(); }
    public void saveCamera(Bundle state) {
        state.putDouble("map.centerX", centerX);
        state.putDouble("map.centerY", centerY);
        state.putFloat("map.zoom", zoom);
    }
    public void restoreCamera(Bundle state) {
        if (state == null) return;
        double x = state.getDouble("map.centerX", 1205.5);
        double y = state.getDouble("map.centerY", 1539.5);
        if (Double.isFinite(x) && Double.isFinite(y)) { centerX = x; centerY = y; }
        zoom = clampZoom(state.getFloat("map.zoom", 1f));
        refreshVisible();
    }

    // Purpose: coalesce tile selection to one pending display-frame callback.
    // Invocation: every pan, pinch, zoom, resize, restore and manifest-level update.
    // Contract: UI thread; camera values change immediately, selection reads the latest
    // values before drawing. Detached views schedule nothing; attachment refreshes them.
    // Visual: gestures keep their focal point; no timer or extra animation is introduced.
    // Verification: source/parse checks only; Android frame timing remains unverified.
    public void refreshVisible() {
        if (refreshQueued || !isAttachedToWindow()) return;
        refreshQueued = true;
        postOnAnimation(frameRefresh);
    }

    // Purpose: reuse tile placements until the geographic window or coverage changes.
    // Invocation: frameRefresh, after coalescing camera and tile-arrival notifications.
    // Contract: row-major coverage keys stay stable during sub-tile pans; a separate
    // center-first list preserves fetch priority. Spare cache slots warm a one-tile
    // border after all visible requests; coverage remains restricted to visible keys.
    // Raw X bounds distinguish world wraps; prefetch never enlarges the cache.
    // TileStore changes plan identity on data-generation changes, replacing stale pins.
    // Visual: existing exact/fallback clips and all drawing/style routines are preserved.
    // Verification: source/parse checks only; device rendering and smoothness unverified.
    private void updateVisible() {
        centerX = ((centerX % 4096.0) + 4096.0) % 4096.0;
        centerY = Math.max(0, Math.min(4096.0, centerY));
        if (tiles != null && getWidth() > 0 && getHeight() > 0) {
            // Visible ground window (Claude 2026-12-01 pitch): bounding box of the 4 screen corners projected onto the
            // ground, as screen-offset px from the centre. Pitch 0 gives exactly -+width/2, -+height/2 (the old window).
            double exL = Double.MAX_VALUE, exR = -Double.MAX_VALUE, exT = Double.MAX_VALUE, exB = -Double.MAX_VALUE;
            for (int corner = 0; corner < 4; corner++) {
                groundOffset((corner & 1) == 0 ? 0 : getWidth(), (corner & 2) == 0 ? 0 : getHeight(), ground);
                exL = Math.min(exL, ground[0]); exR = Math.max(exR, ground[0]);
                exT = Math.min(exT, ground[1]); exB = Math.max(exB, ground[1]);
            }
            // Purpose: reuse the exact vector ground-window/LOD calculation for raster tiles.
            // Invocation: Satellite camera updates. Contract: only advertised level set differs;
            // no vector loads/draws in pure satellite. Verification: source branch review.
            if ((mode == MODE_SATELLITE || (mode == MODE_FLYOVER && flyoverSatelliteGround())) && satellite == null) {
                satellite = new SatelliteTiles(tiles.satelliteSource(), new java.io.File(getContext().getCacheDir(), "satellite-jpeg"),
                        () -> post(this::refreshVisible), this::requestRender);
                gpu.setSatellite(satellite);
            }
            int desired = (int) Math.floor(12 + Math.log(zoom) / Math.log(2));
            // Purpose (Claude 2026-12-07): Flyover ground = satellite photos. iOS Flyover is the satellite 3D view, so
            // where no Flyover mesh exists or has loaded yet the ground is imagery, never the standard map. Live hook
            // FLYOVER_SATELLITE_GROUND (1 on, 0 = old vector ground). Vector tiles still load below for road names.
            // Raster placements use the satellite manifest level and are sent centre-first like pure Satellite.
            // TILE-HEIGHT REWORK (2026-12-07): the raster tile window is the flat-ground footprint of the screen (exL..exB); with terrain
            // high ground near the horizon can need tiles outside it.
            if (mode == MODE_FLYOVER && satellite != null && flyoverSatelliteGround()) {
                int sz = satellite.levelFor(desired), sExtent = 1 << sz;
                double sSpan = Math.scalb(1.0, 12 - sz);
                int sl = (int) Math.floor((centerX + exL / unit()) / sSpan), sr = (int) Math.floor((centerX + exR / unit()) / sSpan);
                int st = Math.max(0, (int) Math.floor((centerY + exT / unit()) / sSpan));
                int sb = Math.min(sExtent - 1, (int) Math.floor((centerY + exB / unit()) / sSpan));
                List<SatelliteTiles.Placement> placed = new ArrayList<>();
                for (int y = st; y <= sb; y++) for (int x = sl; x <= sr; x++)
                    placed.add(new SatelliteTiles.Placement(new TileKey(sz, Math.floorMod(x, sExtent), y), x * sSpan, y * sSpan, sSpan));
                final double cx = centerX, cy = centerY, half = sSpan / 2;
                placed.sort((a, b) -> Double.compare(Math.hypot(a.x + half - cx, a.y + half - cy), Math.hypot(b.x + half - cx, b.y + half - cy)));
                List<TileKey> rasterKeys = new ArrayList<>(placed.size());
                for (SatelliteTiles.Placement p : placed) rasterKeys.add(p.key);
                satelliteScene = placed.toArray(new SatelliteTiles.Placement[0]);
                satellite.plan(rasterKeys);
            }
            int z = mode == MODE_SATELLITE ? satellite.levelFor(desired) : tiles.levelFor(desired);
            int extent = 1 << z;
            double span = Math.scalb(1.0, 12 - z);
            int left = (int) Math.floor((centerX + exL / unit()) / span);
            int right = (int) Math.floor((centerX + exR / unit()) / span);
            int top = Math.max(0, (int) Math.floor((centerY + exT / unit()) / span));
            int bottom = Math.min(extent - 1, (int) Math.floor((centerY + exB / unit()) / span));
            // Per-tile detail (Claude 2026-12-07, user: "the lag"): tilted far ground uses coarser tiles, iOS FlatTileSelector
            // rule (TileLod). Flat camera = identical grid. Live hooks TESTAPP_TILE_LOD (1 on / 0 = old single level),
            // TESTAPP_TILE_LOD_BIAS (0 = iOS default; higher = coarser). Satellite keeps its own single raster level.
            int[] lodKeys = null;
            // Buildings to the horizon (Claude 2026-12-07, user choice): buildings exist only on the finest (z14) tiles, so
            // coarse far tiles cut them off mid-screen. In 3D at style zoom >= TESTAPP_BUILDINGS_HORIZON_Z (default 15, the
            // same scale as Google's zoom; Google shows 3D buildings from 17) every visible tile stays at the finest level -
            // host count: <= 10 tiles at zoom 15+ pitch 60 (vs 30-48 at ~13.6, the lag case, which keeps per-tile LOD).
            double styleZoom = Math.log(16.0 * unit() / getResources().getDisplayMetrics().density) / Math.log(2);
            boolean buildingsToHorizon = mode == MODE_3D
                    && styleZoom >= buildingsHorizonZ();
            // 2026-12-08: 006e428 briefly defaulted this off; the user clarified "you should be on 15 or more for buildings",
            // so it is back at 15 and NativeGpuRenderer.drawBuildingPass draws no buildings below TESTAPP_BUILDINGS_MIN_Z (15).
            if (mode != MODE_SATELLITE && !buildingsToHorizon
                    && com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TILE_LOD", 1d) >= 0.5) {
                java.util.TreeSet<Integer> available = new java.util.TreeSet<>();
                for (int d = 0; d <= z; d++) { int lv = tiles.levelFor(d); if (lv <= z) available.add(lv); }
                available.add(z);
                int[] levels = new int[available.size()];
                int li = 0; for (int lv : available) levels[li++] = lv;
                List<int[]> picked = TileLod.select(levels, centerX, centerY, unit(), getWidth(), getHeight(), pitch, bearing,
                        NativeGpuRenderer.BUILDING_FOV_DEG, centerX + exL / unit(), centerY + exT / unit(),
                        centerX + exR / unit(), centerY + exB / unit(),
                        com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TILE_LOD_BIAS", 0d));
                lodKeys = new int[picked.size() * 3];
                int bl = Integer.MAX_VALUE, br = Integer.MIN_VALUE, bt = Integer.MAX_VALUE, bb = Integer.MIN_VALUE;
                for (int i = 0; i < picked.size(); i++) {
                    int[] p = picked.get(i);
                    lodKeys[3 * i] = p[0]; lodKeys[3 * i + 1] = p[1]; lodKeys[3 * i + 2] = p[2];
                    if (p[0] == z) { bl = Math.min(bl, p[1]); br = Math.max(br, p[1]); bt = Math.min(bt, p[2]); bb = Math.max(bb, p[2]); }
                }
                if (bl <= br) { left = bl; right = br; top = bt; bottom = bb; }   // neighbour prefetch rings only the finest tiles
            }
            boolean windowChanged = lodKeys != null ? !java.util.Arrays.equals(lodKeys, coverageLod)
                    : coverageLod != null || z != coverageLevel || left != coverageLeft
                    || right != coverageRight || top != coverageTop || bottom != coverageBottom;
            if (windowChanged) {
                visible.clear();
                if (lodKeys != null) {
                    for (int i = 0; i < lodKeys.length; i += 3) {
                        int lz = lodKeys[i], lx = lodKeys[i + 1], ly = lodKeys[i + 2];
                        double lspan = Math.scalb(1.0, 12 - lz);
                        visible.add(new Placement(new TileKey(lz, Math.floorMod(lx, 1 << lz), ly), lx * lspan, ly * lspan, lspan));
                    }
                } else for (int y = top; y <= bottom; y++) for (int x = left; x <= right; x++) {
                    int wrapped = Math.floorMod(x, extent);
                    visible.add(new Placement(new TileKey(z, wrapped, y), x * span, y * span, span));
                }
                coverageLod = lodKeys;
                coverageLevel = z;
                coverageLeft = left; coverageRight = right;
                coverageTop = top; coverageBottom = bottom;
            }
            List<Placement> priority = new ArrayList<>(visible);
            priority.sort((a, b) -> Double.compare(a.distance(centerX, centerY), b.distance(centerX, centerY)));
            LinkedHashSet<TileKey> keys = new LinkedHashSet<>();
            for (Placement placement : priority) keys.add(placement.key);
            List<TileKey> visibleKeys = new ArrayList<>(keys);
            if (mode == MODE_SATELLITE) {
                satelliteScene = new SatelliteTiles.Placement[visible.size()];
                for (int i = 0; i < visible.size(); i++) {
                    Placement p = visible.get(i);
                    satelliteScene[i] = new SatelliteTiles.Placement(p.key, p.x, p.y, p.span);
                }
                satellite.plan(visibleKeys);
                drawable.clear(); sceneTiles = null; lastCoverage = null;
                return;
            }
            // Zoomed-out prefetch (Claude 2026-12-01, MapLibre DEFAULT_PREFETCH_ZOOM_DELTA = 4): after the
            // visible tiles, load the few tiles covering the view 4 levels out. Apple's fallback
            // (native_coverage.hpp, up to 5 ancestors) then always has something to draw while detail loads.
            List<TileKey> primary = new ArrayList<>(visibleKeys);
            List<TileKey> standIn = new ArrayList<>();   // the coarse levels below: normal priority (TileStore stand-in keys)
            // Two levels (z-2 then z-4): zooming out shows a sharper stand-in sooner; both are inside Apple's
            // 5-ancestor fallback. levelFor maps to the manifest's real levels (style 1: 1-8,10,12,14).
            for (int prefetchZ : new int[] {tiles.levelFor(z - 2), tiles.levelFor(z - 4)})
            if (prefetchZ < z) {
                int pExtent = 1 << prefetchZ;
                double pSpan = Math.scalb(1.0, 12 - prefetchZ);
                int pl = (int) Math.floor((centerX + exL / unit()) / pSpan);
                int pr = (int) Math.floor((centerX + exR / unit()) / pSpan);
                int pt = Math.max(0, (int) Math.floor((centerY + exT / unit()) / pSpan));
                int pb = Math.min(pExtent - 1, (int) Math.floor((centerY + exB / unit()) / pSpan));
                for (int y = pt; y <= pb; y++) for (int x = pl; x <= pr; x++) {
                    TileKey key = new TileKey(prefetchZ, Math.floorMod(x, pExtent), y);
                    if (!primary.contains(key)) { primary.add(key); standIn.add(key); }
                }
                // Coarse ring (Claude 2026-12-08, user: fast zoom-out to an area never loaded went blank). MapLibre's
                // pan tiles (tile_pyramid.cpp) cover only the view 4 levels out, so a zoom-out wider than that view shows
                // background. Google US9569463B1: pre-fetch radius grows at coarser zoom levels while the amount of data
                // stays constant. So only the coarsest prefetch level also loads a ring of tiles around the view; after
                // the cover, so it never delays it. Hook TESTAPP_STANDIN_RING (tiles of ring, 0 = off).
                int ringN = prefetchZ == tiles.levelFor(z - 4)
                        ? (int) Math.max(0, com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_STANDIN_RING", 1d)) : 0;
                for (int y = Math.max(0, pt - ringN); y <= Math.min(pExtent - 1, pb + ringN); y++)
                for (int x = pl - ringN; x <= pr + ringN; x++) {
                    if (x >= pl && x <= pr && y >= pt && y <= pb) continue;
                    TileKey key = new TileKey(prefetchZ, Math.floorMod(x, pExtent), y);
                    if (!primary.contains(key)) { primary.add(key); standIn.add(key); }
                }
            }
            List<TileKey> planned = TileRequestPlan.withBorder(primary, z, left, right, top, bottom,
                    centerX, centerY, span, tiles.requestCapacity());
            java.util.HashSet<TileKey> primarySet = new java.util.HashSet<>(primary);
            List<TileKey> ring = new ArrayList<>();   // the one-tile border withBorder added (normal priority, Forbid-Holes style)
            for (TileKey k : planned) if (!primarySet.contains(k)) ring.add(k);
            if (windowChanged) tiles.setWarm3dAhead(mode == MODE_MAP ? keysFor3dTilt() : java.util.Collections.emptyList());
            tiles.update(planned, visibleKeys, ring, standIn);
            List<TileKey> requests = new ArrayList<>();
            for (Placement placement : visible) requests.add(placement.key);
            List<TileStore.DrawTile> coverage = tiles.coverage(requests);
            tracePerf(z, visible.size(), coverage);
            if (!windowChanged && coverage == lastCoverage) return;
            drawable.clear();
            sceneTiles = null;
            for (TileStore.DrawTile draw : coverage) {
                Placement target = visible.get(draw.request);
                double sourceSpan = Math.scalb(1.0, 12 - draw.key.z);
                double wrap = target.x - target.key.x * target.span;
                Placement source = new Placement(draw.key, draw.key.x * sourceSpan + wrap,
                        draw.key.y * sourceSpan, sourceSpan);
                source.draw = draw;
                source.left = draw.left; source.top = draw.top;
                source.right = draw.right; source.bottom = draw.bottom;
                drawable.add(source);
            }
            mergeAdjacentCoverage();
            lastCoverage = coverage;
        } else {
            visible.clear();
            drawable.clear();
            sceneTiles = null;
            lastCoverage = null;
            coverageLevel = -1; coverageLod = null;
        }
    }

    // Heat (Claude 2026-12-04): thermal status (API 29+), 10 s headroom forecast (API 30+, 1.0 = throttling) and
    // battery temperature, appended to the once-per-second view line. Headroom is NaN if the device lacks it.
    private String thermalDiag() {
        Context context = getContext();
        android.os.PowerManager power = (android.os.PowerManager) context.getSystemService(Context.POWER_SERVICE);
        android.content.Intent battery = context.registerReceiver(null,
                new android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED));
        int tenths = battery == null ? Integer.MIN_VALUE : battery.getIntExtra(android.os.BatteryManager.EXTRA_TEMPERATURE, Integer.MIN_VALUE);
        int status = power != null && android.os.Build.VERSION.SDK_INT >= 29 ? power.getCurrentThermalStatus() : -1;
        float headroom = power != null && android.os.Build.VERSION.SDK_INT >= 30 ? power.getThermalHeadroom(10) : Float.NaN;
        return String.format(java.util.Locale.US, " thermal=%d headroom10s=%.2f batteryC=%s", status, headroom,
                tenths == Integer.MIN_VALUE ? "?" : String.format(java.util.Locale.US, "%.1f", tenths / 10f));
    }

    // DEBUG perf trace (Claude 2026-12-01): per second, how many view refreshes had visible tiles with
    // nothing at all to draw (no exact tile, no ancestor, no child) — the "blank spaces" the user saw.
    private long traceWindow; private int traceFrames, traceBlankFrames, traceMaxBlank;
    private void tracePerf(int z, int visibleCount, List<TileStore.DrawTile> coverage) {
        boolean[] covered = new boolean[visibleCount];
        for (TileStore.DrawTile draw : coverage) if (draw.request < visibleCount) covered[draw.request] = true;
        int blank = 0;
        for (boolean c : covered) if (!c) blank++;
        traceFrames++;
        if (blank > 0) traceBlankFrames++;
        traceMaxBlank = Math.max(traceMaxBlank, blank);
        long now = android.os.SystemClock.uptimeMillis();
        if (traceWindow == 0) traceWindow = now;
        if (now - traceWindow >= 1000) {
            DiagLog.log("view z=" + z + " zoom=" + zoom + " refreshes=" + traceFrames + " blankRefreshes=" + traceBlankFrames
                    + " maxBlankTiles=" + traceMaxBlank + "/" + visibleCount + lodDiag()
                    + String.format(java.util.Locale.US, " uiAvgMs=%.2f uiMaxMs=%.2f",
                    uiNanosSum / 1e6 / Math.max(1, traceFrames), uiNanosMax / 1e6) + thermalDiag());
            traceWindow = now; traceFrames = traceBlankFrames = traceMaxBlank = 0; uiNanosSum = uiNanosMax = 0;
        }
    }

    // Pan glide = Apple's (Claude 2026-12-01, REA): -[MKMapGestureController handlePan:] 0x1a7817afc on release glides
    // only if |vx| > 200 or |vy| > 200 pt/s (velocityInView:), else the pan just ends. Each axis then runs VectorKit
    // _dynamicValueAnimation 0x1b6fa75ec(start, v, a, UIDynamicAnimationUnitSizeTranslation=1.0) with a = 0.2 flat map
    // (0.1 pitched): v in units/ms; per timer tick dt: k = 1 - 0.025a, f = k^(dt*1000), pos += v*k*(1-f)/(0.025a),
    // v *= f; stops when |v| < 1.0*0.01 /ms (10 pt/s). Points -> px via density. Exponential decay, no overshoot.
    private static final double GLIDE_START_PT_S = 200.0, GLIDE_A = 0.2, GLIDE_STOP_PT_MS = 0.01;
    private boolean gliding, glideX, glideY;
    private double glideVx, glideVy;   // px per ms, in map-centre direction
    private long glideLast, glideStartNs;
    private boolean startGlide(float vx, float vy) {
        float density = getResources().getDisplayMetrics().density;
        if (Math.abs(vx) <= GLIDE_START_PT_S * density && Math.abs(vy) <= GLIDE_START_PT_S * density) return false;
        glideVx = -vx * 0.001; glideVy = -vy * 0.001;
        if (bearing != 0f) {   // screen-direction velocity -> map direction (see unrotate)
            double[] v = {glideVx, glideVy}; unrotate(v); glideVx = v[0]; glideVy = v[1];
        }
        double stop = GLIDE_STOP_PT_MS * density;
        glideX = glideVx * glideVx >= stop * stop; glideY = glideVy * glideVy >= stop * stop;
        gliding = true; glideLast = glideStartNs = System.nanoTime();
        DiagLog.log("glide start vx=" + Math.round(vx / density) + "pt/s vy=" + Math.round(vy / density) + "pt/s");
        postOnAnimation(flingStep);
        return true;
    }
    private final Runnable flingStep = new Runnable() {
        @Override public void run() {
            if (!gliding) return;
            long now = System.nanoTime();
            double dtMs = (now - glideLast) / 1e6;
            if (dtMs > 0) {
                glideLast = now;
                double d = 0.025 * GLIDE_A, k = 1.0 - d, f = Math.pow(k, dtMs);
                double stop = GLIDE_STOP_PT_MS * getResources().getDisplayMetrics().density;
                double u = unit();
                if (glideX) {
                    centerX += glideVx * k * (1.0 - f) / d / u; glideVx *= f;
                    glideX = glideVx * glideVx >= stop * stop;
                }
                if (glideY) {
                    centerY += glideVy * k * (1.0 - f) / d / u; glideVy *= f;
                    glideY = glideVy * glideVy >= stop * stop;
                }
                refreshVisible();
                gliding = glideX || glideY;
                if (!gliding) DiagLog.log("glide end ms=" + (now - glideStartNs) / 1_000_000);
            }
            if (gliding) postOnAnimation(this);
        }
    };

    // Animated zoom (Claude 2026-12-01): double tap and the +/− buttons ease over 300 ms with MapLibre's
    // default camera curve (constants.hpp DEFAULT_TRANSITION_DURATION 300 ms, ease UnitBezier(0,0,0.25,1)),
    // interpolating zoom level (log2) and keeping the tapped point fixed. Tween only, no overshoot.
    private static final long ZOOM_MS = 300;
    private final android.view.animation.PathInterpolator zoomEase =
            new android.view.animation.PathInterpolator(0f, 0f, 0.25f, 1f);
    private long zoomStart; private float zoomFrom, zoomTo, zoomFocusX, zoomFocusY; private boolean zooming;
    private final Runnable zoomStep = new Runnable() {
        @Override public void run() {
            if (!zooming) return;
            float t = Math.min(1f, (android.os.SystemClock.uptimeMillis() - zoomStart) / (float) ZOOM_MS);
            double level = Math.log(zoomFrom) + (Math.log(zoomTo) - Math.log(zoomFrom)) * zoomEase.getInterpolation(t);
            applyZoomAt((float) Math.exp(level), zoomFocusX, zoomFocusY);
            if (t < 1f) postOnAnimation(this); else zooming = false;
        }
    };
    // Map <-> 3D tilt (Claude 2026-12-04; iOS VectorKit 24B156 via REA, claude-review/rea-trees/TREES_JOURNAL.md):
    // -[VKMapCameraController enter3DMode] tilts about the ground point at the screen centre to its ideal pitch with
    // rotateToPitch:withPoint:preserveAltitude:NO animated:YES exaggerate:YES -> VKAnimation 0.5 s (0.3 s without exaggerate),
    // VKAnimationCurveEaseOut = CAMediaTimingFunction functionWithName: (named easeOut = cubic-bezier(0, 0, 0.58, 1) per
    // Apple's docs; the constant itself was not resolved). exit3DMode runs the same animation to pitch 0.
    // Ours: our camera already pivots on the screen centre. iOS's per-zoom pitch table is runtime data, so the target is
    // the live key TESTAPP_3D_PITCH_DEG (45). Live keys: TESTAPP_3D_TILT_MS (500), TESTAPP_3D_TILT_EASE_X1/Y1/X2/Y2.
    // Tween only (no physics); a touch (stopMotion) ends it where it is, like an iOS gesture interrupting the animation.
    private long tiltStart; private float tiltFrom, tiltTo, tiltMs; private boolean tilting;
    private android.view.animation.PathInterpolator tiltEase;
    private final Runnable tiltStep = new Runnable() {
        @Override public void run() {
            if (!tilting) return;
            float t = tiltMs <= 0 ? 1f : Math.min(1f, (android.os.SystemClock.uptimeMillis() - tiltStart) / tiltMs);
            setPitchInternal(tiltFrom + (tiltTo - tiltFrom) * tiltEase.getInterpolation(t));
            refreshVisible();
            if (t < 1f) postOnAnimation(this); else tilting = false;
        }
    };
    private void animatePitchTo(float target) {
        com.iosmaps.rea.flyover.FlyoverRules rules = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        tiltMs = (float) rules.dbl("TESTAPP_3D_TILT_MS", 500d);
        tiltEase = new android.view.animation.PathInterpolator((float) rules.dbl("TESTAPP_3D_TILT_EASE_X1", 0d),
                (float) rules.dbl("TESTAPP_3D_TILT_EASE_Y1", 0d), (float) rules.dbl("TESTAPP_3D_TILT_EASE_X2", 0.58d),
                (float) rules.dbl("TESTAPP_3D_TILT_EASE_Y2", 1d));
        tiltFrom = pitch; tiltTo = target; tiltStart = android.os.SystemClock.uptimeMillis();
        tilting = true;
        removeCallbacks(tiltStep);
        postOnAnimation(tiltStep);
    }
    // Purpose (Claude 2026-12-07, user: "I want the buildings to appear before the camera tilts"): Map -> 3D first loads and
    // uploads the 3D buildings of the on-screen tiles with the camera still flat (they show as roofs from above), then
    // tilts. NativeGpuRenderer.pending3d() counts exact on-screen tiles still missing 3D layers. Safety limit: live key
    // TESTAPP_3D_PRELOAD_MAX_MS (default 1500; 0 = old behaviour, tilt at once). Log line: 3dPreload.
    private float pendingTilt = Float.NaN;
    private long pendingTiltSince, pendingTiltFrames;
    private static long preload3dMaxMs() {
        return (long) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_3D_PRELOAD_MAX_MS", 1500d);
    }
    private void holdTiltFor3d(float target) {
        pendingTilt = target;
        pendingTiltSince = android.os.SystemClock.uptimeMillis();
        pendingTiltFrames = gpu.frames3d();
        postDelayed(tiltAfter3d, 32);
    }
    private final Runnable tiltAfter3d = new Runnable() {
        @Override public void run() {
            if (mode != MODE_3D || Float.isNaN(pendingTilt)) return;
            long waited = android.os.SystemClock.uptimeMillis() - pendingTiltSince;
            boolean ready = gpu.frames3d() > pendingTiltFrames + 1 && gpu.pending3d() == 0;
            if (!ready && waited < preload3dMaxMs()) { requestRender(); postDelayed(this, 32); return; }
            DiagLog.log("3dPreload v=1 ready=" + ready + " waitedMs=" + waited + " pending=" + gpu.pending3d());
            float target = pendingTilt;
            pendingTilt = Float.NaN;
            animatePitchTo(target);
        }
    };
    private void stopMotion() {
        tilting = false;
        removeCallbacks(tiltStep);
        gliding = false;
        removeCallbacks(flingStep);
        zooming = false;
        removeCallbacks(zoomStep);
    }

    /** Purpose: preserve external redraw and Activity lifecycle calls on the stable host.
     * Invocation: tile workers, navigation overlays and MapActivity. Contract: redraw remains
     * thread-safe; lifecycle runs on UI and affects only the rendering child, never camera/store.
     * Verification: caller inventory and javac comparison; phone pause/resume deferred to CI.
     */
    public void requestRender() { gpu.requestRender(); }
    public void onPause() { backendPaused = true; if (!backendSwitching) gpu.onPause(); }
    public void onResume() { backendPaused = false; if (!backendSwitching) gpu.onResume(); }

    /** Purpose: preserve the stable map host while exchanging one quiescent rendering child.
     * Invocation: explicit Debug test, Force GLES or Vulkan failure through the controller.
     * Contract: UI serializes replacement; retire asynchronously before removal. Re-read the
     * latest requested test after retirement, coalescing taps. Generation checks discard old
     * failure/3D callbacks. Camera, TileStore, loaders and immutable publications stay here;
     * replacement replays scene/navigation/glass/raster/live references before attachment.
     * Detach suppresses installation until attachment; loaders close only on host detach.
     * Visual: diagnostic blue clear, then the original map at the retained camera.
     * Verification: owner/selector tests, Java type-delta; real UI handoff requires CI.
     */
    private void reconcileBackend() {
        if (!backendAttached || backendSwitching) return;
        if (!replaceRetiredBackend && activeDiagnostic == backendController.diagnosticId()) return;
        backendSwitching = true; replaceRetiredBackend = true;
        MapGpuBackend previous = gpu;
        long retiringGeneration = backendGeneration;
        DiagLog.log("backend.switch phase=retire generation=" + backendGeneration);
        Runnable install = () -> {
            if (retiringGeneration != backendGeneration || gpu != previous) return;
            if (!backendAttached) { backendSwitching = false; return; }
            removeView(previous.view());
            long generation = ++backendGeneration;
            long diagnostic = backendController.diagnosticId();
            MapGpuBackend next;
            if (diagnostic != 0) {
                next = new VulkanMapSurface(getContext(), generation, BuildConfig.VULKAN_VALIDATION, backendController.forceFailure(), backendController.flat(),
                        reason -> {
                            if (generation == backendGeneration && backendAttached && !backendSwitching)
                                backendController.vulkanFailure(reason, generation);
                        }, g -> backendUi.post(() -> {   // Step 7b: same TileStore 3D release/reload posts as createGles
                            if (generation == backendGeneration && !backendSwitching && tiles != null) tiles.release3dCpu(g);
                        }), g -> backendUi.post(() -> {
                            if (generation == backendGeneration && !backendSwitching && tiles != null) tiles.reload3d(g);
                        }));
            } else next = createGles(generation);
            gpu = next; activeDiagnostic = diagnostic;
            next.setSatellite(satellite); next.setLive(live);
            next.submitNavigation(latestNavigation); next.setGlassRegions(latestGlass);
            publishFrame(false);
            if (backendPaused) next.onPause();
            addView(next.view(), 0, new FrameLayout.LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT));
            backendSwitching = false; replaceRetiredBackend = false;
            backendController.active(diagnostic == 0 ? "gles" : "vulkan", diagnostic == 0 ? "handoff" :
                    backendController.flat() == null ? "diagnostic_clear" : backendController.flat().stroke ? "diagnostic_stroke" : "diagnostic_fill", generation);
            reconcileBackend();
        };
        if (previous instanceof VulkanMapSurface) ((VulkanMapSurface) previous).retire(install);
        else ((GlesMapSurface) previous).retire(install);
    }
    private GlesMapSurface createGles(long generation) {
        return new GlesMapSurface(getContext(), generation, message -> backendUi.post(() -> {
            if (generation != backendGeneration || !backendAttached || backendSwitching) return;
            renderFailure = message;
            if (renderErrorListener != null) renderErrorListener.accept(message);
        }), g -> backendUi.post(() -> {
            if (generation == backendGeneration && !backendSwitching && tiles != null) tiles.release3dCpu(g);
        }), g -> backendUi.post(() -> {
            if (generation == backendGeneration && !backendSwitching && tiles != null) tiles.reload3d(g);
        }));
    }
    boolean testVulkanClear(boolean forceFailure) { return backendController.diagnostic(forceFailure); }
    /** Purpose: select one real worker-prepared path without blocking UI on JNI/packing.
     * Invocation: Debug fill/stroke buttons. Contract: absent map data is pending, not fatal;
     * metadata selection precedes retirement and immutable bytes stay retained until switch.
     * Visual: one opaque blue source path. Verification: shared-data/native GPU tests; UI via CI. */
    boolean testVulkanGeometry(boolean stroke) {
        VulkanFlatScene source = VulkanFlatScene.pick(latestScene,stroke);
        if (source == null) { DiagLog.log("backend diagnostic deferred reason=map_data_pending"); return false; }
        return backendController.diagnostic(source);
    }
    void endVulkanTest() { backendController.gles(); }

    /** Purpose: expose the live numeric selector without changing camera or tile state.
     * Invocation: MapActivity's Force OpenGL ES switch. Contract: UI-only forwarding;
     * Vulkan remains development-gated while capabilities are probed on a worker.
     * Visual: existing GLES map. Verification: selector tests and all-caller parsing. */
    int renderBackendMode() { return backendController.requested(); }
    void setRenderBackendMode(int mode) { backendController.request(mode); }
    void setRenderBackendListener(java.util.function.IntConsumer listener) { backendController.setListener(listener); }

    /** Purpose: keep every map gesture on the stable host rather than the surface child.
     * Invocation: Android touch dispatch. Contract: overlays remain sibling views; the child
     * has no independent gesture or accessibility state. Visual: existing drag/pinch/rotate map.
     * Verification: Android ViewGroup contract and source; phone gesture acceptance deferred.
     */
    @Override public boolean onInterceptTouchEvent(MotionEvent event) { return true; }

    // Purpose: bind pending tile work to this view's attachment lifetime.
    // Invocation: Android attach/detach callbacks, including activity recreation.
    // Contract: remove the exact pending callback on detach; recompute on reattach.
    // Visual: returning to the map uses the current camera and resident tile data.
    // Verification: source lifecycle review; Android execution remains unverified.
    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        // Android 15 dispatch attaches the parent before iterating its children. Replace
        // an already-detached owner here, before GLSurfaceView could restart its old thread.
        // Detach advanced generation, so a delayed retirement callback cannot remove this child.
        if (replaceRetiredBackend) {
            removeView(gpu.view());
            gpu = createGles(++backendGeneration); activeDiagnostic = 0;
            gpu.setSatellite(satellite); gpu.setLive(live);
            gpu.submitNavigation(latestNavigation); gpu.setGlassRegions(latestGlass);
            publishFrame(false);
            if (backendPaused) gpu.onPause();
            addView(gpu.view(), 0, new FrameLayout.LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT));
            replaceRetiredBackend = false; backendSwitching = false;
            backendController.active("gles", "reattach", backendGeneration);
        }
        backendAttached = true;
        backendController.attach();
        reconcileBackend();
        refreshVisible();
    }
    // Purpose (Claude 2026-12-07, OOM fix): forward Android's memory signal to the GPU tile cache (decoded tiles are
    // trimmed by MapActivity via TileStore). Same contract as MapLibre MapView.onLowMemory / Google MapView.onTrimMemory.
    void trimMemory(int level) {
        DiagLog.log("memTrim v=1 level=" + level + " mode=" + MODE_NAMES[mode]);
        gpu.trimMemory();
    }
    @Override protected void onDetachedFromWindow() {
        backendAttached = false; replaceRetiredBackend = true; backendGeneration++; backendSwitching = false;
        backendController.detach();
        stopMotion();
        removeCallbacks(frameRefresh);
        refreshQueued = false;
        super.onDetachedFromWindow();
        // ViewGroup detached the child first; GlesMapSurface joined GL and abandoned its owner.
        if (satellite != null) { satellite.close(); satellite = null; gpu.setSatellite(null); }
        if (live != null) { live.shutdown(); live = null; gpu.setLive(null); }   // stop Flyover downloads with the view
    }

    @Override protected void onSizeChanged(int w, int h, int oldW, int oldH) {
        super.onSizeChanged(w, h, oldW, oldH);
        refreshVisible();
    }

    private static final class Placement {
        final TileKey key;
        final double x, y, span;
        TileStore.DrawTile draw;
        float left, top, right, bottom;
        Placement(TileKey key, double x, double y, double span) {
            this.key = key; this.x = x; this.y = y; this.span = span;
        }
        double distance(double cx, double cy) {
            double dx = x + span / 2 - cx, dy = y + span / 2 - cy;
            return dx * dx + dy * dy;
        }
    }

    // Purpose: avoid replaying the same fallback tile for adjacent child rectangles.
    // Invocation: refreshVisible after native coverage resolves source placements.
    // Contract: merge only identical source geometry/world copy and exactly adjacent
    // rectangles with equal orthogonal extents. Never fill gaps, merge across wraps,
    // or change style order. Repeated passes allow four child cells to become one tile.
    // Visual: identical geographic coverage with fewer complete geometry replays.
    // Verification: boundary review and Java parser; real-device timing awaits build.
    /** TileLod diag for the view line: visible tiles per level, e.g. " lod=12:2,14:16" (" lod=off" = single level). */
    private String lodDiag() {
        if (coverageLod == null) return " lod=off";
        java.util.TreeMap<Integer, Integer> perLevel = new java.util.TreeMap<>();
        for (int i = 0; i < coverageLod.length; i += 3) perLevel.merge(coverageLod[i], 1, Integer::sum);
        StringBuilder out = new StringBuilder(" lod=");
        for (java.util.Map.Entry<Integer, Integer> e : perLevel.entrySet())
            out.append(out.length() > 5 ? "," : "").append(e.getKey()).append(':').append(e.getValue());
        return out.toString();
    }

    private void mergeAdjacentCoverage() {
        boolean changed;
        do {
            changed = false;
            for (int i = 0; i < drawable.size(); i++) {
                Placement a = drawable.get(i);
                for (int j = i + 1; j < drawable.size(); j++) {
                    Placement b = drawable.get(j);
                    if (a.draw.geometry != b.draw.geometry || !a.key.equals(b.key)
                            || a.x != b.x || a.y != b.y || a.span != b.span) continue;
                    boolean horizontal = a.top == b.top && a.bottom == b.bottom
                            && (a.right == b.left || b.right == a.left);
                    boolean vertical = a.left == b.left && a.right == b.right
                            && (a.bottom == b.top || b.bottom == a.top);
                    if (!horizontal && !vertical) continue;
                    a.left = Math.min(a.left, b.left); a.top = Math.min(a.top, b.top);
                    a.right = Math.max(a.right, b.right); a.bottom = Math.max(a.bottom, b.bottom);
                    drawable.remove(j--);
                    changed = true;
                }
            }
        } while (changed);
    }

    // Purpose: publish latest camera/coverage without replaying any path geometry.
    // Invocation: coalesced camera/data callbacks and the palette switch.
    // Contract: snapshot owns immutable geometry and copied placement/clip values;
    // render thread never reads mutable View/TileStore state. All transforms retain
    // the old source-span/Y-up equations; retained buffers hold only tile-local data.
    // Reuse the immutable tile array until updateVisible rebuilds or clears drawable;
    // camera-only and palette publications still create a fresh Scene. Never mutate
    // a published array: the GL thread may still be reading the preceding Scene.
    // Visual: map and palette controls keep clipping and on-demand GPU composition.
    // Verification: parse/host checks; palette taps, Android gestures and frame timing pending.
    private void publishFrame() { publishFrame(true); }
    private void publishFrame(boolean planFlyover) {
        if (cameraListener != null) cameraListener.run();   // nav overlay (route line / car) redraws with the map
        if (sceneTiles == null) {
            MapScene.Tile[] scene = new MapScene.Tile[drawable.size()];
            for (int i = 0; i < drawable.size(); i++) {
                Placement p = drawable.get(i);
                scene[i] = new MapScene.Tile(p.draw.geometry, p.x, p.y, p.span,
                        p.left, p.top, p.right, p.bottom);
            }
            sceneTiles = scene;
        }
        MapScene.Scene snapshot = new MapScene.Scene(sceneTiles, centerX, centerY, unit(),
                getResources().getDisplayMetrics().density, pitch, mode, bearing, appleColors, satelliteScene);
        latestScene = snapshot;
        gpu.submit(snapshot);
        if (planFlyover && mode == MODE_FLYOVER && live != null)   // palette taps do not replan Flyover tiles
            live.plan(new LiveFlyover.Cam(centerX, centerY, unit(), pitch, bearing, getWidth(), getHeight()));
        requestRender();
    }

    // Purpose: keep renderer failures visible in the existing top status label.
    // Invocation: MapActivity binds its status setter before attaching the surface.
    // Contract: callback runs on UI; later network messages must not hide a GL failure.
    // Visual: explicit rendering-unavailable text instead of a silent blank map.
    // Verification: caller/source check; actual Android failure UI pending.
    public void setRenderErrorListener(Consumer<String> listener) {
        renderErrorListener = listener;
        if (renderFailure != null && listener != null) listener.accept(renderFailure);
    }
    public String renderFailure() { return renderFailure; }

    // Screen point -> ground point under it, as screen-offset px from the screen centre (x right, y down), for the
    // renderer's camera: perspective(30 deg) * translate(0,0,-D) * rotateX(-pitch), D = (height/2)/tan(15 deg)
    // (tile_gpu_renderer.hpp buildCamera). Camera sits at (0, -D sin p, D cos p) in flat px (y up); the pixel's ray
    // hits the ground plane z = 0. Pitch 0 returns exactly (x - width/2, y - height/2), the old flat mapping.
    private void groundOffset(float sx, float sy, double[] out) { groundOffset(sx, sy, out, pitch); }
    // Same projection for any pitch (Claude 2026-12-08: warm-ahead asks what the 3D tilt will show without moving the camera).
    private void groundOffset(float sx, float sy, double[] out, float pitch) {
        int w = getWidth(), h = getHeight();
        if (pitch == 0f || w <= 0 || h <= 0) { out[0] = sx - w / 2.0; out[1] = sy - h / 2.0; unrotate(out); return; }
        double tanH = Math.tan(Math.toRadians(NativeGpuRenderer.BUILDING_FOV_DEG) / 2), d = (h / 2.0) / tanH;
        double ex = (2.0 * sx / w - 1) * tanH * w / h, ey = (1 - 2.0 * sy / h) * tanH;
        double c = Math.cos(pitch), s = Math.sin(pitch);
        double dz = Math.min(s * ey - c, -1e-3);   // ray direction z; never at/above the horizon (MAX_PITCH keeps it < 0)
        double t = c * d / -dz;
        out[0] = t * ex;
        out[1] = -(-s * d + t * (c * ey + s));
        unrotate(out);
    }
    // Warm-ahead keys (Claude 2026-12-08, user "Ye" to: while Map is idle also prepare the far tiles 3D will need). The
    // tiles the 3D view would request from this camera: same ground window + per-tile detail rule (TileLod) as
    // updateVisible, but at the 3D mode pitch. Nearest first. Hook TESTAPP_WARM3D_AHEAD (1 on / 0 off). UI thread.
    private static double buildingsHorizonZ() {
        return com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDINGS_HORIZON_Z", 15d);
    }
    private List<TileKey> keysFor3dTilt() {
        if (com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_WARM3D_AHEAD", 1d) < 0.5
                || com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TILE_LOD", 1d) < 0.5
                || tiles == null || getWidth() <= 0 || getHeight() <= 0) return java.util.Collections.emptyList();
        float p3d = modePitch(MODE_3D);
        double[] g = new double[2];
        double l = Double.MAX_VALUE, r = -Double.MAX_VALUE, t = Double.MAX_VALUE, b = -Double.MAX_VALUE;
        for (int corner = 0; corner < 4; corner++) {
            groundOffset((corner & 1) == 0 ? 0 : getWidth(), (corner & 2) == 0 ? 0 : getHeight(), g, p3d);
            l = Math.min(l, g[0]); r = Math.max(r, g[0]); t = Math.min(t, g[1]); b = Math.max(b, g[1]);
        }
        int z = tiles.levelFor((int) Math.floor(12 + Math.log(zoom) / Math.log(2)));
        double styleZoom = Math.log(16.0 * unit() / getResources().getDisplayMetrics().density) / Math.log(2);
        if (styleZoom >= buildingsHorizonZ()) {   // 3D will ask every finest tile in the window (buildings to the horizon)
            double span = Math.scalb(1.0, 12 - z);
            int extent = 1 << z;
            int gl = (int) Math.floor((centerX + l / unit()) / span), gr = (int) Math.floor((centerX + r / unit()) / span);
            int gt = Math.max(0, (int) Math.floor((centerY + t / unit()) / span));
            int gb = Math.min(extent - 1, (int) Math.floor((centerY + b / unit()) / span));
            List<double[]> grid = new ArrayList<>();
            for (int y = gt; y <= gb; y++) for (int x = gl; x <= gr; x++)
                grid.add(new double[] {Math.hypot((x + 0.5) * span - centerX, (y + 0.5) * span - centerY), x, y});
            grid.sort((a, c) -> Double.compare(a[0], c[0]));
            List<TileKey> out = new ArrayList<>(grid.size());
            for (double[] o : grid) out.add(new TileKey(z, Math.floorMod((int) o[1], extent), (int) o[2]));
            return out;
        }
        java.util.TreeSet<Integer> available = new java.util.TreeSet<>();
        for (int d = 0; d <= z; d++) { int lv = tiles.levelFor(d); if (lv <= z) available.add(lv); }
        available.add(z);
        int[] levels = new int[available.size()];
        int li = 0; for (int lv : available) levels[li++] = lv;
        List<int[]> picked = TileLod.select(levels, centerX, centerY, unit(), getWidth(), getHeight(), p3d, bearing,
                NativeGpuRenderer.BUILDING_FOV_DEG, centerX + l / unit(), centerY + t / unit(),
                centerX + r / unit(), centerY + b / unit(),
                com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TILE_LOD_BIAS", 0d));
        List<double[]> order = new ArrayList<>();
        for (int[] p : picked) {
            double span = Math.scalb(1.0, 12 - p[0]);
            order.add(new double[] {Math.hypot((p[1] + 0.5) * span - centerX, (p[2] + 0.5) * span - centerY), p[0], p[1], p[2]});
        }
        order.sort((a, c) -> Double.compare(a[0], c[0]));
        List<TileKey> out = new ArrayList<>(order.size());
        for (double[] o : order) { int oz = (int) o[1]; out.add(new TileKey(oz, Math.floorMod((int) o[2], 1 << oz), (int) o[3])); }
        return out;
    }
    // Screen-aligned ground offset (x right, y down) -> map-aligned offset for the current bearing: the inverse of the
    // renderer's rotateZ(bearing) in flat px (y up). Bearing 0 leaves it unchanged.
    private void unrotate(double[] out) {
        if (bearing == 0f) return;
        double cb = Math.cos(bearing), sb = Math.sin(bearing), x = out[0], yUp = -out[1];
        out[0] = cb * x + sb * yUp;
        out[1] = -(-sb * x + cb * yUp);
    }
    // Turn the map by dRadians about the screen point (fx, fy): the ground point under it stays under it.
    private void rotateAnchored(float fx, float fy, float dRadians) {
        groundOffset(fx, fy, ground);
        double worldX = centerX + ground[0] / unit(), worldY = centerY + ground[1] / unit();
        bearing = (float) Math.IEEEremainder(bearing + dRadians, 2 * Math.PI);
        groundOffset(fx, fy, ground);
        centerX = worldX - ground[0] / unit();
        centerY = worldY - ground[1] / unit();
    }
    // Zoom by a factor while the ground point under (x0,y0) ends up under (x1,y1) (pinch / double tap / quick scale).
    private void zoomAnchored(float x0, float y0, float x1, float y1, float newZoom) {
        groundOffset(x0, y0, ground);
        double worldX = centerX + ground[0] / unit(), worldY = centerY + ground[1] / unit();
        zoom = clampZoom(newZoom);
        groundOffset(x1, y1, ground);
        centerX = worldX - ground[0] / unit();
        centerY = worldY - ground[1] / unit();
    }
    public float pitch() { return pitch; }

    // ---------------- Navigation hooks (2026-12-05, live turn-by-turn; used by NavMapOverlay / NavSession) ----------------
    // World = z12 tile units (0..4096) in Web Mercator, the same units as centerX/centerY.
    interface LongPressListener { void onLongPress(double lat, double lng); }
    private LongPressListener longPressListener;
    private Runnable userTouchListener, cameraListener;
    void setLongPressListener(LongPressListener l) { longPressListener = l; }
    /** A confirmed single tap on the map, in view pixels (NavMapOverlay: tap an alternate route line to switch to it). */
    interface TapListener { void onTap(float x, float y); }
    private TapListener tapListener;
    void setTapListener(TapListener l) { tapListener = l; }
    /** Runs on every finger-down on the map (follow camera pauses; "Recenter" appears). */
    void setUserTouchListener(Runnable r) { userTouchListener = r; }
    /** Runs whenever a new camera is published (the overlay redraws in the same frame). */
    void setCameraListener(Runnable r) { cameraListener = r; }

    /** Purpose: UI-to-GL navigation publication without queueing historical cameras.
     * Invocation: NavMapOverlay session/status/live-rule updates. Contract: list owns
     * immutable numeric data and retained artwork; GL captures it once per frame.
     * Visual: navigation is inside the map surface, below glass. Verification: javac only. */
    void setNavDrawList(NavGlLayer.DrawList list) { latestNavigation = list; gpu.submitNavigation(list); requestRender(); }

    static double worldX(double lng) { return (lng + 180.0) / 360.0 * 4096.0; }
    static double worldY(double lat) {
        double s = Math.sin(Math.toRadians(Math.max(-85.0511, Math.min(85.0511, lat))));
        return (0.5 - Math.log((1 + s) / (1 - s)) / (4 * Math.PI)) * 4096.0;
    }
    static double lngOf(double wx) { return wx / 4096.0 * 360.0 - 180.0; }
    static double latOf(double wy) { return Math.toDegrees(Math.atan(Math.sinh(Math.PI * (1 - 2 * wy / 4096.0)))); }

    /** Ground point under a screen pixel -> {lat, lng}. */
    double[] screenToLatLng(float sx, float sy) {
        if (getWidth() <= 0) return null;
        groundOffset(sx, sy, ground);
        return new double[]{latOf(centerY + ground[1] / unit()), lngOf(centerX + ground[0] / unit())};
    }

    /**
     * {lat, lng} -> screen pixel (out[0], out[1]); false when the point is behind the camera/horizon. The exact inverse
     * of groundOffset: map-aligned offset -> screen-aligned (rotate by bearing) -> perspective (pitch, 30 deg FOV).
     */
    boolean latLngToScreen(double lat, double lng, float[] out) {
        return NavProjection.project(lat, lng, centerX, centerY, unit(), pitch, bearing,
                getWidth(), getHeight(), out);
    }

    /** Metres per screen pixel at the screen centre (flat map). */
    double metersPerPixel() {
        return 40075016.686 * Math.cos(Math.toRadians(latOf(centerY))) / (4096.0 * unit());
    }

    /**
     * Puts the camera on (lat, lng) with zoom / bearing (radians, 0 = north up) / pitch (radians), keeping that point at
     * screen fraction yFrac from the top (0.5 = centre). Stops any gesture animation. Used by the nav follow camera.
     */
    void setNavCamera(double lat, double lng, float newZoom, float bearingRad, float pitchRad, float yFrac) {
        stopMotion();
        zoom = clampZoom(newZoom);
        bearing = (float) Math.IEEEremainder(bearingRad, 2 * Math.PI);
        setPitchInternal(pitchRad);
        centerX = worldX(lng); centerY = worldY(lat);
        if (getHeight() > 0 && yFrac != 0.5f) {
            // shift the centre so the point lands at yFrac: ground offset of that screen point, then move the centre back
            groundOffset(getWidth() / 2f, getHeight() * yFrac, ground);
            centerX -= ground[0] / unit(); centerY -= ground[1] / unit();
        }
        refreshVisible();
    }
    float zoomValue() { return zoom; }
    float bearingRad() { return bearing; }
    private void setPitchInternal(float radians) {
        pitch = Float.isFinite(radians) ? Math.max(0f, Math.min(MAX_PITCH, radians)) : 0f;
    }
    // Map mode buttons (Claude 5zer 2026-12-02; user: "three buttons: one for regular map, one for 3D and one for Flyover").
    //   MODE_MAP     = the regular map, camera flat (pitch 0), with no raised buildings;
    //   MODE_3D      = camera tilted 45 deg, the app's own vector 3D buildings (iOS style-73);
    //   MODE_FLYOVER = camera tilted 45 deg, the LIVE iOS Flyover photo-3D streamed for wherever the camera is
    //                  (LiveFlyover, created on first use) instead of the vector buildings.
    // Two-finger tilt keeps working in every mode. Mode changes are logged ("mode ...").
    static final int MODE_MAP = 0, MODE_3D = 1, MODE_FLYOVER = 2, MODE_SATELLITE = 3;
    static final String[] MODE_NAMES = {"Map", "3D", "Flyover", "Satellite"};
    public int mode() { return mode; }
    /** Round nav buttons' screen circles for the frosted glass under them (IosNavView -> GlassBlurPass). */
    void setGlassRegions(float[] regions) { latestGlass = regions == null ? new float[0] : regions.clone(); gpu.setGlassRegions(latestGlass); requestRender(); }
    double centerLat() { return latOf(centerY); }   // where the camera looks now (NavMapOverlay nav entry glide start)
    double centerLng() { return lngOf(centerX); }
    // Purpose: switch palette uniforms without refetching or repacking resident tile geometry.
    // Invocation: MapActivity's bottom Apple colors / Current colors switch.
    // Contract: UI thread owns the choice; each GL scene captures one immutable value and skips Flyover planning.
    // Visual: Apple conditional fills when enabled; prior map colors when disabled.
    // Verification: source/Java parsing; device pixels and tap path remain UNVERIFIED.
    public void setAppleColors(boolean enabled) {
        if (appleColors == enabled) return;
        appleColors = enabled;
        publishFrame(false);
    }
    /** Purpose: retain loader choice before lazy creation and switch without resetting camera/GPU.
     * Invocation: MapActivity's loader switch. Contract: UI flag; live owner posts planner work.
     * Visual: Flyover remains at the same camera. Verification: parse/host tests; UI unbuilt. */
    public void setResourceLoading(boolean enabled) {
        resourceLoading = enabled;
        if (live != null) live.setResourceLoading(enabled);
    }

    /** Purpose: select pure satellite (iOS MapEngineModeType 3) without changing old mode transitions.
     * Invocation: fourth bottom button. Contract: UI clears interest; GL queue releases textures;
     * entering Satellite targets pitch zero. Visual: imagery only. Verification: source-only. */
    static boolean flyoverSatelliteGround() {
        return com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("FLYOVER_SATELLITE_GROUND", 1d) > 0d;
    }
    public void setMode(int value) {
        if (value < MODE_MAP || value > MODE_SATELLITE || value == mode) return;
        // Satellite and (photo-ground) Flyover share the raster loader; release it only when leaving both.
        if ((mode == MODE_SATELLITE || mode == MODE_FLYOVER) && value != MODE_SATELLITE && value != MODE_FLYOVER && satellite != null) {
            SatelliteTiles leaving = satellite;
            gpu.releaseSatellite(leaving);
        }
        if (value == MODE_SATELLITE && tiles != null)
            tiles.update(java.util.Collections.emptyList(), java.util.Collections.emptyList());
        if (value == MODE_SATELLITE || mode == MODE_SATELLITE) { coverageLevel = -1; coverageLod = null; }
        if (value == MODE_FLYOVER && live == null) {
            live = new LiveFlyover(getContext(), () -> { requestRender(); return kotlin.Unit.INSTANCE; });
            live.setResourceLoading(resourceLoading);
            gpu.setLive(live);
        }
        if (mode == MODE_FLYOVER && value != MODE_FLYOVER && live != null) live.clearDiskCache();   // Flyover off -> free its disk cache
        int previous = mode;
        mode = value;
        if (tiles != null) tiles.setMode3d(value == MODE_3D);   // OOM fix 2026-12-07: 3D layers loaded only in 3D
        stopMotion();
        float target = modePitch(value);
        boolean animated = (value == MODE_3D && previous == MODE_MAP) || (value == MODE_MAP && previous == MODE_3D);
        removeCallbacks(tiltAfter3d); pendingTilt = Float.NaN;
        if (value == MODE_3D && previous == MODE_MAP && preload3dMaxMs() > 0) holdTiltFor3d(target);
        else if (animated) animatePitchTo(target); else setPitchInternal(target);
        DiagLog.log("mode " + MODE_NAMES[value] + " pitchDeg=" + Math.round(Math.toDegrees(target)) + " zoom=" + zoom
                + " tiltMs=" + (animated ? tiltMs : 0));
        refreshVisible();
    }
    private static float modePitch(int value) {
        return value == MODE_MAP || value == MODE_SATELLITE ? 0f : (float) Math.toRadians(value == MODE_3D
                ? com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_3D_PITCH_DEG", 45d) : 45d);
    }
    /** Purpose: end-of-navigation tilt reset when the mode itself did not change (leaveNavMap).
     * Contract: UI thread; same 0.5 s tilt animation as a Map<->3D switch; no-op when already there. */
    void restoreModePitch() {
        float target = modePitch(mode);
        if (Math.abs(target - pitch) > 1e-3f) { stopMotion(); animatePitchTo(target); }
        DiagLog.log("mode pitch restore " + MODE_NAMES[mode] + " pitchDeg=" + Math.round(Math.toDegrees(target)));
    }
    private void reportFailure(String message) {
        DiagLog.log("FAILURE " + message);
        post(() -> {
            renderFailure = message;
            if (renderErrorListener != null) renderErrorListener.accept(message);
        });
    }

    private boolean pinchedThisGesture;
    @Override public boolean onTouchEvent(MotionEvent event) {
        if (event.getActionMasked() == MotionEvent.ACTION_DOWN) {
            pinchedThisGesture = false;
            if (userTouchListener != null) userTouchListener.run();   // nav follow camera pauses when the user moves the map
        }
        trackPinch(event);
        scales.onTouchEvent(event);
        gestures.onTouchEvent(event);
        if (getParent() != null) {
            getParent().requestDisallowInterceptTouchEvent(
                    event.getActionMasked() != MotionEvent.ACTION_UP
                    && event.getActionMasked() != MotionEvent.ACTION_CANCEL);
        }
        return true;
    }
    @Override public boolean performClick() { super.performClick(); return true; }

    // Responsive pinch (Claude 2026-12-01; user: "zoom pinch should be more responsive"). Android's ScaleGestureDetector
    // starts only when the finger span is >= config_minScalingSpan (25-27 mm in AOSP) AND has changed by more than
    // 2x touch slop, and onScroll pans only with ONE finger, so between the second finger landing and the detector
    // starting the map ignored the fingers entirely. Like MapKit's handlePinch (scale forwarded every update) and
    // Mapbox's own StandardScaleGestureDetector, we track two fingers ourselves: every move with >= 2 pointers applies
    // span ratio + focus shift immediately; the baseline is reset when a finger lands or lifts so nothing jumps.
    // ScaleGestureDetector is kept only for one-finger double-tap-drag (quick scale).
    private boolean pinchTracking;
    private float pinchSpan, pinchFocusX, pinchFocusY;
    private long pinchDownNs; private int pinchMoves; private boolean pinchFirstLogged;
    // Two-finger gesture kind (Claude 2026-12-01): decided once the fingers move past touch slop. TILT = both fingers
    // side by side, moving the same way vertically, span roughly unchanged (Apple Maps' two-finger tilt); else PINCH.
    // While undecided the pinch keeps applying (no added latency); the movement before the decision is under slop.
    private static final int MODE_UNDECIDED = 0, MODE_PINCH = 1, MODE_TILT = 2;
    private int twoFingerMode;
    private float startSpan, startFx, startFy, startY0, startY1;
    private int startId0 = -1, startId1 = -1;
    private void recordStarts(MotionEvent e, int skip) {
        startId0 = startId1 = -1;
        for (int i = 0; i < e.getPointerCount(); i++) {
            if (i == skip) continue;
            if (startId0 < 0) { startId0 = e.getPointerId(i); startY0 = e.getY(i); }
            else if (startId1 < 0) { startId1 = e.getPointerId(i); startY1 = e.getY(i); }
        }
    }
    private void classifyTwoFinger(MotionEvent e, float fx, float fy, float span) {
        float dFx = fx - startFx, dFy = fy - startFy, dSpan = span - startSpan;
        if (Math.abs(dFx) <= touchSlop && Math.abs(dFy) <= touchSlop && Math.abs(dSpan) <= touchSlop) return;
        boolean tilt = false;
        int a = e.findPointerIndex(startId0), b = e.findPointerIndex(startId1);
        if (a >= 0 && b >= 0 && Math.abs(dFy) > touchSlop && Math.abs(dFy) > 2 * Math.abs(dFx)
                && Math.abs(dSpan) < 0.5f * Math.abs(dFy)) {
            boolean sideBySide = Math.abs(e.getX(a) - e.getX(b)) > Math.abs(e.getY(a) - e.getY(b));
            tilt = sideBySide && (e.getY(a) - startY0) * (e.getY(b) - startY1) > 0;
        }
        twoFingerMode = tilt ? MODE_TILT : MODE_PINCH;
        DiagLog.log("two-finger " + (tilt ? "TILT" : "pinch") + " dFx=" + Math.round(dFx) + " dFy=" + Math.round(dFy)
                + " dSpan=" + Math.round(dSpan) + " pitchDeg=" + Math.round(Math.toDegrees(pitch)));
    }
    // Angle (radians, screen coords) of the line between the two tracked fingers, NaN if either is missing.
    private float twoFingerAngle(MotionEvent e) {
        int a = e.findPointerIndex(startId0), b = e.findPointerIndex(startId1);
        if (a < 0 || b < 0) return Float.NaN;
        return (float) Math.atan2(e.getY(b) - e.getY(a), e.getX(b) - e.getX(a));
    }
    private void trackPinch(MotionEvent e) {
        int action = e.getActionMasked();
        int skip = (action == MotionEvent.ACTION_POINTER_UP) ? e.getActionIndex() : -1;
        int count = 0; float sx = 0, sy = 0;
        for (int i = 0; i < e.getPointerCount(); i++) { if (i == skip) continue; sx += e.getX(i); sy += e.getY(i); count++; }
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL || count < 2) {
            if (pinchTracking && rotating) DiagLog.log("rotate end bearingDeg=" + Math.round(Math.toDegrees(bearing)));
            rotating = false;
            if (pinchTracking) DiagLog.log((twoFingerMode == MODE_TILT ? "tilt end pitchDeg=" + Math.round(Math.toDegrees(pitch)) + " " : "pinch end ")
                    + "moves=" + pinchMoves + " ms=" + (System.nanoTime() - pinchDownNs) / 1_000_000);
            pinchTracking = false;
            return;
        }
        float fx = sx / count, fy = sy / count, dev = 0;
        for (int i = 0; i < e.getPointerCount(); i++) {
            if (i == skip) continue;
            dev += (float) Math.hypot(e.getX(i) - fx, e.getY(i) - fy);
        }
        float span = dev / count;
        if (action == MotionEvent.ACTION_POINTER_DOWN || action == MotionEvent.ACTION_POINTER_UP || !pinchTracking) {
            if (!pinchTracking) { pinchDownNs = System.nanoTime(); pinchMoves = 0; pinchFirstLogged = false; twoFingerMode = MODE_UNDECIDED; }
            pinchTracking = true; pinchedThisGesture = true;
            stopMotion();
            pinchSpan = span; pinchFocusX = fx; pinchFocusY = fy;
            startSpan = span; startFx = fx; startFy = fy; recordStarts(e, skip);
            lastAngle = twoFingerAngle(e); rotateAccum = 0f; if (action != MotionEvent.ACTION_POINTER_UP) rotating = false;
            return;
        }
        if (action != MotionEvent.ACTION_MOVE || pinchSpan <= 0f || span <= 0f) return;
        if (twoFingerMode == MODE_UNDECIDED) classifyTwoFinger(e, fx, fy, span);
        if (twoFingerMode == MODE_TILT) {   // two fingers side by side moving up = more tilt, down = flatter
            float density = getResources().getDisplayMetrics().density;
            setPitchInternal(pitch - (float) Math.toRadians((fy - pinchFocusY) / density * TILT_DEG_PER_DP));
            pinchSpan = span; pinchFocusX = fx; pinchFocusY = fy;
            pinchMoves++;
            refreshVisible();
            return;
        }
        zoomAnchored(pinchFocusX, pinchFocusY, fx, fy, zoom * (span / pinchSpan));
        // Two-finger twist = rotate (user 2026-12-02). Screen angle grows clockwise (y down); the map follows the fingers.
        float angle = twoFingerAngle(e);
        if (!Float.isNaN(angle) && !Float.isNaN(lastAngle)) {
            float d = (float) Math.IEEEremainder(angle - lastAngle, 2 * Math.PI);
            if (!rotating) {
                rotateAccum += d;
                if (Math.abs(Math.toDegrees(rotateAccum)) >= ROTATE_START_DEG) {
                    rotating = true;
                    DiagLog.log("two-finger ROTATE start bearingDeg=" + Math.round(Math.toDegrees(bearing)));
                    rotateAnchored(fx, fy, -rotateAccum);
                }
            } else rotateAnchored(fx, fy, -d);
        }
        lastAngle = angle;
        pinchSpan = span; pinchFocusX = fx; pinchFocusY = fy;
        pinchMoves++;
        if (!pinchFirstLogged) {
            pinchFirstLogged = true;
            DiagLog.log("pinch first-move ms=" + (System.nanoTime() - pinchDownNs) / 1_000_000 + " spanPx=" + Math.round(span * 2));
        }
        refreshVisible();
    }
}
