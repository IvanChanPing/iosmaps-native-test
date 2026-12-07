package com.iosmaps.renderer.demo;

import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Bitmap;
import android.graphics.Paint;
import android.graphics.Path;
import android.view.View;
import android.view.animation.LinearInterpolator;

import com.iosmaps.rea.flyover.FlyoverRules;

import java.util.List;

/**
 * NavMapOverlay — UI owner of navigation artwork, hit testing and the follow camera.
 * NAV_GL_LAYER (default 1) publishes geographic drawing commands to the map GL frame;
 * 0 retains the original Canvas drawing path for A/B. Also owns the pre-trip dropped pin.
 *
 *  routeLine        — blue line (darker blue edge) along the route ahead; the part already driven is grey.
 *  carMarker        — iOS puck: blue #007AFF disc + shadow, white rim and rounded arrow pointing the way the car drives.
 *  destinationPin   — red circle with a white centre at the destination; the dropped pin is the same, before a trip.
 * Follow camera: heading-up, tilted, the car in the lower part of the screen; every new position glides there in one
 *   second (linear tween, no physics). Touching the map pauses following (the nav screen then shows "Recenter");
 *   recenter() resumes. overview() fits the whole route and pauses following.
 * STAND-IN: iOS draws the route/puck in VectorKit with its own styles and nav camera (VKNavCameraController pitch/distance
 *   from style values not read yet). Colours, widths, zoom, pitch and the car's screen position here are live-tunable
 *   keys (FlyoverRules): NAV_ROUTE_WIDTH_DP 5.8 + NAV_ROUTE_CASING_DP 1.5, NAV_ROUTE_COLOR 0xFF00A1FE / NAV_ROUTE_CASING_COLOR 0xFF004DE9 (the blue-line
 *   fill/stroke measured from maps.apple.com, memory reference_apple_directions_route_spec_2026_07_14) ... follow camera = iOS presets NAV_CAM_* (cameraPreset),
 *   NAV_FOLLOW_GLIDE_MS 1000.
 * Logging: DiagLog "iosnav overlay ..." on follow / recenter / overview changes. Status: compile-only; phone UNVERIFIED.
 */
final class NavMapOverlay extends View {
    private final NativeMapView map;
    private final float dp;
    private final Paint route = new Paint(Paint.ANTI_ALIAS_FLAG), done = new Paint(Paint.ANTI_ALIAS_FLAG),
            casing = new Paint(Paint.ANTI_ALIAS_FLAG), fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final float[] xy = new float[2];
    private final Path path = new Path();
    private NavSession session;
    private double[] droppedPin;          // {lat, lng} before a trip starts
    private boolean following = true;
    private boolean flat;
    private Runnable onFollowChanged;
    private Runnable onCamera;            // compass redraw on every camera move
    private float publishedZoom = Float.NaN;   // zoom level the current GL draw list's route widths were built for
    private ValueAnimator glide;
    private boolean entering; private double eLat, eLng, eBear;   // nav entry glide running + its newest target (enterGlide)
    private double camLat = Double.NaN, camLng, camBearing;   // where the follow camera currently is (deg)

    // Purpose: record the existing painter into geographic commands, never screen coordinates.
    // Invocation: session/status updates, camera notification and attached live-rule observation.
    // Contract: UI thread only; artwork becomes immutable before publication. No published bitmap
    // is recycled or redrawn. GL keeps its own texture cache. Geometry is copied once per route
    // identity; caches are pruned to the current list after every publication.
    // Visual: same pin, lights, walker, callout and car artwork; car heading uses the frame bearing.
    // Verification: javac/source checks; actual device pixels require UI acceptance.
    private java.util.ArrayList<NavGlLayer.Item> building;
    private final java.util.IdentityHashMap<List<double[]>, NavGlLayer.Polyline> lineCache = new java.util.IdentityHashMap<>();
    private final java.util.LinkedHashMap<String, Bitmap> artwork = new java.util.LinkedHashMap<>();
    private java.util.Set<String> usedArtwork;
    private java.util.Set<List<double[]>> usedLines;
    private boolean rasterizing, glLayer = true;
    private float rasterX, rasterY;
    private Object lastRules;
    // IosNavView deliberately returns early for ended sessions; clear the GL list on that notification too.
    private final NavSession.Listener endedListener = s -> { if (s.isEnded()) publishNavigation(); };
    private static final long RULE_CHECK_MS = 250; // no rule listener exists; attached UI-only poll, no redraw when unchanged
    private final Runnable checkRules = new Runnable() {
        @Override public void run() {
            if (!isAttachedToWindow()) return;
            Object rules = FlyoverRules.INSTANCE.getCurrent();
            if (rules != lastRules) { lastRules = rules; publishNavigation(); invalidate(); }
            postDelayed(this, RULE_CHECK_MS);
        }
    };

    NavMapOverlay(Context ctx, NativeMapView map) {
        super(ctx);
        this.map = map;
        dp = ctx.getResources().getDisplayMetrics().density;
        for (Paint p : new Paint[]{route, done, casing}) { p.setStyle(Paint.Style.STROKE); p.setStrokeCap(Paint.Cap.ROUND); p.setStrokeJoin(Paint.Join.ROUND); }
        map.setCameraListener(() -> {
            if (onCamera != null) onCamera.run();
            if (FlyoverRules.INSTANCE.getCurrent() != lastRules) {
                lastRules = FlyoverRules.INSTANCE.getCurrent(); publishNavigation();
            } else if (glLayer && session != null && !(Math.abs(zoomLevel() - publishedZoom) <= 0.05f)) {   // NaN-safe: republish if never published
                publishNavigation();   // route width follows zoom (iOS style table); GL list carries baked widths
            }
            if (!glLayer) postInvalidateOnAnimation();
        });
        map.setUserTouchListener(() -> { if (session != null && following) setFollowing(false, "user touched map"); });
        map.setTapListener(this::onMapTap);
        setWillNotDraw(false);
    }

    void setSession(NavSession s) {
        if (glide != null) glide.cancel();   // an old trip's camera glide must not keep moving the map (review B30)
        if (session != null) session.removeListener(endedListener);
        session = s; following = true; camLat = Double.NaN; invalidate();
        if (session != null) session.addListener(endedListener);
        publishNavigation();
    }
    void setDroppedPin(double[] ll) { droppedPin = ll == null ? null : ll.clone(); publishNavigation(); invalidate(); }
    boolean isFollowing() { return following; }
    void setOnFollowChanged(Runnable r) { onFollowChanged = r; }
    void setOnCamera(Runnable r) { onCamera = r; }
    double bearingDeg() { return Math.toDegrees(map.bearingRad()); }

    /** Purpose: apply Map card tilt without changing arrival's independent pitch rule.
     * Invocation: navigation entry and every saved style/3D change. Contract: UI thread; follow and
     * entry reuse their glides; a paused camera changes only tilt, retaining its framing and follow state.
     * Verification: javac/source review; on-device camera transitions unexercised. */
    void setFlat(boolean value) {
        flat = value;
        if (following) { update(); return; }
        if (glide != null) glide.cancel();
        final double lat = map.centerLat(), lng = map.centerLng();
        final float zoom = map.zoomValue(), bearing = map.bearingRad(), from = map.pitch(), to = followPitch();
        glide = ValueAnimator.ofFloat(0f, 1f);
        glide.setDuration(Math.max(0, (long) FlyoverRules.INSTANCE.dbl("NAV_FOLLOW_GLIDE_MS", 1000d)));
        glide.setInterpolator(IosNavView.IOS_EASE_IN_OUT);
        glide.addUpdateListener(a -> map.setNavCamera(lat, lng, zoom, bearing, from + (to - from) * (float) a.getAnimatedValue(), 0.5f));
        glide.start();
    }

