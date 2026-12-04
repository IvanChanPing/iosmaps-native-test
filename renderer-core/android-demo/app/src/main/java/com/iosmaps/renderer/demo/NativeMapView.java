package com.iosmaps.renderer.demo;

import android.content.Context;
import android.opengl.GLSurfaceView;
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
 * Contract: UI owns camera/coverage, GL owns retained drawing resources, and the
 * existing tile worker prepares immutable paths. Camera uses z12 world tile units.
 * Latest-only snapshots drive on-demand frames, with no animation timer. Resize preserves
 * center and zoom; host saves/restores through Bundle. Limits are demo policy,
 * not recovered Apple camera semantics. TileStore fetches native iOS data only.
 * Visual: pale land, switchable Apple/current polygon, water, road and surface colors, blue points;
 * source styling limitations remain explicit in NativeGpuRenderer's layer owner.
 * Verification: Java parse-only check; actual gestures/rendering await Android build.
 */
public final class NativeMapView extends GLSurfaceView {
    private final NativeGpuRenderer gpu;
    private Consumer<String> renderErrorListener;
    private String renderFailure;
    private final GestureDetector gestures;
    private final ScaleGestureDetector scales;
    private TileStore tiles;
    private final List<Placement> visible = new ArrayList<>();
    private final List<Placement> drawable = new ArrayList<>();
    private NativeGpuRenderer.Tile[] sceneTiles;
    private List<TileStore.DrawTile> lastCoverage;
    private int coverageLevel = -1, coverageLeft, coverageRight, coverageTop, coverageBottom;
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
    private final double[] ground = new double[2];
    private final int touchSlop;

