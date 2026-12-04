package com.iosmaps.renderer.demo;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Paint;
import android.graphics.RectF;
import android.opengl.GLES30;
import android.opengl.GLUtils;
import android.util.TypedValue;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Purpose: draw real street and place names inside the map frame, avoiding UI-overlay drift.
 * Invocation: NativeGpuRenderer's last GL pass, using its exact Scene, viewport and drawn/held tiles.
 * Contract: GL thread owns layout/atlas state; one bounded worker owns private road/place Paint copies.
 * Tile-local XY-up anchors retain the existing camera projection and collision policy. Text images
 * are reused across gestures; CPU raster completion wakes the existing on-demand renderer.
 * Native begin() resets GL state next frame. Abandon only after context loss or render-thread join.
 * Visual: place names stay screen-horizontal; street names are laid letter-by-letter along their road
 * (RoadLabelPath, iOS findLineLayoutDirection/placeGlyphsOnRoadPath rules) and hide on sharp bends;
 * recovered text/halo colors, width and weight use platform font substitutes.
 * Appearance changes keep the existing engine, placement, occlusion, atlas and raster budgets.
 * Verification: Java parsing and source/projection checks; Android GL/presentation remains UNVERIFIED.
 */
final class MapRoadLabels {
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint halo = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint placeFill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint placeHalo = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final IosLabelAppearance.Profile legacyRoad, legacyPlace;
    private final LabelCollisionGrid occupied = new LabelCollisionGrid();
    private final float[] anchor = new float[2], tangent = new float[2];
    private final LinkedHashMap<String, Glyph> glyphs = new LinkedHashMap<>(32, 0.75f, true);
    private final HashSet<String> wanted = new HashSet<>();
    private final RoadLabelFade fades = new RoadLabelFade();
    private final RoadLabelFade placeFades = new RoadLabelFade();
    private final RoadLabelOcclusion occlusion = new RoadLabelOcclusion();
    // iOS curved-name layout scratch (RoadLabelPath): projected road vertices, per-letter cut cache.
    private final RoadLabelPath layout = new RoadLabelPath();
    private float[] pathX = new float[64], pathY = new float[64], widths = new float[32];
    private final float[] vertex = new float[2];
    private final LinkedHashMap<String, float[]> letterCuts = new LinkedHashMap<String, float[]>(64, 0.75f, true) {
        @Override protected boolean removeEldestEntry(Map.Entry<String, float[]> eldest) { return size() > 4096; }
    };
    private int diagPlaced, diagBent, diagOffPath, diagCulled, diagNumbersMax, diagNumbersShownMax;
    // Building numbers (type 190) on screen this frame; filled while building the wanted set.
    private final ArrayList<PlaceCandidate> visibleNumbers = new ArrayList<>();
    private final float[] numberAnchor = new float[2];
    private long diagWindow;
    private FloatBuffer quad = ByteBuffer.allocateDirect(1024 * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
    private final float[] vertices = new float[16];
    private final ArrayList<Page> pages = new ArrayList<>();
    private final ArrayList<int[]> runs = new ArrayList<>();
    private final LabelRasterQueue rasters;
    private final int[] names = new int[1];
    private static final long CACHE_BYTES = 16L << 20;
    private static final long RASTER_BUDGET_NS = 2_000_000L;
    private static final float RASTER_TEXT_SP = 13f;
    // Native PID9 fallback: kDefaultLabelHeightMedium, VectorKit24B156 at0x1b7734008 =10.0f.
    // This supplies the fallback only; per-style font/context scaling remains a separate contract.
    private static final float NATIVE_DEFAULT_TEXT_SP = 10f;
    private long cacheBytes, rasterStarted;
    private float textScale = NATIVE_DEFAULT_TEXT_SP / RASTER_TEXT_SP;
    private float placeScale = 10f / RASTER_TEXT_SP;
    private int program, vao, vbo, maxTexture, width, height, rasterCount;

    MapRoadLabels(Context context) {
        float density = context.getResources().getDisplayMetrics().density;
        fill.setColor(0xff505963);
        fill.setTextSize(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_SP, RASTER_TEXT_SP,
                context.getResources().getDisplayMetrics()));
        fill.setTextAlign(Paint.Align.CENTER);
        halo.set(fill);
        halo.setColor(0xfff9f5ed);
        halo.setStyle(Paint.Style.STROKE);
        halo.setStrokeWidth(3f * density);
        halo.setStrokeJoin(Paint.Join.ROUND);
        placeFill.set(fill);
        placeFill.setColor(0xff758191); // OpenMapTiles Positron place text.
        placeHalo.set(halo);
        placeHalo.setColor(0xfff2f3f0);
        placeHalo.setStrokeWidth(density);
        // Purpose: retain the previous typography before source profiles mutate measurement Paint.
        // Invocation: one renderer construction. Contract: immutable profiles, reserved legacy cache IDs,
        // exact initial colors/typeface/width and nominal height10; no worker shares mutable Paint.
        // Visual: appearance OFF restores previous road/place lettering and halos.
        // Verification: syntax and source-flow checks; Android build and real taps remain pending.
        legacyRoad = new IosLabelAppearance.Profile(-2, fill.getColor(), halo.getColor(),
                10f, fill.getTypeface(), fill.getTextScaleX());
        legacyPlace = new IosLabelAppearance.Profile(-3, placeFill.getColor(), placeHalo.getColor(),
                10f, placeFill.getTypeface(), placeFill.getTextScaleX());
        rasters = new LabelRasterQueue(fill, halo, placeFill, placeHalo);
    }

    // Purpose/invocation: share on-demand GL wakeups with completed CPU word preparation.
    // Contract: road/place styles remain separate; callback only requests a frame. Source-reviewed.
    void setRenderAgain(Runnable callback) { renderAgain = callback; rasters.setWake(callback); }