    private float followPitch() {
        if (session != null && session.phase == NavSession.Phase.ARRIVED)   // iOS arrived styles 20/21: 0 deg (VERIFIED)
            return (float) Math.toRadians(FlyoverRules.INSTANCE.dbl("NAV_ARRIVAL_PITCH_DEG", 0d));
        if (flat) return 0f;
        return (float) Math.toRadians(cameraPreset()[0]);
    }

    /**
     * iOS navigation camera presets by distance to the next maneuver, decoded from the phone scene stylesheets
     * (scene-1152.styl / scene-1061@3x.styl, VectorKit 24B156; /tmp/navscreens/navcam2/out/answer.md):
     *   far  (> 310 m): pitch 58 deg, ideal puck Y 0  -> bottom of the viewable rect, height 420-440 m (~z17.92)
     *   near (100-310 m): pitch 20 deg, ideal Y 0.15 -> 85 % down the viewable rect
     *   turn (<= 100 m): pitch 0 deg, ideal Y 0.5 (centred), fallback camera distance 650 m (~z18.24)
     * Returns {pitchDeg, zoomLevel, viewableFraction}. Zoom for "near" keeps the far height: iOS fits the maneuver points
     * there (height 500-1600 m), which is NOT ported. All values are live hooks NAV_CAM_*.
     * PUCK ROW OVERRIDE (real iOS 26 nav recording /tmp/navtrk/rcvideo/x/session.mp4, frames 1316 s "0.4 mi" and 1342 s
     * "200 ft", saved captures/user-2026-12-07/frames/g1316.png, g1342.png): the car sits just above the road-name pill in
     * BOTH (screen 0.77 far, 0.74 at the turn; rect 0.206..0.81 of the screen) -> viewable fractions 0.93 / 0.885. The
     * decoded "turn = centred 0.5" did not show on screen, so the observed rows are the defaults; the near row is
     * interpolated (0.9). Pitch steep far / flat at the turn matches the recording.
     */
    // TILE-HEIGHT REWORK (2026-12-07): preset pitch/zoom and the puck row (followCarY / viewable fraction) assume the car and the
    // camera target are on flat ground. With terrain the target must include ground height, else the puck drifts off
    // its row on slopes. overview() fits the route on the flat plane for the same reason.
    private double[] cameraPreset() {
        FlyoverRules r = FlyoverRules.INSTANCE;
        double to = session != null && session.status != null ? session.status.toManeuver : Double.POSITIVE_INFINITY;
        if (to <= r.dbl("NAV_CAM_TURN_M", 100d))
            return new double[]{r.dbl("NAV_CAM_TURN_PITCH_DEG", 0d), r.dbl("NAV_CAM_TURN_Z", 18.24d), r.dbl("NAV_CAM_TURN_Y", 0.885d)};
        if (to <= r.dbl("NAV_CAM_NEAR_M", 310d))
            return new double[]{r.dbl("NAV_CAM_NEAR_PITCH_DEG", 20d), r.dbl("NAV_CAM_NEAR_Z", 17.92d), r.dbl("NAV_CAM_NEAR_Y", 0.9d)};
        return new double[]{r.dbl("NAV_CAM_FAR_PITCH_DEG", 58d), r.dbl("NAV_CAM_FAR_Z", 17.92d), r.dbl("NAV_CAM_FAR_Y", 0.93d)};
    }

    // Viewable rect (iOS calculateViewableScreenRectForEdgeInsets): between the bottom of the top sign and the top of the
    // road-name pill / bottom card, in px; set by IosNavView on every layout. 0/0 = unknown -> whole view.
    private float chromeTop, chromeBottom;
    private double lastPresetPitch = Double.NaN;
    void setChromeInsets(float top, float bottom) { chromeTop = top; chromeBottom = bottom; }

    /** iOS puck row: y = top + f*(bottom-top), clamped by half the puck (VectorKit puckScreenPoint 0x1b74bdddc). */
    private float followCarY(double fraction) {
        float h = getHeight();
        if (h <= 0) return 0.68f;
        float top = chromeTop > 0 ? chromeTop : 0, bottom = chromeBottom > top ? chromeBottom : h, half = puckBox() / 2f;
        float y = top + (float) fraction * (bottom - top);
        y = Math.max(top + half, Math.min(bottom - half, y));
        return y / h;
    }

    /**
     * Steps mode (iOS 'Steps', rc1 simrc-0042/0046: each swipe reframes the map on that maneuver): flat, north-up view
     * centred on the maneuver point, 0.5 s ease-in-out. Zoom hook NAV_STEPS_ZOOM_Z (16); zoom/curve STAND-IN.
     */
    void frameStep(double lat, double lng) {
        if (following) setFollowing(false, "steps");
        if (glide != null) glide.cancel();
        entering = false;
        final double sLat = map.centerLat(), sLng = map.centerLng(), b0 = Math.toDegrees(map.bearingRad()), db = NavEngine.angleDiff(0, b0);
        final float sZoom = Math.max(1e-6f, map.zoomValue()), sPitch = map.pitch();
        final float zoom = (float) (Math.pow(2, FlyoverRules.INSTANCE.dbl("NAV_STEPS_ZOOM_Z", 16d) - 17) * 16 * dp);
        glide = ValueAnimator.ofFloat(0f, 1f);
        glide.setDuration(500);
        glide.setInterpolator(IosNavView.IOS_EASE_IN_OUT);
        glide.addUpdateListener(a -> {
            float t = (float) a.getAnimatedValue();
            map.setNavCamera(sLat + (lat - sLat) * t, sLng + (lng - sLng) * t, (float) (sZoom * Math.pow(zoom / sZoom, t)),
                    (float) Math.toRadians(b0 + db * t), sPitch * (1 - t), 0.5f);
        });
        glide.start();
        DiagLog.log("iosnav steps frame " + Math.round(lat * 1e5) / 1e5 + "," + Math.round(lng * 1e5) / 1e5);
    }

    /** Compass tap: turn the map north up around the screen centre, 0.25 s ease-in-out (iOS curve/duration STAND-IN). */
    void northUp() {
        if (glide != null) glide.cancel();
        entering = false;
        if (following) setFollowing(false, "compass");
        final double lat = map.centerLat(), lng = map.centerLng(), b0 = Math.toDegrees(map.bearingRad()), db = NavEngine.angleDiff(0, b0);
        final float zoom = map.zoomValue(), pitch = map.pitch();
        glide = ValueAnimator.ofFloat(0f, 1f);
        glide.setDuration(250);
        glide.setInterpolator(IosNavView.IOS_EASE_IN_OUT);
        glide.addUpdateListener(a -> map.setNavCamera(lat, lng, zoom,
                (float) Math.toRadians(b0 + db * (float) a.getAnimatedValue()), pitch, 0.5f));
        glide.start();
    }

    /** "Recenter": back to the follow camera. */
    void recenter() { setFollowing(true, "recenter"); camLat = Double.NaN; update(); }