    public NativeMapView(Context context) {
        super(context);
        maxZoom = 256f * context.getResources().getDisplayMetrics().density;
        touchSlop = ViewConfiguration.get(context).getScaledTouchSlop();
        DiagLog.log("camera maxZoom=" + maxZoom + " (Apple VKCameraController maximumZoomLevel 21 @256pt tiles)");
        gpu = new NativeGpuRenderer(context, message -> post(() -> {
            renderFailure = message;
            if (renderErrorListener != null) renderErrorListener.accept(message);
        }));
        setEGLContextClientVersion(3);
        setEGLConfigChooser(NativeGpuRenderer::choose);
        setPreserveEGLContextOnPause(false);
        setRenderer(gpu);
        gpu.setRenderAgain(this::requestRender);   // upload-budget follow-up frames (GLSurfaceView.requestRender is thread-safe)
        setRenderMode(RENDERMODE_WHEN_DIRTY);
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
        });
    }

    // Purpose: replace the tile provider without reusing the previous provider's plan.
    // Invocation: MapActivity attaches its TileStore after creating the map view.
    // Contract: UI thread; force window/plan refresh even if XYZ bounds are identical.
    // Visual: the next frame uses the replacement provider's available coverage.
    // Verification: source/parse checks; provider replacement on-device unverified.
    public void setTileStore(TileStore value) {
        tiles = value;
        coverageLevel = -1;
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
            int z = tiles.levelFor((int) Math.floor(12 + Math.log(zoom) / Math.log(2)));
            int extent = 1 << z;
            double span = Math.scalb(1.0, 12 - z);
            int left = (int) Math.floor((centerX + exL / unit()) / span);
            int right = (int) Math.floor((centerX + exR / unit()) / span);
            int top = Math.max(0, (int) Math.floor((centerY + exT / unit()) / span));
            int bottom = Math.min(extent - 1, (int) Math.floor((centerY + exB / unit()) / span));
            boolean windowChanged;
            int borderZ = z, borderL = left, borderR = right, borderT = top, borderB = bottom;
            double borderSpan = span;
            if (rule("TESTAPP_LOD", 1d) > 0d) {
                // iOS per-tile level of detail (selectLod). coverageLevel -2 marks "selected by LOD" so switching
                // the live key either way rebuilds the list.
                List<Placement> next = selectLod(exL, exR, exT, exB);
                windowChanged = coverageLevel != -2 || !samePlacements(next, visible);
                if (windowChanged) { visible.clear(); visible.addAll(next); coverageLevel = -2; }
                // Border prefetch ring: around the finest selected tiles (the part nearest the camera), at their
                // level. A flat view has one level, so this is the same ring as before.
                int fz = -1;
                for (Placement placement : visible) fz = Math.max(fz, placement.key.z);
                if (fz >= 0) {
                    double fs = Math.scalb(1.0, 12 - fz);
                    int bl = Integer.MAX_VALUE, br = Integer.MIN_VALUE, bt = Integer.MAX_VALUE, bb = Integer.MIN_VALUE;
                    for (Placement placement : visible) {
                        if (placement.key.z != fz) continue;
                        int px = (int) Math.round(placement.x / fs), py = (int) Math.round(placement.y / fs);
                        bl = Math.min(bl, px); br = Math.max(br, px); bt = Math.min(bt, py); bb = Math.max(bb, py);
                    }
                    borderZ = fz; borderSpan = fs; borderL = bl; borderR = br; borderT = bt; borderB = bb;
                }
            } else {
                lodInfo = "";
                windowChanged = z != coverageLevel || left != coverageLeft
                        || right != coverageRight || top != coverageTop || bottom != coverageBottom;
                if (windowChanged) {
                    visible.clear();
                    for (int y = top; y <= bottom; y++) for (int x = left; x <= right; x++) {
                        int wrapped = Math.floorMod(x, extent);
                        visible.add(new Placement(new TileKey(z, wrapped, y), x * span, y * span, span));
                    }
                    coverageLevel = z;
                    coverageLeft = left; coverageRight = right;
                    coverageTop = top; coverageBottom = bottom;
                }
            }
            List<Placement> priority = new ArrayList<>(visible);
            priority.sort((a, b) -> Double.compare(a.distance(centerX, centerY), b.distance(centerX, centerY)));
            LinkedHashSet<TileKey> keys = new LinkedHashSet<>();
            for (Placement placement : priority) keys.add(placement.key);
            List<TileKey> visibleKeys = new ArrayList<>(keys);
            // Zoomed-out prefetch (Claude 2026-12-01, MapLibre DEFAULT_PREFETCH_ZOOM_DELTA = 4): after the
            // visible tiles, load the few tiles covering the view 4 levels out. Apple's fallback
            // (native_coverage.hpp, up to 5 ancestors) then always has something to draw while detail loads.
            List<TileKey> primary = new ArrayList<>(visibleKeys);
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
                    if (!primary.contains(key)) primary.add(key);
                }
            }
            tiles.update(TileRequestPlan.withBorder(primary, borderZ, borderL, borderR, borderT, borderB,
                    centerX, centerY, borderSpan, tiles.requestCapacity()), visibleKeys);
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
            coverageLevel = -1;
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
                    + " maxBlankTiles=" + traceMaxBlank + "/" + visibleCount + lodInfo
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
    private void stopMotion() {
        tilting = false;
        removeCallbacks(tiltStep);
        gliding = false;
        removeCallbacks(flingStep);
        zooming = false;
        removeCallbacks(zoomStep);
    }

    // Purpose: bind pending tile work to this view's attachment lifetime.
    // Invocation: Android attach/detach callbacks, including activity recreation.
    // Contract: remove the exact pending callback on detach; recompute on reattach.
    // Visual: returning to the map uses the current camera and resident tile data.
    // Verification: source lifecycle review; Android execution remains unverified.
    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        refreshVisible();
    }
    @Override protected void onDetachedFromWindow() {
        stopMotion();
        removeCallbacks(frameRefresh);
        refreshQueued = false;
        super.onDetachedFromWindow();
        // GLSurfaceView has joined the render thread and destroyed its EGL context.
        gpu.abandon();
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

    // iOS tile selection (Claude 2026-12-04; user: the zoomed-out tilted view dropped to 9-25 fps drawing 25-34 tiles).
    // Port of VectorKit gdc::FlatTileSelector (REA, VectorKit sha 306f8547: tilesInView 0x1b65b9c68, processTile
    // 0x1b65b3b70): walk the tile tree from a coarse level and split a tile into its 4 children only while its quad,
    // projected on screen, covers more than exp2(1.98 - 2*bias) * size^2 (VectorKit MapEngine builds two selectors:
    // size 256 bias 0, size 256 bias 0.5). A tile with a corner behind the camera is split, as in iOS; tiles wholly off
    // screen are dropped. Far tiles of a tilted view look small, so they stay coarse; a flat view still gets one level
    // (tile edges 254-508 px vs the old rectangle's 256-512 px) but only the tiles actually on screen.
    // Each accepted level maps to a level the server has (levelFor; style 1 serves 1-8,10,12,14). Where that makes a
    // coarse tile overlap finer ones, the coarse tile is replaced by its on-screen children at the finer level.
    // Live keys: TESTAPP_LOD (1 = this, 0 = old single-level rectangle), TESTAPP_LOD_TILE_PX (256),
    // TESTAPP_LOD_BIAS (0), TESTAPP_LOD_MAX_TILES (160). The view log line gains "lod=<tiles>@z<min>-<max>".
    private int lodVisits, lodCap, lodVMax;
    private double lodLimit;
    private final java.util.LinkedHashMap<Long, Placement> lodOut = new java.util.LinkedHashMap<>();
    private String lodInfo = "";
    private static double rule(String key, double fallback) {
        return com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl(key, fallback);
    }
    private List<Placement> selectLod(double exL, double exR, double exT, double exB) {
        double size = rule("TESTAPP_LOD_TILE_PX", 256d), bias = rule("TESTAPP_LOD_BIAS", 0d);
        lodLimit = Math.pow(2, 1.98 - 2 * bias) * size * size;
        lodCap = (int) rule("TESTAPP_LOD_MAX_TILES", 160d);
        lodVMax = Math.min(22, tiles.levelFor(64));
        int zc = (int) Math.floor(12 + Math.log(zoom) / Math.log(2));
        int v0 = Math.max(1, Math.min(zc, lodVMax) - 6);
        double sp = Math.scalb(1.0, 12 - v0);
        int extent = 1 << v0;
        int l = (int) Math.floor((centerX + exL / unit()) / sp), r = (int) Math.floor((centerX + exR / unit()) / sp);
        int t = Math.max(0, (int) Math.floor((centerY + exT / unit()) / sp));
        int b = Math.min(extent - 1, (int) Math.floor((centerY + exB / unit()) / sp));
        // Ground footprint of the screen (world units): the 4 screen corners on the ground, same rays as the old
        // rectangle. A tile is kept only if it touches this quad - this also drops tiles behind the camera, which a
        // projected-corner test cannot judge (iOS: geo::Intersect::encloses against the view frustum).
        double[] g = new double[2];
        for (int corner = 0; corner < 4; corner++) {
            groundOffset(corner == 1 || corner == 2 ? getWidth() : 0, corner >= 2 ? getHeight() : 0, g);
            lodTrap[2 * corner] = centerX + g[0] / unit();
            lodTrap[2 * corner + 1] = centerY + g[1] / unit();
        }
        lodOut.clear();
        lodVisits = 0;
        for (int y = t; y <= b; y++) for (int x = l; x <= r; x++) lodVisit(v0, x, y);
        int fixes = lodResolve();
        int minZ = 99, maxZ = -1;
        for (Placement placement : lodOut.values()) { minZ = Math.min(minZ, placement.key.z); maxZ = Math.max(maxZ, placement.key.z); }
        lodInfo = " lod=" + lodOut.size() + "@z" + minZ + "-" + maxZ + " lodVisits=" + lodVisits + " lodFixes=" + fixes;
        return new ArrayList<>(lodOut.values());
    }
    // processTile: c = 4 projected corners (x,y pairs, clockwise from top-left).
    private void lodVisit(int vz, int x, int y) {
        lodVisits++;
        double sp = Math.scalb(1.0, 12 - vz);
        double[] c = new double[8];
        int front = 0;
        if (project(x * sp, y * sp, c, 0)) front++;
        if (project((x + 1) * sp, y * sp, c, 2)) front++;
        if (project((x + 1) * sp, (y + 1) * sp, c, 4)) front++;
        if (project(x * sp, (y + 1) * sp, c, 6)) front++;
        if (!rectTouchesGround(x * sp, y * sp, (x + 1) * sp, (y + 1) * sp)) return;
        boolean split;
        if (front == 4) {
            double area = Math.abs((c[0] * c[3] - c[2] * c[1]) + (c[2] * c[5] - c[4] * c[3])
                    + (c[4] * c[7] - c[6] * c[5]) + (c[6] * c[1] - c[0] * c[7])) * 0.5;
            split = area > lodLimit;
        } else split = true;
        if (split && vz < lodVMax && lodOut.size() < lodCap && lodVisits < 4096) {
            for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) lodVisit(vz + 1, 2 * x + i, 2 * y + j);
            return;
        }
        int a = tiles.levelFor(vz), f = vz - a;
        lodPut(a, Math.floorDiv(x, 1 << f), y >> f);
    }
    private final double[] lodTrap = new double[8];
    // Separating-axis test: axis-aligned tile rectangle vs the convex ground footprint quad (lodTrap).
    private boolean rectTouchesGround(double x0, double y0, double x1, double y1) {
        double minX = Double.MAX_VALUE, maxX = -Double.MAX_VALUE, minY = Double.MAX_VALUE, maxY = -Double.MAX_VALUE;
        for (int i = 0; i < 4; i++) {
            minX = Math.min(minX, lodTrap[2 * i]); maxX = Math.max(maxX, lodTrap[2 * i]);
            minY = Math.min(minY, lodTrap[2 * i + 1]); maxY = Math.max(maxY, lodTrap[2 * i + 1]);
        }
        if (x1 < minX || x0 > maxX || y1 < minY || y0 > maxY) return false;
        for (int i = 0; i < 4; i++) {
            double ax = lodTrap[2 * i], ay = lodTrap[2 * i + 1], bx = lodTrap[(2 * i + 2) % 8], by = lodTrap[(2 * i + 3) % 8];
            double nx = ay - by, ny = bx - ax;
            double inside = Math.signum((lodTrap[(2 * i + 4) % 8] - ax) * nx + (lodTrap[(2 * i + 5) % 8] - ay) * ny);
            double best = Math.max(Math.max(((x0 - ax) * nx + (y0 - ay) * ny) * inside, ((x1 - ax) * nx + (y0 - ay) * ny) * inside),
                    Math.max(((x1 - ax) * nx + (y1 - ay) * ny) * inside, ((x0 - ax) * nx + (y1 - ay) * ny) * inside));
            if (best < 0) return false;
        }
        return true;
    }
    private boolean tileOnScreen(int z, int x, int y) {
        double sp = Math.scalb(1.0, 12 - z);
        return rectTouchesGround(x * sp, y * sp, (x + 1) * sp, (y + 1) * sp);
    }
    // ax is the unwrapped column (world copies stay distinct); the key wraps it.
    private void lodPut(int a, int ax, int ay) {
        long id = ((long) a << 56) ^ (((long) ax & 0xffffffL) << 28) ^ ay;
        if (lodOut.containsKey(id)) return;
        double sp = Math.scalb(1.0, 12 - a);
        lodOut.put(id, new Placement(new TileKey(a, Math.floorMod(ax, 1 << a), ay), ax * sp, ay * sp, sp));
    }
    // A coarse server tile that contains finer selected tiles is replaced by its on-screen children at the coarsest
    // finer level it contains (repeat for cascades). Returns how many coarse tiles were replaced.
    private int lodResolve() {
        int fixes = 0;
        for (int pass = 0; pass < 4; pass++) {
            List<Long> drop = new ArrayList<>();
            List<int[]> add = new ArrayList<>();
            for (java.util.Map.Entry<Long, Placement> entry : lodOut.entrySet()) {
                Placement p = entry.getValue();
                int finer = 99;
                for (Placement q : lodOut.values()) {
                    if (q.key.z <= p.key.z || q.key.z >= finer) continue;
                    if (q.x >= p.x && q.x + q.span <= p.x + p.span + 1e-9 && q.y >= p.y && q.y + q.span <= p.y + p.span + 1e-9) finer = q.key.z;
                }
                if (finer == 99) continue;
                drop.add(entry.getKey());
                double fs = Math.scalb(1.0, 12 - finer);
                int n = 1 << (finer - p.key.z), x0 = (int) Math.round(p.x / fs), y0 = (int) Math.round(p.y / fs);
                for (int j = 0; j < n; j++) for (int i = 0; i < n; i++)
                    if (tileOnScreen(finer, x0 + i, y0 + j)) add.add(new int[] {finer, x0 + i, y0 + j});
            }
            if (drop.isEmpty()) break;
            for (Long key : drop) lodOut.remove(key);
            for (int[] k : add) lodPut(k[0], k[1], k[2]);
            fixes += drop.size();
        }
        return fixes;
    }
    private static boolean samePlacements(List<Placement> a, List<Placement> b) {
        if (a.size() != b.size()) return false;
        for (int i = 0; i < a.size(); i++) {
            Placement p = a.get(i), q = b.get(i);
            if (!p.key.equals(q.key) || p.x != q.x || p.y != q.y) return false;
        }
        return true;
    }
    // World point (tile units, y down) -> screen px; the inverse of groundOffset (same camera: perspective(FOV) *
    // translate(0,0,-D) * rotateX(-pitch) * rotateZ(bearing)). False when the point is behind the camera.
    private boolean project(double wx, double wy, double[] out, int o) {
        int w = getWidth(), h = getHeight();
        double dx = (wx - centerX) * unit(), upMap = -(wy - centerY) * unit();
        double cb = Math.cos(bearing), sb = Math.sin(bearing);
        double gx = cb * dx - sb * upMap, gy = sb * dx + cb * upMap;   // screen-aligned, y up (inverse of unrotate)
        if (pitch == 0f) { out[o] = w / 2.0 + gx; out[o + 1] = h / 2.0 - gy; return true; }
        double tanH = Math.tan(Math.toRadians(NativeGpuRenderer.BUILDING_FOV_DEG) / 2), d = (h / 2.0) / tanH;
        double c = Math.cos(pitch), s = Math.sin(pitch);
        double vy = gy + d * s, vf = vy * s + d * c * c, vu = vy * c - d * c * s;   // eye (0,-d s,d c); f=(0,s,-c), u=(0,c,s)
        if (vf <= 1e-3 * d) return false;
        double ex = gx / vf, ey = vu / vf;
        out[o] = (ex * h / (tanH * w) + 1) * w / 2.0;
        out[o + 1] = (1 - ey / tanH) * h / 2.0;
        return true;
    }

    // Purpose: avoid replaying the same fallback tile for adjacent child rectangles.
    // Invocation: refreshVisible after native coverage resolves source placements.
    // Contract: merge only identical source geometry/world copy and exactly adjacent
    // rectangles with equal orthogonal extents. Never fill gaps, merge across wraps,
    // or change style order. Repeated passes allow four child cells to become one tile.
    // Visual: identical geographic coverage with fewer complete geometry replays.
    // Verification: boundary review and Java parser; real-device timing awaits build.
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
        if (sceneTiles == null) {
            NativeGpuRenderer.Tile[] scene = new NativeGpuRenderer.Tile[drawable.size()];
            for (int i = 0; i < drawable.size(); i++) {
                Placement p = drawable.get(i);
                scene[i] = new NativeGpuRenderer.Tile(p.draw.geometry, p.x, p.y, p.span,
                        p.left, p.top, p.right, p.bottom);
            }
            sceneTiles = scene;
        }
        NativeGpuRenderer.Scene snapshot = new NativeGpuRenderer.Scene(sceneTiles, centerX, centerY, unit(),
                getResources().getDisplayMetrics().density, pitch, mode, bearing, appleColors);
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
    private void groundOffset(float sx, float sy, double[] out) {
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
    private void setPitchInternal(float radians) {
        pitch = Float.isFinite(radians) ? Math.max(0f, Math.min(MAX_PITCH, radians)) : 0f;
    }
    // Map mode buttons (Claude 5zer 2026-12-02; user: "three buttons: one for regular map, one for 3D and one for Flyover").
    //   MODE_MAP     = the regular map, camera flat (pitch 0), with no raised buildings;
    //   MODE_3D      = camera tilted 45 deg, the app's own vector 3D buildings (iOS style-73);
    //   MODE_FLYOVER = camera tilted 45 deg, the LIVE iOS Flyover photo-3D streamed for wherever the camera is
    //                  (LiveFlyover, created on first use) instead of the vector buildings.
    // Two-finger tilt keeps working in every mode. Mode changes are logged ("mode ...").
    static final int MODE_MAP = 0, MODE_3D = 1, MODE_FLYOVER = 2;
    static final String[] MODE_NAMES = {"Map", "3D", "Flyover"};
    public int mode() { return mode; }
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

    public void setMode(int value) {
        if (value < MODE_MAP || value > MODE_FLYOVER || value == mode) return;
        if (value == MODE_FLYOVER && live == null) {
            live = new LiveFlyover(getContext(), () -> { requestRender(); return kotlin.Unit.INSTANCE; });
            live.setResourceLoading(resourceLoading);
            gpu.setLive(live);
        }
        if (mode == MODE_FLYOVER && value != MODE_FLYOVER && live != null) live.clearDiskCache();   // Flyover off -> free its disk cache
        int previous = mode;
        mode = value;
        stopMotion();
        float target = value == MODE_MAP ? 0f : (float) Math.toRadians(value == MODE_3D
                ? com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_3D_PITCH_DEG", 45d) : 45d);
        boolean animated = (value == MODE_3D && previous == MODE_MAP) || (value == MODE_MAP && previous == MODE_3D);
        if (animated) animatePitchTo(target); else setPitchInternal(target);
        DiagLog.log("mode " + MODE_NAMES[value] + " pitchDeg=" + Math.round(Math.toDegrees(target)) + " zoom=" + zoom
                + " tiltMs=" + (animated ? tiltMs : 0));
        refreshVisible();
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
        if (event.getActionMasked() == MotionEvent.ACTION_DOWN) pinchedThisGesture = false;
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