    // Purpose: submit names in the same surface buffer as their roads.
    // Invocation: final pass in NativeGpuRenderer.onDrawFrame; true requests pending upload/query/fade frames.
    // Contract: native style lower <= rounded zoom < upper is tested before projection/collision/upload;
    // the renderer supplies its same-frame map zoom. Only actual drawn tiles participate, including clipped fallback coverage. Texture cache
    // evicts off-scene names first; like the map cache, current coverage stays pinned above the soft budget.
    // Fade clocks begin only after glyph admission and use name/world-anchor identity, never camera/texture IDs.
    // TESTAPP_LABEL_FADE_MS uses the existing live rules reader (300 ms default, zero disables); active clocks
    // keep their starting duration. Exact anchors survive same-placement tile rebuilds; different anchors are new placements.
    // Rejected placements retain only their name/world anchor/tangent until fade-out completes.
    // Depth-tested native antenna probes gate admission before fade clocks; camera matrix/depth revision
    // come from the same rendered frame. Word quads preserve native whole-label visibility semantics.
    // Visual: names and halos ease in/out together; ordinary redraws preserve opacity.
    // Verification: parser/order/projection checks; GL output and phone gestures await authorized build.
    boolean draw(NativeGpuRenderer.Scene snapshot, List<NativeGpuRenderer.Tile> tiles, int width, int height, float zoom,
                 float[] camera, long depthVersion) {
        if (width <= 0 || height <= 0) return false;
        this.width = width; this.height = height;
        IosRoadStyles sheet = IosRoadStyles.loaded();
        if (sheet == null) return false;
        IosLabelAppearance appearance = sheet.labelAppearance;
        final boolean iosAppearance = snapshot.appleColors;
        wanted.clear();
        double distance = height * 0.5 / Math.tan(Math.toRadians(NativeGpuRenderer.BUILDING_FOV_DEG) / 2);
        double cb = Math.cos(snapshot.bearing), sb = Math.sin(snapshot.bearing);
        double cp = Math.cos(snapshot.pitch), sp = Math.sin(snapshot.pitch);
        for (NativeGpuRenderer.Tile tile : tiles)
            for (NativeMapGeometry.RoadLabel label : tile.geometry.labels) wanted.add(roadKey(roadLook(appearance, label, zoom, iosAppearance), label));
        // Building numbers (type 190, up to ~6.5k OSM numbers per z14 tile) only count at/after their z16 minimum
        // in Map mode with the iOS appearance ON, and only the ones on screen (plus a margin) go further: one
        // projection each here, instead of a key string, wanted-set entry and candidate object for every number
        // in every drawn tile every frame. visibleNumbers feeds the admission loop below. Other classes unchanged.
        visibleNumbers.clear();
        boolean numbersOn = iosAppearance && snapshot.mode == NativeMapView.MODE_MAP;
        // User 2026-12-04 (screenshot at ~z18.2, E 61st-62nd St): numbers only from this zoom, later than iOS's z16.
        // Live key TESTAPP_NUMBER_MIN_ZOOM (default 18); a number's own minZoom still applies if higher.
        float numberMinZoom = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_NUMBER_MIN_ZOOM", 18d);
        int numbersSeen = 0;
        for (NativeGpuRenderer.Tile tile : tiles)
            for (NativeMapGeometry.PlaceLabel place : tile.geometry.places) {
                if (place.type == 190) {
                    if (!numbersOn || Math.max(place.minZoom, numberMinZoom) > zoom) continue;
                    numbersSeen++;
                    float down = 1f - place.y;
                    if (place.x < tile.left || place.x > tile.right || down < tile.top || down > tile.bottom
                            || !project(snapshot, tile, place.x, place.y, distance, cb, sb, cp, sp, numberAnchor)
                            || numberAnchor[0] < -NUMBER_MARGIN_PX || numberAnchor[0] > width + NUMBER_MARGIN_PX
                            || numberAnchor[1] < -NUMBER_MARGIN_PX || numberAnchor[1] > height + NUMBER_MARGIN_PX) continue;
                    visibleNumbers.add(new PlaceCandidate(tile, place));
                }
                wanted.add(placeKey(placeLook(appearance, place, zoom, iosAppearance), place, iosAppearance));
            }
        diagNumbersMax = Math.max(diagNumbersMax, numbersSeen);
        diagNumbersShownMax = Math.max(diagNumbersShownMax, visibleNumbers.size());
        rasters.retain(wanted);
        if (wanted.isEmpty() && fades.isEmpty() && placeFades.isEmpty() && occlusion.isEmpty()) { trim(); return false; }
        initialize();
        occlusion.beginFrame(snapshot, camera, depthVersion, width, height);
        GLES30.glDisable(GLES30.GL_DEPTH_TEST); GLES30.glDisable(GLES30.GL_STENCIL_TEST);
        GLES30.glDisable(GLES30.GL_SCISSOR_TEST); GLES30.glDisable(GLES30.GL_CULL_FACE);
        GLES30.glEnable(GLES30.GL_BLEND);
        GLES30.glBlendFunc(GLES30.GL_ONE, GLES30.GL_ONE_MINUS_SRC_ALPHA); // Canvas bitmaps are premultiplied
        GLES30.glUseProgram(program); GLES30.glBindVertexArray(vao);
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo); GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
        rasterStarted = System.nanoTime(); rasterCount = 0;
        quad.clear(); runs.clear();
        double fadeMillis = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_FADE_MS", 300d);
        // Purpose: reduce road-name coverage without admitting additional labels into the freed space.
        // Invocation: every map frame through the existing live rules reader, including outgoing fades.
        // Contract: retain 13sp cached rasters; TESTAPP_LABEL_TEXT_SP controls displayed size (native10 fallback).
        // Collision footprints never shrink below their original size. No new zoom eligibility rule.
        // Visual: smaller text and halo stay attached to the same road anchor throughout both fades.
        // Verification: Java parsing and call-site/diff review; phone presentation remains unverified.
        double textSp = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_TEXT_SP", NATIVE_DEFAULT_TEXT_SP);
        textScale = Double.isFinite(textSp) && textSp > 0d && textSp <= Float.MAX_VALUE
                ? (float) textSp / RASTER_TEXT_SP : NATIVE_DEFAULT_TEXT_SP / RASTER_TEXT_SP;
        double placeSp = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_PLACE_TEXT_SP", 10d);
        placeScale = Double.isFinite(placeSp) && placeSp > 0d && placeSp <= Float.MAX_VALUE
                ? (float) placeSp / RASTER_TEXT_SP : 10f / RASTER_TEXT_SP;
        double deadband = Math.max(0d, com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_DIRECTION_EPS", 0.01d));
        // iOS placeGlyphsOnRoadPath bend limits: min neighbouring-letter tangent dot, <=3 letters / >=4 letters.
        // Live hooks; a value <= 0 disables that limit. Defaults are the VectorKit constants 0.8 / 0.6.
        float bendShort = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_BEND_SHORT", 0.8d);
        float bendLong = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_BEND_LONG", 0.6d);
        fades.beginFrame(rasterStarted, (long) (Math.max(0d, fadeMillis) * 1_000_000d));
        placeFades.beginFrame(rasterStarted, (long) (Math.max(0d, fadeMillis) * 1_000_000d));
        boolean deferred = false;
        occupied.reset(fill.getTextSize() * Math.max(1f, Math.max(textScale, placeScale)), width, height);
        float labelZoom = Math.max(0f, Math.round(zoom * 100f) * 0.01f);
        // Purpose: source-anchored settlement names use Positron's point-class zoom hierarchy.
        // Invocation: before road candidates so a city/state can reserve its screen footprint.
        // Contract: Apple text/XY stay authoritative; OpenMapTiles rules control class, size,
        // capitalization and collision. Source appearance selects font/color/size; only country/state names
        // are uppercased. Appearance-qualified fade keys avoid road/place and same-name style collisions.
        // Visual: names stay horizontal while the map pans, rotates and tilts; both fades track world anchors.
        // Verification: source tile classification/host decode and Java parse; phone pixels pending.
        ArrayList<PlaceCandidate> placeCandidates = new ArrayList<>();
        for (NativeGpuRenderer.Tile tile : tiles)
            for (NativeMapGeometry.PlaceLabel place : tile.geometry.places)
                if (place.type != 190 && place.minZoom <= labelZoom && labelZoom < place.maxZoom())
                    placeCandidates.add(new PlaceCandidate(tile, place));
        for (PlaceCandidate number : visibleNumbers)   // already gated: Map mode, iOS appearance ON, on screen
            if (number.label.minZoom <= labelZoom && labelZoom < number.label.maxZoom()) placeCandidates.add(number);
        placeCandidates.sort((a, b) -> {
            int ap = a.label.type == 2 ? 0 : a.label.type == 187 ? 1 : 2;
            int bp = b.label.type == 2 ? 0 : b.label.type == 187 ? 1 : 2;
            int order = Integer.compare(ap, bp);
            return order != 0 ? order : Integer.compare(a.label.rank, b.label.rank);
        });
        for (PlaceCandidate candidate : placeCandidates) {
            NativeGpuRenderer.Tile tile = candidate.tile;
            NativeMapGeometry.PlaceLabel place = candidate.label;
            float down = 1f - place.y;
            if (place.x < tile.left || place.x > tile.right || down < tile.top || down > tile.bottom
                    || !project(snapshot, tile, place.x, place.y, distance, cb, sb, cp, sp, anchor)) continue;
            IosLabelAppearance.Profile look = placeLook(appearance, place, zoom, iosAppearance);
            if (look.height <= 0f) continue;
            String text = placeText(place, iosAppearance), key = placeKey(look, place, iosAppearance);
            // Measured once per appearance (phone log 2026-12-04: up to 3093 numbers on screen re-measured every frame).
            if (place.measuredLook != look) {
                IosLabelAppearance.apply(placeFill, null, look);
                place.measuredWidth = placeFill.measureText(text); place.measuredSize = placeFill.getTextSize();
                place.measuredLook = look;
            }
            float labelScale = placeScale * look.height / 10f;
            float boxWidth = place.measuredWidth * Math.max(1f, labelScale);
            float boxHeight = place.measuredSize * Math.max(1f, labelScale);
            RectF box = new RectF(anchor[0] - boxWidth / 2 - 3, anchor[1] - boxHeight / 2 - 3,
                    anchor[0] + boxWidth / 2 + 3, anchor[1] + boxHeight / 2 + 3);
            if (box.right < 0 || box.left > width || box.bottom < 0 || box.top > height) continue;
            if (occupied.intersects(box.left, box.top, box.right, box.bottom)) continue;
            Glyph glyph = glyph(key, text, true, look);
            // Pending word: keep its space (iOS collides on layout, not on texture readiness). Without this, every
            // overlapping number also asked for an image; 32 outstanding slots then recycled finished images before
            // they were drawn (phone log 2026-12-04: ~5000 rasters/s, 2-16 used) and numbers barely appeared.
            if (glyph == null) { occupied.insert(box.left, box.top, box.right, box.bottom); continue; }
            double wx = tile.x + place.x * tile.span, wy = tile.y + tile.span - place.y * tile.span;
            double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * (tile.y + tile.span / 2) / 4096.0)));
            double ppm = snapshot.unit * 4096.0 / (40075016.686 * Math.cos(lat));
            if (!occlusion.visible(key, wx, wy, ppm)) continue;
            occupied.insert(box.left, box.top, box.right, box.bottom);
            float opacity = placeFades.opacity(key, wx, wy, 0, 0);
            if (opacity < 1f) deferred = true;
            drawGlyph(glyph, 0f, opacity, labelScale);
        }
        for (NativeGpuRenderer.Tile tile : tiles) {
            for (NativeMapGeometry.RoadLabel label : tile.geometry.labels) {
                if (!(label.minZoom <= labelZoom && labelZoom < label.maxZoom)) continue;
                float down = 1f - label.y; // coverage clips are Y-down; decoded road coordinates are Y-up
                if (label.x < tile.left || label.x > tile.right || down < tile.top || down > tile.bottom)
                    continue;
                // iOS curved layout: letters walk this label's own road on screen (RoadLabelPath). A name that
                // runs off its road or crosses a bend sharper than the VectorKit limits is not shown.
                IosLabelAppearance.Profile look = roadLook(appearance, label, zoom, iosAppearance);
                if (look.height <= 0f) continue;
                IosLabelAppearance.apply(fill, null, look);
                String key = roadKey(look, label);
                float labelScale = textScale * look.height / 10f;
                float[] cut = cuts(key, label.text);
                // Exact early skip (phone log 2026-12-03: 15-27k failed road placements/s, label pass ~10 ms/frame):
                // every letter centre lies on the road within half the word's length of the anchor, and every letter
                // box adds at most its half width + half height, so a word whose anchor is farther off screen than
                // its full length + text height can never produce an on-screen box. Same result as the box test
                // below, without projecting the whole road polyline.
                float reach = (cut[cut.length - 1] + fill.getTextSize()) * Math.max(1f, labelScale) + 4f;
                if (!projectWorld(snapshot, tile.x + label.x * tile.span, tile.y + tile.span - label.y * tile.span,
                        distance, cb, sb, cp, sp, anchor)
                        || anchor[0] < -reach || anchor[0] > width + reach || anchor[1] < -reach || anchor[1] > height + reach) {
                    diagCulled++;
                    continue;
                }
                int placed = place(snapshot, tile.x, tile.y, tile.span, label, cut, labelScale, false,
                        bendShort, bendLong, distance, cb, sb, cp, sp);
                if (placed != RoadLabelPath.OK) {
                    if (placed == RoadLabelPath.BENT) diagBent++; else diagOffPath++;
                    continue;
                }
                // Collision footprint: union of every letter box (never smaller than the 13sp raster).
                float spacingScale = Math.max(1f, labelScale);
                float halfHeight = fill.getTextSize() * spacingScale / 2;
                float left = Float.MAX_VALUE, top = Float.MAX_VALUE, right = -Float.MAX_VALUE, bottom = -Float.MAX_VALUE;
                for (int i = 0; i < layout.glyphs; i++) {
                    float halfWidth = (cut[i + 1] - cut[i]) * spacingScale / 2;
                    float ex = Math.abs(layout.tx[i]) * halfWidth + Math.abs(layout.ty[i]) * halfHeight;
                    float ey = Math.abs(layout.ty[i]) * halfWidth + Math.abs(layout.tx[i]) * halfHeight;
                    left = Math.min(left, layout.gx[i] - ex); right = Math.max(right, layout.gx[i] + ex);
                    top = Math.min(top, layout.gy[i] - ey); bottom = Math.max(bottom, layout.gy[i] + ey);
                }
                RectF box = new RectF(left - 3, top - 3, right + 3, bottom + 3);
                if (box.right < 0 || box.left > width || box.bottom < 0 || box.top > height) continue;
                if (occupied.intersects(box.left, box.top, box.right, box.bottom)) continue;
                Glyph glyph = glyph(key, label.text, false, look);
                // Pending word keeps its space, as for places above (startup log: 329 road rasters, 291 recycled).
                if (glyph == null) { occupied.insert(box.left, box.top, box.right, box.bottom); continue; }
                double wx = tile.x + label.x * tile.span, wy = tile.y + tile.span - label.y * tile.span;
                double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * (tile.y + tile.span / 2) / 4096.0)));
                double ppm = snapshot.unit * 4096.0 / (40075016.686 * Math.cos(lat));
                // Native antenna admission tests shared mesh depth, with color/depth writes disabled.
                // Unknown first results wait; occluded placements use the existing fade-out path.
                boolean visible = occlusion.visible(key, wx, wy, ppm);
                if (!visible) continue;
                occupied.insert(box.left, box.top, box.right, box.bottom);
                float opacity = fades.opacity(key, tile.x + label.x * tile.span,
                        tile.y + tile.span - label.y * tile.span, label.dx * tile.span, -label.dy * tile.span);
                if (opacity < 1f) deferred = true;
                fades.shape(key, wx, wy, label, tile.x, tile.y, tile.span);
                // Reading direction: iOS findLineLayoutDirection vector, kept through the +/-0.01 deadband.
                float forward = (float) Math.toDegrees(Math.atan2(layout.dirY, layout.dirX));
                if (fades.angle(key, wx, wy, forward, layout.dirX, deadband) != forward)
                    place(snapshot, tile.x, tile.y, tile.span, label, cut, labelScale, true, 0f, 0f,
                            distance, cb, sb, cp, sp);
                drawLetters(glyph, cut, opacity, labelScale);
                diagPlaced++;
            }
        }
        for (RoadLabelFade.Placement place : placeFades.endFrame()) {
            wanted.add(place.text);
            deferred = true;
            Glyph glyph = glyphs.get(place.text);
            if (glyph == null) throw new IllegalStateException("Missing fading place texture");
            if (projectWorld(snapshot, place.x, place.y, distance, cb, sb, cp, sp, anchor))
                drawGlyph(glyph, 0f, place.opacity, placeScale * glyph.sourceHeight / 10f);
        }
        for (RoadLabelFade.Placement label : fades.endFrame()) {
            wanted.add(label.text); // pin the existing word texture until the exit completes
            deferred = true;
            Glyph glyph = glyphs.get(label.text);
            if (glyph == null) throw new IllegalStateException("Missing fading label texture");
            // Exiting names keep their curved letters while their road still fits on screen (no bend limit).
            float[] cut = label.shape == null ? null : letterCuts.get(label.text);
            float exitScale = textScale * glyph.sourceHeight / 10f;
            if (cut != null && place(snapshot, label.tileX, label.tileY, label.span, label.shape, cut, exitScale,
                    false, 0f, 0f, distance, cb, sb, cp, sp) == RoadLabelPath.OK) {
                float forward = (float) Math.toDegrees(Math.atan2(layout.dirY, layout.dirX));
                if (RoadLabelFade.angle(label, forward, layout.dirX, deadband) != forward)
                    place(snapshot, label.tileX, label.tileY, label.span, label.shape, cut, exitScale, true, 0f, 0f,
                            distance, cb, sb, cp, sp);
                drawLetters(glyph, cut, label.opacity, exitScale);
                continue;
            }
            if (!projectWorld(snapshot, label.x, label.y, distance, cb, sb, cp, sp, anchor)
                    || !projectWorld(snapshot, label.x + label.dx, label.y + label.dy,
                            distance, cb, sb, cp, sp, tangent)) continue;
            float vx = tangent[0] - anchor[0], vy = tangent[1] - anchor[1];
            if (vx * vx + vy * vy >= 1f) drawGlyph(glyph, RoadLabelFade.angle(label,
                    (float) Math.toDegrees(Math.atan2(vy, vx)),
                    (cb * label.dx + sb * label.dy) / Math.hypot(label.dx, label.dy), deadband), label.opacity);
        }
        deferred |= occlusion.endFrame();
        if (rasterStarted - diagWindow >= 1_000_000_000L) {
            if (diagWindow != 0) DiagLog.log("roadLabelDiag v=1 placedFrames=" + diagPlaced + " bent=" + diagBent
                    + " offPath=" + diagOffPath + " bendShort=" + bendShort + " bendLong=" + bendLong
                    + " culledOffscreen=" + diagCulled + " numbersMax=" + diagNumbersMax + " numbersOnScreenMax=" + diagNumbersShownMax
                    + " footprintTiles=" + BuildingFootprints.diagTiles
                    + " footprintMsMax=" + String.format(java.util.Locale.ROOT, "%.1f", BuildingFootprints.diagNanosMax / 1e6)
                    + " footprintKB=" + BuildingFootprints.diagBytes / 1024
                    + " footprintDiskHits=" + FootprintDiskCache.diagHits + " footprintDiskMisses=" + FootprintDiskCache.diagMisses
                    + " footprintDiskMsMax=" + String.format(java.util.Locale.ROOT, "%.1f", FootprintDiskCache.diagReadNanosMax / 1e6)
                    + " heapMB=" + (Runtime.getRuntime().totalMemory() - Runtime.getRuntime().freeMemory()) / (1 << 20));
            diagWindow = rasterStarted; diagPlaced = diagBent = diagOffPath = diagCulled = diagNumbersMax = diagNumbersShownMax = 0;
            BuildingFootprints.diagTiles = 0; BuildingFootprints.diagNanosMax = 0; BuildingFootprints.diagBytes = 0;
            FootprintDiskCache.diagHits = 0; FootprintDiskCache.diagMisses = 0; FootprintDiskCache.diagReadNanosMax = 0;
        }
        flush();
        trim();
        int error = GLES30.glGetError();
        if (error != GLES30.GL_NO_ERROR) throw new IllegalStateException("Road label GL error " + error);
        return deferred;
    }

    // Purpose: select road typography before admission, measurement, raster lookup and fade keys.
    // Invocation: both wanted and drawing passes of the same captured Scene.
    // Contract: ON uses existing source profiles; OFF uses the immutable constructor profile.
    // Verification: all road request/admission callsites share this selector; real UI pending.
    private IosLabelAppearance.Profile roadLook(IosLabelAppearance appearance,
            NativeMapGeometry.RoadLabel label, float zoom, boolean enabled) {
        return enabled ? appearance.road(label, zoom) : legacyRoad;
    }

    // Purpose: select place typography consistently for queued words and drawn names.
    // Invocation: both place passes. Contract: legacy cache namespace differs from every source font ID;
    // existing atlas, worker budgets and captured outgoing glyph appearance remain unchanged.
    // Verification: both place callsites checked; Android rendering remains untested.
    private IosLabelAppearance.Profile placeLook(IosLabelAppearance appearance,
            NativeMapGeometry.PlaceLabel place, float zoom, boolean enabled) {
        return enabled ? appearance.place(place, zoom) : legacyPlace;
    }

    // Purpose: restore the previous all-uppercase place display when new appearance is OFF.
    // Invocation: wanted-key construction and place admission use exactly the same text.
    // Contract: ON preserves existing source casing policy; original geographic text is never mutated.
    // Visual: city casing follows the chosen appearance. Verification: paired callsites checked, UI pending.
    // Purpose: the place raster/fade key without rebuilding the string each frame.
    // Contract: a Profile object is fixed per (style, zoom row) and source vs legacy profiles imply the
    // enabled flag, so (label, profile) fully determines placeText + key. GL thread only.
    private static String placeKey(IosLabelAppearance.Profile look, NativeMapGeometry.PlaceLabel place, boolean enabled) {
        if (place.cachedLook != look) { place.cachedKey = look.key(placeText(place, enabled), true); place.cachedLook = look; }
        return place.cachedKey;
    }

    // Purpose: road raster key without per-frame string building. A Profile object is fixed per (style, zoom row),
    // so (label, profile) determines the key. GL thread only.
    private static String roadKey(IosLabelAppearance.Profile look, NativeMapGeometry.RoadLabel label) {
        if (label.cachedLook != look) { label.cachedKey = look.key(label.text, false); label.cachedLook = look; }
        return label.cachedKey;
    }

    private static String placeText(NativeMapGeometry.PlaceLabel place, boolean enabled) {
        return enabled ? IosLabelAppearance.placeText(place)
                : place.text.toUpperCase(java.util.Locale.ROOT);
    }

    // Purpose: reuse complete shaped words, including fallback-font glyphs, without rasterizing on each pan.
    // Invocation: road/place candidates poll one bounded CPU queue using their existing style-qualified keys.
    // Contract: cache/fade key contains source appearance and text; canonical complete-word shaping and
    // source-height quad scaling preserve the same incoming/outgoing appearance. At least one ready upload per frame within budget. Hardware
    // texture limits fail through the existing map status/error uploader rather than silently dropping text.
    // Verification: API signatures and cache/source checks; actual texture uploads pending Android build.
    private Glyph glyph(String key, String text, boolean place, IosLabelAppearance.Profile look) {
        Glyph cached = glyphs.get(key);
        if (cached != null) return cached;
        if (rasterCount > 0 && System.nanoTime() - rasterStarted >= RASTER_BUDGET_NS) {
            Runnable callback = renderAgain;
            if (callback != null) callback.run();
            return null;
        }
        LabelRasterQueue.Raster raster = rasters.poll(key, text, place, maxTexture, look);
        if (raster == null) return null;
        Bitmap bitmap = raster.bitmap;
        int w = bitmap.getWidth(), h = bitmap.getHeight();
        try {
            Page page = null; int[] slot = null;
            for (Page candidate : pages) {
                slot = candidate.layout.allocate(w, h);
                if (slot != null) { page = candidate; break; }
            }
            if (page == null) {
                page = newPage(Math.min(maxTexture, Math.max(1024, Math.max(w, h) + 2)));
                slot = page.layout.allocate(w, h);
                if (slot == null) throw new IllegalStateException("Atlas region does not fit");
            }
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, page.texture);
            GLUtils.texSubImage2D(GLES30.GL_TEXTURE_2D, 0, slot[0], slot[1], bitmap);
            Glyph value = new Glyph(page, slot[0], slot[1], w, h, raster.left, raster.top, look.height);
            glyphs.put(key, value); rasterCount++;
            return value;
        } finally { bitmap.recycle(); }
    }

    private volatile Runnable renderAgain;

    // Purpose: allocate one stable RGBA atlas page; GL-thread invocation on a packed-page miss.
    // Contract: immutable storage, linear sampling and initialized transparent gutters; physical page
    // bytes count against the existing soft cache budget. No codepoint shaping or word UV relocation.
    // Visual: same premultiplied Canvas words with isolated transparent borders. GL pixels untested.
    private Page newPage(int side) {
        GLES30.glGenTextures(1, names, 0);
        Page page = new Page(names[0], side);
        try {
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, page.texture);
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MIN_FILTER, GLES30.GL_LINEAR);
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MAG_FILTER, GLES30.GL_LINEAR);
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_S, GLES30.GL_CLAMP_TO_EDGE);
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_T, GLES30.GL_CLAMP_TO_EDGE);
            GLES30.glTexStorage2D(GLES30.GL_TEXTURE_2D, 1, GLES30.GL_RGBA8, side, side);
            // Clear by rows: avoid allocating a second full atlas-sized CPU bitmap.
            int rows = Math.min(32, side);
            ByteBuffer zero = ByteBuffer.allocateDirect(side * rows * 4);
            for (int row = 0; row < side; row += rows) {
                zero.rewind(); GLES30.glTexSubImage2D(GLES30.GL_TEXTURE_2D, 0, 0, row, side, Math.min(rows, side - row),
                        GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, zero);
            }
            pages.add(page); cacheBytes += (long) side * side * 4;
            return page;
        } catch (RuntimeException error) {
            names[0] = page.texture; GLES30.glDeleteTextures(1, names, 0); throw error;
        }
    }

    // Purpose: draw the cached word at the already-projected road anchor in this frame's viewport.
    // Contract: screen Y-down positions become NDC here; bitmap first row is texture v=0. One reusable
    // retained batch buffer, owned VAO, no native tile mutation; road/place submission order is preserved.
    // Opacity multiplies the entire premultiplied RGBA sample, preserving halo/text colors while fading.
    // Visual: frame-wide textScale reduces the complete word/halo about its road anchor; the same
    // transform applies to incoming and outgoing words without restarting opacity. Phone pixels unverified.
    private void drawGlyph(Glyph glyph, float angle, float opacity) {
        drawGlyph(glyph, angle, opacity, textScale * glyph.sourceHeight / 10f);
    }
    private void drawGlyph(Glyph glyph, float angle, float opacity, float scale) {
        double radians = Math.toRadians(angle), c = Math.cos(radians), s = Math.sin(radians);
        for (int i = 0; i < 4; i++) {
            float u = i & 1, v = i >> 1;
            double x = (glyph.left + u * glyph.width) * scale;
            double y = (glyph.top + v * glyph.height) * scale;
            vertices[4 * i] = (float) (2 * (anchor[0] + c * x - s * y) / width - 1);
            vertices[4 * i + 1] = (float) (1 - 2 * (anchor[1] + s * x + c * y) / height);
            vertices[4 * i + 2] = (glyph.x + u * glyph.width) / glyph.page.layout.side;
            vertices[4 * i + 3] = (glyph.y + v * glyph.height) / glyph.page.layout.side;
        }
        emit(glyph, opacity);
    }

    // Purpose: draw a road name as one slice of its word texture per letter, each centred on its own
    // point of the road and turned to that point's tangent (the iOS curved-text look).
    // Invocation: after RoadLabelPath.layout returned OK for this frame. Contract: same atlas entry,
    // same scale/vertical offset and premultiplied opacity as the straight word; slices tile the bitmap
    // exactly (first/last slice keep the halo padding), so no pixels are lost or doubled on straight roads.
    private void drawLetters(Glyph glyph, float[] cut, float opacity, float scale) {
        int count = layout.glyphs;
        float pad = -glyph.left - cut[count] / 2; // bitmap x where the text advance starts
        for (int g = 0; g < count; g++) {
            float u0 = g == 0 ? 0 : pad + cut[g], u1 = g == count - 1 ? glyph.width : pad + cut[g + 1];
            float centre = pad + (cut[g] + cut[g + 1]) / 2, c = layout.tx[g], s = layout.ty[g];
            for (int i = 0; i < 4; i++) {
                float bx = (i & 1) == 0 ? u0 : u1, v = i >> 1;
                float x = (bx - centre) * scale, y = (glyph.top + v * glyph.height) * scale;
                vertices[4 * i] = 2 * (layout.gx[g] + c * x - s * y) / width - 1;
                vertices[4 * i + 1] = 1 - 2 * (layout.gy[g] + s * x + c * y) / height;
                vertices[4 * i + 2] = (glyph.x + bx) / glyph.page.layout.side;
                vertices[4 * i + 3] = (glyph.y + v * glyph.height) / glyph.page.layout.side;
            }
            emit(glyph, opacity);
        }
    }

    // Purpose: per-letter advances of the exact word raster, merged so zero-width code units (surrogate
    // halves, combining marks) stay with their base letter. Invocation: GL thread after Appearance.apply on
    // `fill` (same face/scaleX/size as the raster worker). Contract: cuts[0]=0, cuts[n]=measureText(text).
    private float[] cuts(String key, String text) {
        float[] cut = letterCuts.get(key);
        if (cut != null) return cut;
        int n = text.length();
        if (widths.length < n) widths = new float[Math.max(n, widths.length * 2)];
        fill.getTextWidths(text, widths);
        int count = 1;
        for (int i = 1; i < n; i++) if (widths[i] > 0) count++;
        cut = new float[count + 1];
        float sum = 0;
        for (int i = 0, g = 0; i < n; i++) {
            if (i > 0 && widths[i] > 0) cut[++g] = sum;
            sum += widths[i];
        }
        cut[count] = sum;
        float advance = fill.measureText(text);
        if (sum > 0 && advance > 0) for (int i = 1; i <= count; i++) cut[i] *= advance / sum;
        letterCuts.put(key, cut);
        return cut;
    }

    // Purpose: project one label's road polyline and anchor, then run the iOS layout on it.
    // Contract: vertices behind the camera (pitched view) cut the road; only the contiguous projected run
    // around the anchor segment is walked, so the name can still fit there. Leaves `anchor` projected.
    private int place(NativeGpuRenderer.Scene snapshot, double tileX, double tileY, double span,
                      NativeMapGeometry.RoadLabel label, float[] cut, float scale, boolean reverse,
                      float bendShort, float bendLong, double distance, double cb, double sb, double cp, double sp) {
        int n = label.path.length / 2;
        if (pathX.length < n) { pathX = new float[Math.max(n, pathX.length * 2)]; pathY = new float[pathX.length]; }
        for (int i = 0; i < n; i++) {
            boolean seen = projectWorld(snapshot, tileX + label.path[2 * i] * span,
                    tileY + span - label.path[2 * i + 1] * span, distance, cb, sb, cp, sp, vertex);
            pathX[i] = seen ? vertex[0] : Float.NaN; pathY[i] = vertex[1];
        }
        int seg = label.seg;
        if (Float.isNaN(pathX[seg]) || Float.isNaN(pathX[seg + 1])) return RoadLabelPath.OFF_PATH;
        int lo = seg, hi = seg + 1;
        while (lo > 0 && !Float.isNaN(pathX[lo - 1])) lo--;
        while (hi < n - 1 && !Float.isNaN(pathX[hi + 1])) hi++;
        if (lo > 0) {
            System.arraycopy(pathX, lo, pathX, 0, hi - lo + 1); System.arraycopy(pathY, lo, pathY, 0, hi - lo + 1);
        }
        if (!projectWorld(snapshot, tileX + label.x * span, tileY + span - label.y * span, distance, cb, sb, cp, sp, anchor))
            return RoadLabelPath.OFF_PATH;
        float along = layout.arcAt(pathX, pathY, seg - lo, anchor[0], anchor[1]);
        return layout.layout(pathX, pathY, hi - lo + 1, along, cut, cut.length - 1, scale, reverse, bendShort, bendLong);
    }

    // Shared quad submission for whole words and letter slices: append 6 vertices, extend the page run.
    private void emit(Glyph glyph, float opacity) {
        if (quad.remaining() < 30) {
            FloatBuffer bigger = ByteBuffer.allocateDirect(quad.capacity() * 8).order(ByteOrder.nativeOrder()).asFloatBuffer();
            quad.flip(); bigger.put(quad); quad = bigger;
        }
        int first = quad.position() / 5;
        for (int corner : TRIANGLES) {
            quad.put(vertices, corner * 4, 4); quad.put(opacity);
        }
        int[] last = runs.isEmpty() ? null : runs.get(runs.size() - 1);
        if (last != null && last[0] == glyph.page.texture) last[2] += 6;
        else runs.add(new int[]{glyph.page.texture, first, 6});
    }

    private static final int[] TRIANGLES = {0, 1, 2, 2, 1, 3};

    // Purpose: submit all admitted quads after depth queries; one upload, consecutive-page draws.
    // Invocation: end of the label pass. Contract: preserve candidate/fade submission order and per-word
    // alpha; never group nonconsecutive pages across overlapping translucent labels. No GL query pending
    // can overwrite this VAO after binding. Visual: unchanged triangles/UVs/opacity; phone pixels untested.
    private void flush() {
        if (quad.position() == 0) return;
        int bytes = quad.position() * 4; quad.flip();
        GLES30.glUseProgram(program); GLES30.glBindVertexArray(vao);
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo);
        GLES30.glBufferData(GLES30.GL_ARRAY_BUFFER, bytes, quad, GLES30.GL_DYNAMIC_DRAW);
        GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
        for (int[] run : runs) {
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, run[0]);
            GLES30.glDrawArrays(GLES30.GL_TRIANGLES, run[1], run[2]);
        }
    }

    private void trim() {
        Iterator<Page> entries = pages.iterator();
        while (cacheBytes > CACHE_BYTES && entries.hasNext()) {
            Page page = entries.next(); boolean pinned = false;
            for (Map.Entry<String, Glyph> entry : glyphs.entrySet())
                if (entry.getValue().page == page && wanted.contains(entry.getKey())) { pinned = true; break; }
            if (pinned) continue;
            glyphs.entrySet().removeIf(entry -> entry.getValue().page == page);
            names[0] = page.texture; GLES30.glDeleteTextures(1, names, 0);
            cacheBytes -= (long) page.layout.side * page.layout.side * 4; entries.remove();
        }
    }

    // Purpose: create the current context's text shader and reusable quad resources once.
    // Invocation: first nonempty label pass after context creation; compile/link errors reach map status.
    // Contract: native frame begin owns subsequent state reset. No cross-context IDs survive abandon().
    // Verification: GLES signatures/source review; runtime shader validation awaits authorized APK build.
    private void initialize() {
        if (program != 0) return;
        int vertex = shader(GLES30.GL_VERTEX_SHADER, "#version 300 es\nlayout(location=0) in vec4 aQuad; layout(location=1) in float aOpacity; out highp vec2 uv; out mediump float opacity; void main(){gl_Position=vec4(aQuad.xy,0.0,1.0);uv=aQuad.zw;opacity=aOpacity;}");
        int fragment = 0, candidate = 0;
        try {
            fragment = shader(GLES30.GL_FRAGMENT_SHADER, "#version 300 es\nprecision mediump float; in highp vec2 uv; in mediump float opacity; uniform sampler2D image; out vec4 color; void main(){color=texture(image,uv)*opacity;}");
            candidate = GLES30.glCreateProgram();
            GLES30.glAttachShader(candidate, vertex); GLES30.glAttachShader(candidate, fragment);
            GLES30.glLinkProgram(candidate); GLES30.glGetProgramiv(candidate, GLES30.GL_LINK_STATUS, names, 0);
            if (names[0] == 0) throw new IllegalStateException("Road label link: " + GLES30.glGetProgramInfoLog(candidate));
            GLES30.glUseProgram(candidate);
            int image = GLES30.glGetUniformLocation(candidate, "image");
            if (image < 0) throw new IllegalStateException("Missing road label texture uniform");
            GLES30.glUniform1i(image, 0);
            GLES30.glGenVertexArrays(1, names, 0); vao = names[0]; GLES30.glBindVertexArray(vao);
            GLES30.glGenBuffers(1, names, 0); vbo = names[0]; GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo);
            GLES30.glEnableVertexAttribArray(0); GLES30.glVertexAttribPointer(0, 4, GLES30.GL_FLOAT, false, 20, 0);
            GLES30.glEnableVertexAttribArray(1); GLES30.glVertexAttribPointer(1, 1, GLES30.GL_FLOAT, false, 20, 16);
            GLES30.glGetIntegerv(GLES30.GL_MAX_TEXTURE_SIZE, names, 0); maxTexture = names[0];
            program = candidate; candidate = 0;
        } finally {
            GLES30.glDeleteShader(vertex);
            if (fragment != 0) GLES30.glDeleteShader(fragment);
            if (candidate != 0) GLES30.glDeleteProgram(candidate);
        }
    }

    // Shared text/probe compile entry: GL-thread only, returns a validated shader or reports its driver log.
    static int shader(int type, String source) {
        int id = GLES30.glCreateShader(type);
        GLES30.glShaderSource(id, source); GLES30.glCompileShader(id);
        int[] status = new int[1]; GLES30.glGetShaderiv(id, GLES30.GL_COMPILE_STATUS, status, 0);
        if (status[0] == 0) {
            String error = GLES30.glGetShaderInfoLog(id); GLES30.glDeleteShader(id);
            throw new IllegalStateException("Road label shader: " + error);
        }
        return id;
    }

    // Purpose: forget names only after EGL destruction, or after the render thread has joined.
    // Contract: no GL calls; Android destroys the old context's resources. Constructor Paint survives.
    // Verification: both existing NativeGpuRenderer.abandon entry points reviewed.
    void abandon() { rasters.reset(); glyphs.clear(); pages.clear(); runs.clear(); wanted.clear(); occupied.reset(1, 1, 1); fades.clear(); placeFades.clear(); occlusion.abandon(); cacheBytes = 0; program = vao = vbo = 0; }

    private static final float NUMBER_MARGIN_PX = 96f;   // a number's label box reaches this far from its anchor
    private static final class PlaceCandidate {
        final NativeGpuRenderer.Tile tile;
        final NativeMapGeometry.PlaceLabel label;
        PlaceCandidate(NativeGpuRenderer.Tile tile, NativeMapGeometry.PlaceLabel label) {
            this.tile = tile; this.label = label;
        }
    }

    private static final class Page {
        final int texture;
        final LabelAtlasLayout layout;
        Page(int texture, int side) { this.texture = texture; layout = new LabelAtlasLayout(side); }
    }

    private static final class Glyph {
        final Page page;
        final int x, y, width, height;
        final float left, top, sourceHeight;
        Glyph(Page page, int x, int y, int width, int height, float left, float top, float sourceHeight) {
            this.page = page; this.x = x; this.y = y; this.width = width; this.height = height; this.left = left; this.top = top;
            this.sourceHeight = sourceHeight;
        }
    }

    private boolean project(NativeGpuRenderer.Scene scene, NativeGpuRenderer.Tile tile,
                            float x, float y, double distance, double cb, double sb, double cp, double sp,
                            float[] out) {
        return projectWorld(scene, tile.x + x * tile.span, tile.y + tile.span - y * tile.span,
                distance, cb, sb, cp, sp, out);
    }

    // Purpose: project incoming and retained outgoing anchors through the same current map camera.
    // Invocation: accepted tile label or fade-out placement; no old screen coordinates or tile ownership.
    // Contract: existing perspective/depth clipping and Y-down world coordinates; output is screen XY.
    // Visual: departing names keep moving with the map instead of freezing during the exit.
    // Verification: unchanged algebra/source review and host geometry checks; phone gestures unverified.
    private boolean projectWorld(NativeGpuRenderer.Scene scene, double x, double y,
                                 double distance, double cb, double sb, double cp, double sp, float[] out) {
        double flatX = (x - scene.x) * scene.unit;
        double flatY = -(y - scene.y) * scene.unit;
        double rx = cb * flatX - sb * flatY, ry = sb * flatX + cb * flatY;
        double depth = distance + ry * sp;
        if (depth <= 1e-3) return false;
        out[0] = (float) (width * 0.5 + rx * distance / depth);
        out[1] = (float) (height * 0.5 - ry * cp * distance / depth);
        return Float.isFinite(out[0]) && Float.isFinite(out[1]);
    }

}