    /** "Overview": the whole remaining route on screen, north up, flat; following pauses. */
    void overview() {
        if (session == null || session.route == null) return;
        setFollowing(false, "overview");
        List<double[]> pl = session.route.polyline;
        double minX = 1e9, maxX = -1e9, minY = 1e9, maxY = -1e9;
        for (double[] p : pl) {
            double x = NativeMapView.worldX(p[1]), y = NativeMapView.worldY(p[0]);
            minX = Math.min(minX, x); maxX = Math.max(maxX, x); minY = Math.min(minY, y); maxY = Math.max(maxY, y);
        }
        if (getWidth() <= 0) return;
        // a straight north-south (or east-west) route has zero width (review B29): give each axis a minimum span
        double spanX = Math.max(maxX - minX, 1e-4) * 512, spanY = Math.max(maxY - minY, 1e-4) * 512;   // px at zoom 1
        // iOS overview scene (default 0x10018 branch): fixed insets L/R 50, T/B 40 pt, proportional L/R/B 0.0039216,
        // T 0.0901961, plus the client chrome (sign above, card below); pitch 0, north up. Hooks NAV_OVERVIEW_*.
        FlyoverRules r = FlyoverRules.INSTANCE;
        float w = getWidth(), h = getHeight();
        float left = (float) (r.dbl("NAV_OVERVIEW_SIDE_PT", 50d) * dp + 0.0039216 * w);
        float top = chromeTop + (float) (r.dbl("NAV_OVERVIEW_TOP_PT", 40d) * dp + r.dbl("NAV_OVERVIEW_TOP_FRAC", 0.0901961d) * h);
        float bottom = (chromeBottom > chromeTop ? chromeBottom : h) - (float) (r.dbl("NAV_OVERVIEW_BOTTOM_PT", 40d) * dp + 0.0039216 * h);
        if (bottom - top < h * 0.2f) { top = h * 0.2f; bottom = h * 0.8f; }   // chrome unknown / tiny screen: stay usable
        float zoom = (float) Math.min((w - 2 * left) / spanX, (bottom - top) / spanY);
        map.setNavCamera(NativeMapView.latOf((minY + maxY) / 2), NativeMapView.lngOf((minX + maxX) / 2), zoom, 0f, 0f,
                ((top + bottom) / 2f) / h);
    }

    private void setFollowing(boolean f, String why) {
        if (following == f) return;
        following = f;
        if (!f && glide != null) glide.cancel();
        DiagLog.log("iosnav overlay follow=" + f + " (" + why + ")");
        if (onFollowChanged != null) onFollowChanged.run();
    }

    /** Called on every session update: moves the follow camera towards the car and redraws. */
    void update() {
        invalidate();
        publishNavigation();
        NavSession s = session;
        if (s == null || !following || s.status == null || getWidth() <= 0) return;
        FlyoverRules r = FlyoverRules.INSTANCE;
        double toLat = s.status.lat, toLng = s.status.lng, toBearing = s.status.course;
        double[] preset = cameraPreset();   // iOS distance-to-maneuver camera (see cameraPreset)
        boolean arrived = s.phase == NavSession.Phase.ARRIVED;
        float zoom = (float) (Math.pow(2, (arrived ? 18.24d : preset[1]) - 17) * 16 * dp);   // z17 at 256-pt tiles = 16*density
        float pitch = followPitch();
        // car row: iOS viewable-rect formula; arrived styles use the centred ideal (0.5); flat 2D keeps the preset row
        float carY = followCarY(arrived ? 0.5d : preset[2]);
        if (lastPresetPitch != preset[0]) {   // log each preset change (far / near / turn) with its inputs
            DiagLog.log("iosnav cam preset pitch=" + preset[0] + " z=" + preset[1] + " f=" + preset[2] + " carY=" + carY
                    + " toManeuver=" + Math.round(s.status.toManeuver) + " chrome=" + Math.round(chromeTop) + "/" + Math.round(chromeBottom));
            lastPresetPitch = preset[0];
        }
        long ms = (long) r.dbl("NAV_FOLLOW_GLIDE_MS", 1000d);
        if (entering) { eLat = toLat; eLng = toLng; eBear = toBearing; return; }   // entry glide steers to the newest fix
        long enterMs = (long) r.dbl("NAV_ENTER_CAMERA_MS", 1000d);
        if (Double.isNaN(camLat) && ms > 0 && enterMs > 0) { enterGlide(toLat, toLng, toBearing, zoom, pitch, carY, enterMs); return; }
        if (Double.isNaN(camLat) || ms <= 0) {
            camLat = toLat; camLng = toLng; camBearing = toBearing;
            map.setNavCamera(camLat, camLng, zoom, (float) Math.toRadians(camBearing), pitch, carY);
            return;
        }
        final double fLat = camLat, fLng = camLng, fBear = camBearing, dBear = NavEngine.angleDiff(toBearing, fBear);
        final float fPitch = map.pitch();   // tilt changes (arrival flattens) glide too
        if (glide != null) glide.cancel();
        glide = ValueAnimator.ofFloat(0f, 1f);
        glide.setDuration(ms);
        glide.setInterpolator(new LinearInterpolator());
        glide.addUpdateListener(a -> {
            if (!following) return;
            float t = (float) a.getAnimatedValue();
            camLat = fLat + (toLat - fLat) * t; camLng = fLng + (toLng - fLng) * t; camBearing = fBear + dBear * t;
            map.setNavCamera(camLat, camLng, zoom, (float) Math.toRadians(camBearing), fPitch + (pitch - fPitch) * t, carY);
        });
        glide.start();
    }

    /**
     * Trip start / Recenter: glide from wherever the map is (flat or tilted, any zoom) into the tilted heading-up follow
     * camera instead of jumping. iOS GO capture 2026-12-05 (simulator video, journal): the map ends in a close tilted 3D
     * view ~1.7 s after GO; the motion itself fell in a recorder gap, so duration and curve are STAND-IN (live hook
     * NAV_ENTER_CAMERA_MS 1000 ms, 0 = jump as before; UIKit ease-in-out). New fixes during the glide move its target.
     * Zoom interpolates geometrically; the car's screen row moves from mid-screen to NAV_FOLLOW_CAR_Y.
     */
    private void enterGlide(double toLat, double toLng, double toBearing, float zoom, float pitch, float carY, long ms) {
        final double sLat = map.centerLat(), sLng = map.centerLng(), sBear = Math.toDegrees(map.bearingRad());
        final float sZoom = Math.max(1e-6f, map.zoomValue()), sPitch = map.pitch();
        eLat = toLat; eLng = toLng; eBear = toBearing;
        if (glide != null) glide.cancel();
        entering = true;
        glide = ValueAnimator.ofFloat(0f, 1f);
        glide.setDuration(ms);
        glide.setInterpolator(IosNavView.IOS_EASE_IN_OUT);
        glide.addUpdateListener(a -> {
            if (!following) return;
            float t = (float) a.getAnimatedValue();
            double b = sBear + NavEngine.angleDiff(eBear, sBear) * t;
            camLat = sLat + (eLat - sLat) * t; camLng = sLng + (eLng - sLng) * t; camBearing = b;
            map.setNavCamera(camLat, camLng, (float) (sZoom * Math.pow(zoom / sZoom, t)), (float) Math.toRadians(b),
                    sPitch + (followPitch() - sPitch) * t, 0.5f + (carY - 0.5f) * t);
        });
        glide.addListener(new android.animation.AnimatorListenerAdapter() {
            @Override public void onAnimationEnd(android.animation.Animator a) {
                entering = false; camLat = eLat; camLng = eLng; camBearing = eBear;
            }
        });
        glide.start();
        DiagLog.log("iosnav enter camera glide ms=" + ms + " zoom " + sZoom + "->" + zoom
                + " pitchDeg " + Math.round(Math.toDegrees(sPitch)) + "->" + Math.round(Math.toDegrees(pitch)));
    }

    @Override protected void onDraw(Canvas c) {
        if (onCamera != null) onCamera.run();
        if (glLayer) return;
        drawItems(c);
    }

    /** Purpose/Invocation: use the same ordered painter for Canvas A/B and GL list construction.
     * Contract: building intercepts strokes/markers; no geographic projection while recording.
     * Visual: original layer order and hook defaults. Verification: diff and javac checks. */
    private void drawItems(Canvas c) {
        FlyoverRules r = FlyoverRules.INSTANCE;
        NavSession s = session;
        if (s != null && s.route != null && !s.isEnded()) {
            // iOS 26 native route width (VectorKit 24B156, REA md::RouteLineSection::halfWidthAtZoom 0x1b6aa460c):
            // W = P94(z) * P437(z) * (1 + clamp((z - 16) * 0.35, 0, 2)); casing = P97(z) per side. Values per zoom from the
            // decoded native stylesheet (/tmp/navscreens/routeline/out/width-table.json). They are STYLE units: the final
            // style-unit -> on-screen point step is UNVERIFIED, so NAV_ROUTE_STYLE_UNIT_DP (1.0) maps them to dp
            // (1.0 keeps the old 5.8 / 1.5 look up to zoom 16). NAV_ROUTE_WIDTH_MODE: 0 flat, 1 elevated, 2 windshield.
            float unit = (float) r.dbl("NAV_ROUTE_STYLE_UNIT_DP", 1d) * dp;
            float[] wc = routeStyleWidth(zoomLevel(), (int) r.dbl("NAV_ROUTE_WIDTH_MODE", 0d));
            float w = wc[0] * unit;
            // (int)(long): a plain (int) cast of an opaque ARGB colour stored as a double (> Integer.MAX_VALUE) clamps to
            // 0x7FFFFFFF = half-transparent white, which made the route line invisible against the roads (2026-12-06).
            // Colours: iOS native style 5430 Route-Line-Base-Nav-Light, P92 fill #1197FF, P93 casing #004DE9 (REA-decoded STYL).
            casing.setStrokeWidth(w + 2 * wc[1] * unit); casing.setColor((int) (long) r.dbl(mode("NAV_ROUTE_CASING_COLOR"), (double) (night() ? 0xFF369EFFL : 0xFF004DE9L)));   // iOS nav casing
            route.setStrokeWidth(w); route.setColor((int) (long) r.dbl(mode("NAV_ROUTE_COLOR"), (double) (night() ? 0xFF0572F8L : 0xFF1197FFL)));   // iOS nav fill
            done.setStrokeWidth(w); done.setColor((int) (long) r.dbl("NAV_ROUTE_DONE_COLOR", (double) 0xFF9AA0A6L));
            List<double[]> pl = s.route.polyline;
            int carIdx = 0;
            if (s.status != null) {
                double along = s.status.along, acc = 0;
                for (int i = 1; i < pl.size(); i++) {
                    acc += NavEngine.hav(pl.get(i - 1)[0], pl.get(i - 1)[1], pl.get(i)[0], pl.get(i)[1]);
                    if (acc > along) { carIdx = i - 1; break; }
                    carIdx = i;
                }
            }
            drawAlternates(c, s);
            drawLine(c, pl, 0, carIdx + 1, done, null);
            drawLine(c, pl, carIdx, pl.size(), casing, null);
            drawLine(c, pl, carIdx, pl.size(), route, s.route);
            drawSignals(c, s);
            drawWalk(c, pl.get(pl.size() - 1), s.destLat, s.destLng);
            if (s.status != null && s.phase != NavSession.Phase.ARRIVED) drawRoadCallout(c, s);
            drawPin(c, s.destLat, s.destLng);
            if (s.status != null) drawCar(c, s.status.lat, s.status.lng, s.status.course);
        } else if (droppedPin != null) {
            drawPin(c, droppedPin[0], droppedPin[1]);
        }
    }

    // iOS native route-line style tables (style 5421 Route-Line-Widths, decoded from native-default-58552.styl): index = zoom
    // 0..23; P94 base width, P437 windshield gain, P97 casing per side. Rows: flat (65617=0), elevated (65617=1), windshield.
    private static final float[][] ROUTE_P94 = {
        {5.8f,5.8f,5.8f,5.8f,5.8f,5.8f,5.8f,5.8f,5.9f,6.0f,6.1f,6.2f,6.3f,7.4f,7.5f,8.6f,8.8f,8.8f,8.8f,8.8f,8.8f,8.8f,8.8f,8.8f},
        {6.8f,6.8f,6.8f,6.8f,6.8f,6.8f,6.8f,6.8f,6.9f,7.0f,7.1f,7.2f,7.3f,8.4f,8.5f,9.6f,9.8f,10.9f,12f,13f,14f,15f,15f,15f},
        {6.8f,6.8f,6.8f,6.8f,6.8f,6.8f,6.8f,6.8f,6.9f,7.0f,7.1f,7.2f,7.3f,8.4f,8.5f,9.6f,9.8f,10.9f,12f,13f,14f,15f,15f,15f}};
    private static final float[][] ROUTE_P437 = {
        {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1},
        {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1},
        {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1.5f,1.7f,1.7f,1.7f,1.7f,1.7f,1.7f}};
    private static final float[][] ROUTE_P97 = {
        {1.5f,1.5f,1.5f,1.5f,1.5f,1.5f,1.5f,1.5f,1.5f,1.5f,2,2,2,2,2,2,2.5f,2.5f,2.5f,3,3,3,3,3},
        {2,2,2,2,2,2,2,2,2,2,2.5f,2.5f,2.5f,2.5f,2.5f,2.5f,3,3,3,4,4,4,4,4},
        {2,2,2,2,2,2,2,2,2,2,2.5f,2.5f,2.5f,2.5f,2.5f,2.5f,3,3,6,6,6,6,6,6}};

    /** Current map zoom level: setNavCamera scale = 2^(z-17) * 16 * dp (same mapping as NAV_FOLLOW_ZOOM_Z). */
    private float zoomLevel() {
        return 17f + (float) (Math.log(Math.max(1e-6f, map.zoomValue()) / (16f * dp)) / Math.log(2));
    }

    /** {full fill width, casing per side} in style units at fractional zoom z (linear between the integer-zoom rows —
     * the native sampler is styleSampledValueForKeyAtZ; its exact in-between curve is UNVERIFIED). */
    static float[] routeStyleWidth(float z, int mode) {
        int m = Math.max(0, Math.min(2, mode));
        float zc = Math.max(0f, Math.min(23f, z));
        int i = (int) Math.floor(zc), j = Math.min(23, i + 1);
        float f = zc - i;
        float p94 = ROUTE_P94[m][i] + (ROUTE_P94[m][j] - ROUTE_P94[m][i]) * f;
        float p437 = ROUTE_P437[m][i] + (ROUTE_P437[m][j] - ROUTE_P437[m][i]) * f;
        float p97 = ROUTE_P97[m][i] + (ROUTE_P97[m][j] - ROUTE_P97[m][i]) * f;
        float gain = 1f + Math.max(0f, Math.min(2f, (z - 16f) * 0.35f));   // P243 16, P244 0.35, P245 2 (style 5420)
        return new float[]{p94 * p437 * gain, p97};
    }

    private final Paint altRoute = new Paint(Paint.ANTI_ALIAS_FLAG), altCasing = new Paint(Paint.ANTI_ALIAS_FLAG);
    private boolean showAlternates(NavSession s) {
        return FlyoverRules.INSTANCE.dbl("NAV_ALT_ROUTES", 1d) > 0 && s.phase != NavSession.Phase.ARRIVED && !s.alternates.isEmpty();
    }

    /**
     * Alternate routes (2026-12-06, user: "alternative routes ... clicking the line"): the other routes from the same reply,
     * under the main line in a paler blue; tap one to drive it (onMapTap). Colours = iOS native style 5449 "unselected nav
     * light" (REA-decoded STYL): P92 fill #6EC1FC, P93 casing #3896F6; hooks NAV_ALT_ROUTE_COLOR, NAV_ALT_ROUTE_CASING_COLOR,
     * NAV_ALT_ROUTES (1 on / 0 off).
     */
    /** Dark mode for the route colours (user 2026-12-07 "do dark mode too"): the phone's night mode, the same signal
     * IosNavView.isNight uses. iOS dark nav styles, REA-decoded STYL (/tmp/navscreens/routeline*, altocc): 5434 fill
     * #0572F8 casing #369EFF; occluded 5441 #106AC9 / #0B7BE3 a0.4; alternate 5484/5450 #5584BD / #508BCE; alternate
     * occluded 5485/5452 #4975AD / #4896EF a0.2. Every live colour key reads KEY_DARK instead of KEY in dark mode. */
    private boolean night() {
        return (getResources().getConfiguration().uiMode & android.content.res.Configuration.UI_MODE_NIGHT_MASK)
                == android.content.res.Configuration.UI_MODE_NIGHT_YES;
    }
    private String mode(String key) { return night() ? key + "_DARK" : key; }

    private void drawAlternates(Canvas c, NavSession s) {
        if (!showAlternates(s)) return;
        FlyoverRules r = FlyoverRules.INSTANCE;
        for (Paint p : new Paint[]{altRoute, altCasing}) { p.setStyle(Paint.Style.STROKE); p.setStrokeCap(Paint.Cap.ROUND); p.setStrokeJoin(Paint.Join.ROUND); }
        altCasing.setStrokeWidth(casing.getStrokeWidth()); altCasing.setColor((int) (long) r.dbl(mode("NAV_ALT_ROUTE_CASING_COLOR"), (double) (night() ? 0xFF508BCEL : 0xFF3896F6L)));
        altRoute.setStrokeWidth(route.getStrokeWidth()); altRoute.setColor((int) (long) r.dbl(mode("NAV_ALT_ROUTE_COLOR"), (double) (night() ? 0xFF5584BDL : 0xFF6EC1FCL)));
        // Only the parts that LEAVE the main route (user 2026-12-07 "one on top of the other, which one is the real line"):
        // where an alternate runs along the same street its points differ slightly, so the pale line peeked out from under
        // the main route. Shared stretches (both ends + midpoint within NAV_ALT_SHARED_M of the main line) are not drawn.
        List<double[]> main = s.route.polyline;
        if (altRunsFor != main) { altRuns.clear(); altRunsFor = main; }
        double tol = r.dbl("NAV_ALT_SHARED_M", 12d);
        if (tol != altRunsTol) { altRuns.clear(); altRunsTol = tol; }
        for (Paint p : new Paint[]{altCasing, altRoute}) for (NavRoute a : s.alternates) {
            int[] runs = altRuns.get(a.polyline);
            if (runs == null) { runs = divergentRuns(a.polyline, main, tol); altRuns.put(a.polyline, runs); }
            for (int i = 0; i + 1 < runs.length; i += 2) strokeRange(c, a.polyline, runs[i], runs[i + 1], p);
        }
    }
    private final java.util.IdentityHashMap<List<double[]>, int[]> altRuns = new java.util.IdentityHashMap<>();
    private List<double[]> altRunsFor;
    private double altRunsTol = Double.NaN;

    /** [from, to) point ranges of {@code alt} whose segments are NOT on {@code main} (within tolM metres). */
    private static int[] divergentRuns(List<double[]> alt, List<double[]> main, double tolM) {
        int n = alt.size();
        if (n < 2 || main.size() < 2 || !(tolM > 0)) return new int[]{0, n};
        boolean[] on = new boolean[n];
        for (int i = 0; i < n; i++) on[i] = nearLine(alt.get(i)[0], alt.get(i)[1], main, tolM);
        java.util.ArrayList<Integer> out = new java.util.ArrayList<>();
        int start = -1;
        for (int k = 0; k + 1 < n; k++) {
            double[] a = alt.get(k), b = alt.get(k + 1);
            boolean shared = on[k] && on[k + 1] && nearLine((a[0] + b[0]) / 2, (a[1] + b[1]) / 2, main, tolM);
            if (!shared && start < 0) start = k;
            if (shared && start >= 0) { out.add(start); out.add(k + 1); start = -1; }
        }
        if (start >= 0) { out.add(start); out.add(n); }
        int[] runs = new int[out.size()];
        for (int i = 0; i < runs.length; i++) runs[i] = out.get(i);
        // User 2026-12-07 ("Now a gap"): a run used to begin at the alternate's LAST point within tolM of the main route,
        // which can sit up to tolM off it, leaving a visible gap at the junction. Grow each run back (and forward) over the
        // shared points, up to 3 x tolM of path, to the point that lies CLOSEST to the main route, so the pale line meets it.
        // The extra piece runs under the main route (alternates are drawn first), so nothing new peeks out.
        for (int r = 0; r + 1 < runs.length; r += 2) {
            runs[r] = joinIndex(alt, main, runs[r], -1, 3 * tolM);
            if (runs[r + 1] < n) runs[r + 1] = joinIndex(alt, main, runs[r + 1] - 1, +1, 3 * tolM) + 1;
        }
        return runs;
    }
    /** Walks from alt[i] in direction dir over at most maxPathM metres and returns the index closest to the main line. */
    private static int joinIndex(List<double[]> alt, List<double[]> main, int i, int dir, double maxPathM) {
        int best = i; double bestD = distToLine(alt.get(i)[0], alt.get(i)[1], main), path = 0;
        for (int j = i + dir; j >= 0 && j < alt.size(); j += dir) {
            double[] a = alt.get(j - dir), b = alt.get(j);
            double mLng = 111320d * Math.cos(Math.toRadians(a[0]));
            path += Math.hypot((b[0] - a[0]) * 111320d, (b[1] - a[1]) * mLng);
            if (path > maxPathM) break;
            double d = distToLine(b[0], b[1], main);
            if (d < bestD) { bestD = d; best = j; }
        }
        return best;
    }
    private static boolean nearLine(double lat, double lng, List<double[]> line, double tolM) {
        return distToLine(lat, lng, line) <= tolM;
    }
    private static double distToLine(double lat, double lng, List<double[]> line) {
        double best = Double.MAX_VALUE;
        double mLat = 111320d, mLng = 111320d * Math.cos(Math.toRadians(lat));
        for (int j = 0; j + 1 < line.size(); j++) {
            double[] p = line.get(j), q = line.get(j + 1);
            double ax = (p[1] - lng) * mLng, ay = (p[0] - lat) * mLat, bx = (q[1] - lng) * mLng, by = (q[0] - lat) * mLat;
            double dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
            double t = len2 > 0 ? Math.max(0, Math.min(1, -(ax * dx + ay * dy) / len2)) : 0;
            double x = ax + t * dx, y = ay + t * dy;
            best = Math.min(best, x * x + y * y);
        }
        return Math.sqrt(best);
    }

    /** Tap: the nearest alternate line within NAV_ALT_TAP_DP (24 dp) of the finger becomes the route. */
    private void onMapTap(float x, float y) {
        NavSession s = session;
        if (s == null || s.isEnded() || s.route == null || !showAlternates(s)) return;
        double best = FlyoverRules.INSTANCE.dbl("NAV_ALT_TAP_DP", 24d) * dp, bestD = Double.MAX_VALUE;
        int pick = -1;
        float[] a = new float[2], b = new float[2];
        for (int k = 0; k < s.alternates.size(); k++) {
            List<double[]> pl = s.alternates.get(k).polyline;
            boolean have = false;
            for (double[] p : pl) {
                if (!map.latLngToScreen(p[0], p[1], b)) { have = false; continue; }
                double d = have ? segDist(x, y, a[0], a[1], b[0], b[1]) : Math.hypot(x - b[0], y - b[1]);
                if (d < bestD) { bestD = d; if (d <= best) pick = k; }
                a[0] = b[0]; a[1] = b[1]; have = true;
            }
        }
        DiagLog.log("iosnav alt tap x=" + Math.round(x) + " y=" + Math.round(y) + " nearestPx=" + Math.round(bestD) + " pick=" + pick
                + " alternates=" + s.alternates.size());
        if (pick >= 0 && s.selectAlternate(pick)) { publishNavigation(); invalidate(); }
    }

    private static double segDist(float px, float py, float ax, float ay, float bx, float by) {
        double dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
        double t = len2 == 0 ? 0 : Math.max(0, Math.min(1, ((px - ax) * dx + (py - ay) * dy) / len2));
        return Math.hypot(px - (ax + t * dx), py - (ay + t * dy));
    }

    /**
     * Polyline [from, to) as one path. Traffic colouring is NOT drawn yet: VERIFIED (REA GeoServices
     * -[GEORouteTrafficBuilder _buildTrafficForRoute:toDistance:], -[MNGuidanceManager _trafficColorForRoute:...]) that
     * trafficColorOffsets are metres along the leg and that colour 4 is what iOS uses when there is no traffic data, but the
     * meaning of the other codes is not read yet, so the whole line stays blue (traffic param kept for that later step).
     */
    private void drawLine(Canvas c, List<double[]> pl, int from, int to, Paint p, NavRoute traffic) {
        strokeRange(c, pl, from, to, p);
    }

    private void strokeRange(Canvas c, List<double[]> pl, int from, int to, Paint p) {
        if (rasterizing) return; // walking-badge rasterization must not bake the geographic leg into its bitmap
        if (building != null) {
            NavGlLayer.Polyline geo = lineCache.get(pl);
            if (geo == null) { geo = new NavGlLayer.Polyline(pl); lineCache.put(pl, geo); }
            usedLines.add(pl);
            // routeHiddenPart colours (iOS occluded styles 5438-5443 light: fill #006DDC, casing #0031AC a0.4); the overall
            // faintness 0.2 is MEASURED from the real iOS capture simrc-0070 (line behind the building at The Embarcadero),
            // so defaults are fill 0x33006DDC and casing 0x140031AC (0.4 x 0.2). Only the main route and its casing.
            boolean dark = night();   // dark: occluded 5441 #106AC9 / #0B7BE3 a0.4, alternate 5452 #4975AD / #4896EF a0.2 (x0.2 alike)
            int hidden = p == route ? puckColor(mode("NAV_ROUTE_OCCLUDED_COLOR"), dark ? 0x33106AC9L : 0x33006DDCL)
                    : p == casing ? puckColor(mode("NAV_ROUTE_OCCLUDED_CASING_COLOR"), dark ? 0x140B7BE3L : 0x140031ACL)
                    // Alternate routes (user 2026-12-07: "secondary line colour thru buildings"). VERIFIED by Codex from the
                    // native stylesheet bytes (/tmp/navscreens/altocc/out/answer.md): Route-Line-Unselected.Nav-Occluded-Light
                    // (style 5481 -> 5451) fill #3FA6EE a1, casing #1B7ADB a0.4; same Greater pass + zoom>15 gate as the main
                    // route. The extra x0.2 faintness is the main route's measured on-screen factor (simrc-0070), applied alike.
                    : p == altRoute ? puckColor(mode("NAV_ALT_ROUTE_OCCLUDED_COLOR"), dark ? 0x334975ADL : 0x333FA6EEL)
                    : p == altCasing ? puckColor(mode("NAV_ALT_ROUTE_OCCLUDED_CASING_COLOR"), dark ? 0x0A4896EFL : 0x141B7ADBL) : 0;
            building.add(new NavGlLayer.Line(geo, from, to, p.getColor(), p.getStrokeWidth(), 0, 0, hidden));
            return;
        }
        path.reset();
        boolean open = false;
        for (int i = Math.max(0, from); i < Math.min(pl.size(), to); i++) {
            if (!map.latLngToScreen(pl.get(i)[0], pl.get(i)[1], xy)) { open = false; continue; }
            if (!open) { path.moveTo(xy[0], xy[1]); open = true; } else path.lineTo(xy[0], xy[1]);
        }
        c.drawPath(path, p);
    }

    /**
     * Walking leg (iOS arrival simrc-0096): when the drive ends away from the destination, a blue line from the route's end
     * to the place and a round walker badge (white, orange ring) where you leave the car. Line painted like the route;
     * badge size/colours by eye (STAND-IN). Skipped when the route ends within NAV_WALK_MIN_M (10 m) of the destination.
     */
    private void drawWalk(Canvas c, double[] end, double dLat, double dLng) {
        if (NavEngine.hav(end[0], end[1], dLat, dLng) < FlyoverRules.INSTANCE.dbl("NAV_WALK_MIN_M", 10d)) return;
        List<double[]> leg = java.util.Arrays.asList(end, new double[]{dLat, dLng});
        strokeRange(c, leg, 0, 2, casing);
        strokeRange(c, leg, 0, 2, route);
        if (recording()) {
            recordMarker("walk", end[0], end[1], 28 * dp, 28 * dp, 0.5f, 0.5f, Double.NaN,
                    canvas -> drawWalk(canvas, end, dLat, dLng));
            return;
        }
        if (!projectMarker(end[0], end[1])) return;
        float x = xy[0], y = xy[1], rr = 11 * dp;
        fill.setStyle(Paint.Style.FILL); fill.setColor(0xFFFFFFFF); c.drawCircle(x, y, rr, fill);
        fill.setStyle(Paint.Style.STROKE); fill.setStrokeWidth(2 * dp); fill.setColor(0xFFFF9F0A); c.drawCircle(x, y, rr, fill);
        fill.setColor(0xFF000000); fill.setStrokeWidth(1.6f * dp); fill.setStrokeCap(Paint.Cap.ROUND);
        c.drawLine(x, y - 3 * dp, x - 1 * dp, y + 2.5f * dp, fill);                     // body
        c.drawLine(x - 1 * dp, y + 2.5f * dp, x - 3.5f * dp, y + 7 * dp, fill);         // back leg
        c.drawLine(x - 1 * dp, y + 2.5f * dp, x + 2.5f * dp, y + 7 * dp, fill);         // front leg
        c.drawLine(x - 0.5f * dp, y - 1.5f * dp, x + 3 * dp, y + 1 * dp, fill);         // arms
        c.drawLine(x - 0.5f * dp, y - 1.5f * dp, x - 3 * dp, y + 0.5f * dp, fill);
        fill.setStyle(Paint.Style.FILL); c.drawCircle(x + 0.5f * dp, y - 5.5f * dp, 1.7f * dp, fill);   // head
    }

    /**
     * Traffic lights on the route (iOS SF drive 2026-12-05: traffic-light icons along the blue line). Positions are iOS's
     * own (WaypointRoute.trafficSignals via the relay); only lights within NAV_TRAFFIC_LIGHT_RANGE_M (1500) of the car.
     * Icon = small dark rounded box with red / yellow / green dots standing on the point: STAND-IN look by eye (iOS's
     * VectorKit artwork not extracted). Hook NAV_TRAFFIC_LIGHTS (1 on, 0 off).
     */
    private void drawSignals(Canvas c, NavSession s) {
        FlyoverRules r = FlyoverRules.INSTANCE;
        if (r.dbl("NAV_TRAFFIC_LIGHTS", 1d) <= 0 || s.status == null || s.phase == NavSession.Phase.ARRIVED) return;
        double range = r.dbl("NAV_TRAFFIC_LIGHT_RANGE_M", 1500d);
        for (double[] g : s.route.signals) {
            if (g[2] != 1 || NavEngine.hav(s.status.lat, s.status.lng, g[0], g[1]) > range) continue;
            drawSignal(c, g[0], g[1]);
        }
    }

    /** Purpose/Visual: preserve the dark traffic-light box and its three colored dots as cached artwork.
     * Invocation: drawSignals, UI only. Contract: one light per geographic marker; same Canvas body.
     * Verification: source/javac; GPU sampling not exercised. */
    private void drawSignal(Canvas c, double lat, double lng) {
        if (recording()) {
            recordMarker("signal", lat, lng, 16 * dp, 30 * dp, 0.5f, 0.9f, Double.NaN,
                    canvas -> drawSignal(canvas, lat, lng));
            return;
        }
        if (!projectMarker(lat, lng)) return;
        float w = 10 * dp, h = 22 * dp, cr = 3 * dp, dot = 2.5f * dp;
            float x = xy[0], b = xy[1] - 2 * dp, t = b - h;
            fill.setStyle(Paint.Style.FILL);
            fill.setColor(0x40000000); c.drawRoundRect(x - w / 2, t + 1.5f * dp, x + w / 2, b + 1.5f * dp, cr, cr, fill);
            fill.setColor(0xFFFFFFFF); c.drawRoundRect(x - w / 2 - dp, t - dp, x + w / 2 + dp, b + dp, cr + dp, cr + dp, fill);
            fill.setColor(0xFF2C2C2E); c.drawRoundRect(x - w / 2, t, x + w / 2, b, cr, cr, fill);
            float cy = (t + b) / 2, step = 6.5f * dp;
            fill.setColor(0xFFFF3B30); c.drawCircle(x, cy - step, dot, fill);
            fill.setColor(0xFFFFCC00); c.drawCircle(x, cy, dot, fill);
            fill.setColor(0xFF34C759); c.drawCircle(x, cy + step, dot, fill);
    }

    private final Paint calloutText = new Paint(Paint.ANTI_ALIAS_FLAG);
    /**
     * Road-name callout at the next turn (iOS SF drive 2026-12-05: white street callouts at the turn, e.g. "Green St"):
     * the road the car turns onto, on a white rounded label just above the maneuver point (polyline[step.endIndex]).
     * Blue text like the road pill. STAND-IN look (iOS draws these in VectorKit; size/colours by eye).
     * Hook NAV_ROAD_CALLOUT (1 = on, 0 = off).
     */
    private void drawRoadCallout(Canvas c, NavSession s) {
        if (FlyoverRules.INSTANCE.dbl("NAV_ROAD_CALLOUT", 1d) <= 0) return;
        List<NavRoute.Step> steps = s.route.steps;
        int i = s.status.step;
        if (i < 0 || i >= steps.size()) return;
        NavRoute.Step st = steps.get(i);
        if (st.endIndex < 0 || st.endIndex >= s.route.polyline.size() || st.names.isEmpty()
                || st.maneuver.contains("ARRIVE") || st.maneuver.contains("START_ROUTE")) return;
        double[] p = s.route.polyline.get(st.endIndex);
        String name = st.names.get(0);
        calloutText.setTextSize(15 * dp); calloutText.setColor(0xFF007AFF);
        calloutText.setTypeface(android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.NORMAL));
        float tw = calloutText.measureText(name), padX = 10 * dp, h = 28 * dp, cr = 9 * dp;
        if (recording()) {
            recordMarker("callout:" + name, p[0], p[1], tw + 2 * padX + 4 * dp, 40 * dp, 0.5f, 1f, Double.NaN,
                    canvas -> drawRoadCallout(canvas, s));
            return;
        }
        if (!projectMarker(p[0], p[1])) return;
        float l = xy[0] - tw / 2 - padX, b = xy[1] - 8 * dp, t = b - h;
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(0x33000000); c.drawRoundRect(l, t + 1.5f * dp, l + tw + 2 * padX, b + 1.5f * dp, cr, cr, fill);
        fill.setColor(0xFFFFFFFF); c.drawRoundRect(l, t, l + tw + 2 * padX, b, cr, cr, fill);
        c.drawText(name, l + padX, (t + b) / 2 - (calloutText.descent() + calloutText.ascent()) / 2, calloutText);
    }

    private void drawPin(Canvas c, double lat, double lng) {
        if (recording()) {
            recordMarker("pin", lat, lng, 32 * dp, 36 * dp, 0.5f, 0.5f, Double.NaN,
                    canvas -> drawPin(canvas, lat, lng));
            return;
        }
        if (!projectMarker(lat, lng)) return;
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(0x40000000); c.drawCircle(xy[0], xy[1] + 2 * dp, 13 * dp, fill);
        fill.setColor(0xFFFF3B30); c.drawCircle(xy[0], xy[1], 12 * dp, fill);
        fill.setColor(0xFFFFFFFF); c.drawCircle(xy[0], xy[1], 4.5f * dp, fill);
    }

    private void drawCar(Canvas c, double lat, double lng, double courseDeg) {
        if (recording()) {
            float box = puckBox();   // square holding the iOS 192px puck art (disc + shadow + ring + arrow)
            String look = Math.round(box) + ":" + puckColor("NAV_PUCK_CIRCLE_COLOR", 0xFF007AFFL) + ":" + puckColor("NAV_PUCK_ARROW_COLOR", 0xFFFFFFFFL);
            // behind a building: iOS occluded puck styles (REA arrowpuck answer, z16+, light and dark): circle #719DDF,
            // circle and arrow opacity 0.6. Hooks NAV_PUCK_OCCLUDED_CIRCLE_COLOR / NAV_PUCK_OCCLUDED_ALPHA.
            int occCircle = puckColor("NAV_PUCK_OCCLUDED_CIRCLE_COLOR", 0xFF719DDFL);
            int occAlpha = Math.round(255f * (float) Math.max(0d, Math.min(1d, FlyoverRules.INSTANCE.dbl("NAV_PUCK_OCCLUDED_ALPHA", 0.6d))));
            String occ = ":occ:" + occCircle + ":" + occAlpha;
            recordMarker("car-disc:" + look, lat, lng, box, box, 0.5f, 0.5f, Double.NaN,
                    canvas -> drawCarDisc(canvas, rasterX, rasterY), "car-disc:" + look + occ,
                    canvas -> { int save = canvas.saveLayerAlpha(null, occAlpha);
                        drawCarDisc(canvas, rasterX, rasterY, occCircle); canvas.restoreToCount(save); });
            recordMarker("car-arrow:" + look, lat, lng, box, box, 0.5f, 0.5f, courseDeg,
                    canvas -> drawCarArrow(canvas, rasterX, rasterY), "car-arrow:" + look + occ,
                    canvas -> { int save = canvas.saveLayerAlpha(null, occAlpha);
                        drawCarArrow(canvas, rasterX, rasterY); canvas.restoreToCount(save); });
            return;
        }
        if (!map.latLngToScreen(lat, lng, xy)) return;
        float x = xy[0], y = xy[1];
        drawCarDisc(c, x, y);
        // arrow direction on screen = course minus the map's rotation (screen angle of a map direction c is c - bearing,
        // from the inverse projection in NativeMapView.latLngToScreen); heading-up camera sets bearing = course -> arrow up
        float screenDeg = (float) (courseDeg - Math.toDegrees(map.bearingRad()));
        c.save(); c.rotate(screenDeg, x, y);
        drawCarArrow(c, x, y);
        c.restore();
    }

    // iOS navigation puck (VectorKit 24B156 fallback art, decoded in /tmp/navscreens/arrowpuck/out):
    //   assets/ios_puck_circle.png = puckCircle_3x (white disc r84/192 px + soft drop shadow outside it),
    //   assets/ios_puck_arrow.png  = drivingPuckArrowMask_3x alpha (white rim r70..84 + rounded notched arrow).
    // iOS styles Puck-Light/Dark-Base: circle #007AFF, arrow #FFFFFF (both modes). The disc art is tinted by MULTIPLY
    // (white -> blue, black shadow stays black); the mask is filled with the arrow colour (SRC_IN, alpha-only as the
    // TextureAlphaMask shader does). Size: real iOS capture simrc-0061 blue disc 115 px @3x = 38.3 pt -> full disc
    // (r84 vs blue r70) ~46 pt = hook NAV_PUCK_DP. Still flat on screen: the iOS 3D badge tilt is not ported yet.
    private Bitmap puckCircleArt, puckArrowArt;
    private Bitmap puckArt(String name) {
        try (java.io.InputStream in = getContext().getAssets().open(name)) {
            return android.graphics.BitmapFactory.decodeStream(in);
        } catch (java.io.IOException e) {
            DiagLog.log("nav puck art missing " + name + " " + e);
            return null;
        }
    }
    private int puckColor(String key, long fallback) { return (int) (long) FlyoverRules.INSTANCE.dbl(key, (double) fallback); }
    /** Side of the square the 192 px art fills: the white disc edge (r84) spans NAV_PUCK_DP. */
    private float puckBox() { return (float) FlyoverRules.INSTANCE.dbl("NAV_PUCK_DP", 46d) * dp * 192f / 168f; }
    private void drawPuckArt(Canvas c, float x, float y, Bitmap art, android.graphics.ColorFilter tint) {
        if (art == null) return;
        float h = puckBox() / 2f;
        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        p.setColorFilter(tint);
        c.drawBitmap(art, null, new android.graphics.RectF(x - h, y - h, x + h, y + h), p);
    }

    /** Purpose/Visual: carPuckDisc — iOS blue (#007AFF) disc with its soft drop shadow, never rotated.
     * Invocation: Canvas path or one-time UI rasterization. Verification: javac + offline composite only. */
    private void drawCarDisc(Canvas c, float x, float y) {
        drawCarDisc(c, x, y, puckColor("NAV_PUCK_CIRCLE_COLOR", 0xFF007AFFL));
    }
    private void drawCarDisc(Canvas c, float x, float y, int circle) {
        if (puckCircleArt == null) puckCircleArt = puckArt("ios_puck_circle.png");
        drawPuckArt(c, x, y, puckCircleArt, null);   // white disc + its soft shadow, as drawn
        // blue face only up to the middle of the white rim (r77 of 192): tinting the whole disc left a blue
        // anti-aliased sliver outside the rim (offline composite /tmp/navscreens/puck-android-preview.png)
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(circle);
        c.drawCircle(x, y, puckBox() * 77f / 192f, fill);
    }

    /** Purpose/Visual: carPuckArrow — white rim ring + rounded notched white arrow; GL rotates it by course.
     * Invocation: original Canvas rotation or GL marker quad. Verification: javac + offline composite only. */
    private void drawCarArrow(Canvas c, float x, float y) {
        if (puckArrowArt == null) puckArrowArt = puckArt("ios_puck_arrow.png");
        drawPuckArt(c, x, y, puckArrowArt, new android.graphics.PorterDuffColorFilter(
                puckColor("NAV_PUCK_ARROW_COLOR", 0xFFFFFFFFL), android.graphics.PorterDuff.Mode.SRC_IN));
    }

    /** Purpose: publish an immutable, ordered draw list and wake the on-demand GL surface.
     * Invocation: all navigation data setters/updates and live-rule identity changes.
     * Contract: UI only, no GL calls; one volatile reference swap in NativeMapView's renderer.
     * Empty/ended navigation clears prior commands. A/B choice travels with this same list.
     * Verification: source invariants and javac; device presentation not exercised. */
    private void publishNavigation() {
        if (building != null) return;
        glLayer = FlyoverRules.INSTANCE.dbl("NAV_GL_LAYER", 1d) > 0d;
        if (!glLayer) { map.setNavDrawList(NavGlLayer.DrawList.CANVAS); return; }
        publishedZoom = zoomLevel();
        building = new java.util.ArrayList<>();
        usedArtwork = new java.util.HashSet<>();
        usedLines = java.util.Collections.newSetFromMap(new java.util.IdentityHashMap<>());
        try {
            drawItems(new Canvas());
            // route-behind-buildings: on above zoom NAV_ROUTE_OCCLUDED_MIN_Z (iOS: off at zoom <= 15), NAV_ROUTE_OCCLUSION 0 = off
            boolean hide = FlyoverRules.INSTANCE.dbl("NAV_ROUTE_OCCLUSION", 1d) > 0d;
            map.setNavDrawList(new NavGlLayer.DrawList(true, building,
                    hide ? (float) FlyoverRules.INSTANCE.dbl("NAV_ROUTE_OCCLUDED_MIN_Z", 15d) : Float.NaN,
                    (float) FlyoverRules.INSTANCE.dbl("NAV_ROUTE_DEPTH_LIFT_PX", 2d)));
            artwork.keySet().retainAll(usedArtwork);
            lineCache.keySet().retainAll(usedLines);
        } finally { building = null; usedArtwork = null; usedLines = null; }
    }

    private boolean recording() { return building != null && !rasterizing; }
    private boolean projectMarker(double lat, double lng) {
        if (!rasterizing) return map.latLngToScreen(lat, lng, xy);
        xy[0] = rasterX; xy[1] = rasterY; return true;
    }

    /** Purpose: render the original Canvas artwork once per identity/density, not per map frame.
     * Invocation: marker interception while building. Contract: private immutable ARGB_8888 copy
     * published only after drawing finishes; never recycle bitmap still reachable by GL.
     * Visual: normalized anchor plus zero pixel offset reproduces each original screen offset.
     * Verification: ownership review/javac; Canvas-vs-texture filtering requires device comparison. */
    private void recordMarker(String key, double lat, double lng, float width, float height,
                              float ax, float ay, double course, java.util.function.Consumer<Canvas> painter) {
        recordMarker(key, lat, lng, width, height, ax, ay, course, painter, null, null);
    }
    /** occKey/occPainter: optional "behind a building" artwork (same size/anchor), drawn by NavGlLayer's depth test. */
    private void recordMarker(String key, double lat, double lng, float width, float height, float ax, float ay,
                              double course, java.util.function.Consumer<Canvas> painter,
                              String occKey, java.util.function.Consumer<Canvas> occPainter) {
        Bitmap image = artworkFor(key, width, height, ax, ay, painter);
        Bitmap occluded = occKey == null ? null : artworkFor(occKey, width, height, ax, ay, occPainter);
        // the car puck (car-disc / car-arrow) lies on the map like the iOS badge; every other marker stays upright
        building.add(new NavGlLayer.Marker(image, lat, lng, ax, ay, 0, 0, course,
                key.startsWith("car-") && FlyoverRules.INSTANCE.dbl("NAV_PUCK_ON_GROUND", 1d) > 0d, occluded));
    }
    private Bitmap artworkFor(String key, float width, float height, float ax, float ay,
                              java.util.function.Consumer<Canvas> painter) {
        usedArtwork.add(key);
        Bitmap image = artwork.get(key);
        if (image == null) {
            Bitmap raster = Bitmap.createBitmap(Math.max(1, (int) Math.ceil(width)), Math.max(1, (int) Math.ceil(height)), Bitmap.Config.ARGB_8888);
            rasterX = raster.getWidth() * ax; rasterY = raster.getHeight() * ay;
            rasterizing = true;
            try { painter.accept(new Canvas(raster)); }
            finally { rasterizing = false; }
            image = raster.copy(Bitmap.Config.ARGB_8888, false);
            if (image == null) throw new IllegalStateException("Navigation artwork allocation failed");
            artwork.put(key, image);
        }
        return image;
    }

    @Override protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        if (session != null) session.addListener(endedListener);
        publishNavigation();
        removeCallbacks(checkRules); post(checkRules);
    }

    @Override protected void onDetachedFromWindow() {
        removeCallbacks(checkRules);
        if (session != null) session.removeListener(endedListener);
        if (glide != null) glide.cancel();
        map.setNavDrawList(NavGlLayer.DrawList.EMPTY);
        super.onDetachedFromWindow();
    }
}
