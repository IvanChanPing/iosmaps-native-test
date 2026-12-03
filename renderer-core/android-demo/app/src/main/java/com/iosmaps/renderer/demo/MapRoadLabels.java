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
import java.util.HashMap;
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
 * Visual: place names stay screen-horizontal; street names rotate along the road tangent;
 * recovered text/halo colors, width and weight use platform font substitutes.
 * Appearance changes keep the existing engine, placement, occlusion, atlas and raster budgets.
 * Verification: Java parsing and source/projection checks; Android GL/presentation remains UNVERIFIED.
 */
final class MapRoadLabels {
    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint halo = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint placeFill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint placeHalo = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final LabelCollisionGrid occupied = new LabelCollisionGrid();
    private final float[] anchor = new float[2], tangent = new float[2];
    private final LinkedHashMap<String, Glyph> glyphs = new LinkedHashMap<>(32, 0.75f, true);
    private final HashSet<String> wanted = new HashSet<>();
    private final RoadLabelFade fades = new RoadLabelFade();
    private final RoadLabelFade placeFades = new RoadLabelFade();
    private final RoadLabelOcclusion occlusion = new RoadLabelOcclusion();
    private FloatBuffer quad = ByteBuffer.allocateDirect(1024 * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
    private final float[] vertices = new float[16];
    private final ArrayList<Page> pages = new ArrayList<>();
    private final ArrayList<int[]> runs = new ArrayList<>();
    private final LabelRasterQueue rasters;
    private final PoiIconAtlas[] poiAtlases;
    private final Page[] poiPages = new Page[2];
    private final Paint poiFill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final HashSet<String> poiSeen = new HashSet<>();
    // POI fade (icon + name ease in/out together): same clock/duration as place names.
    // Exits redraw from the retained glyph keys + offsets below until their opacity reaches zero.
    private final RoadLabelFade poiFades = new RoadLabelFade();
    private final HashMap<String, PoiDraw> poiDraws = new HashMap<>();
    private static final class PoiDraw {
        final String iconKey, textKey; final float imageScale, textScale, textOffset;
        PoiDraw(String iconKey, String textKey, float imageScale, float textScale, float textOffset) {
            this.iconKey = iconKey; this.textKey = textKey; this.imageScale = imageScale;
            this.textScale = textScale; this.textOffset = textOffset;
        }
    }
    private final IosLabelAppearance.Profile legacyRoad, legacyPlace;
    private final float density;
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
        density = context.getResources().getDisplayMetrics().density;
        poiAtlases = new PoiIconAtlas[]{PoiIconAtlas.load(context, false), PoiIconAtlas.load(context, true)};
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
        // Capture previous typography before any frame mutates its measurement Paint.
        legacyRoad = new IosLabelAppearance.Profile(-100, fill.getColor(), halo.getColor(),
                10f, fill.getTypeface(), 1f);
        legacyPlace = new IosLabelAppearance.Profile(-101, placeFill.getColor(), placeHalo.getColor(),
                10f, placeFill.getTypeface(), 1f);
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
        wanted.clear();
        for (NativeGpuRenderer.Tile tile : tiles)
            for (NativeMapGeometry.RoadLabel label : tile.geometry.labels) wanted.add((snapshot.appleColors ? appearance.road(label, zoom) : legacyRoad).key(label.text, false));
        for (NativeGpuRenderer.Tile tile : tiles)
            for (NativeMapGeometry.PlaceLabel place : tile.geometry.places)
                wanted.add((snapshot.appleColors ? appearance.place(place, zoom) : legacyPlace).key((snapshot.appleColors ? IosLabelAppearance.placeText(place) : place.text.toUpperCase(java.util.Locale.ROOT)), true));
        int palette = snapshot.appleColors ? 1 : 0;
        PoiIconAtlas poiAtlas = poiAtlases[palette];
        double poiMinZoom = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_POI_MIN_ZOOM", 14d);
        for (NativeGpuRenderer.Tile tile : tiles) for (NativeMapGeometry.Poi poi : tile.geometry.pois)
            if (zoom >= poiMinZoom) {
                wanted.add("poi-icon:" + palette + ":" + (poiAtlas.records().containsKey(poi.type) ? poi.type : -1));
                if (!poi.text.isEmpty()) wanted.add("poi:" + poiAtlas.look(poi.type).key(poi.text, false));
            }
        rasters.retain(wanted);
        if (wanted.isEmpty() && fades.isEmpty() && placeFades.isEmpty() && poiFades.isEmpty() && occlusion.isEmpty()) { trim(); return false; }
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
        double axisTolerance = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_AXIS_EPS_DEG", 10d);
        double diagonalFit = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_DIAGONAL_FIT", 1d);
        fades.beginFrame(rasterStarted, (long) (Math.max(0d, fadeMillis) * 1_000_000d));
        placeFades.beginFrame(rasterStarted, (long) (Math.max(0d, fadeMillis) * 1_000_000d));
        poiFades.beginFrame(rasterStarted, (long) (Math.max(0d, fadeMillis) * 1_000_000d));
        boolean deferred = false;
        occupied.reset(fill.getTextSize() * Math.max(1f, Math.max(textScale, placeScale)), width, height);
        double distance = height * 0.5 / Math.tan(Math.toRadians(NativeGpuRenderer.BUILDING_FOV_DEG) / 2);
        double cb = Math.cos(snapshot.bearing), sb = Math.sin(snapshot.bearing);
        double cp = Math.cos(snapshot.pitch), sp = Math.sin(snapshot.pitch);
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
                if (place.minZoom <= labelZoom && labelZoom < place.maxZoom())
                    placeCandidates.add(new PlaceCandidate(tile, place));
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
            IosLabelAppearance.Profile look = (snapshot.appleColors ? appearance.place(place, zoom) : legacyPlace);
            if (look.height <= 0f) continue;
            IosLabelAppearance.apply(placeFill, null, look);
            String text = (snapshot.appleColors ? IosLabelAppearance.placeText(place) : place.text.toUpperCase(java.util.Locale.ROOT)), key = look.key(text, true);
            float labelScale = placeScale * look.height / 10f;
            float boxWidth = placeFill.measureText(text) * Math.max(1f, labelScale);
            float boxHeight = placeFill.getTextSize() * Math.max(1f, labelScale);
            RectF box = new RectF(anchor[0] - boxWidth / 2 - 3, anchor[1] - boxHeight / 2 - 3,
                    anchor[0] + boxWidth / 2 + 3, anchor[1] + boxHeight / 2 + 3);
            if (box.right < 0 || box.left > width || box.bottom < 0 || box.top > height) continue;
            if (occupied.intersects(box.left, box.top, box.right, box.bottom)) continue;
            Glyph glyph = glyph(key, text, true, look);
            if (glyph == null) continue; // completion or deferred upload requests its own frame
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
                if (!project(snapshot, tile, label.x, label.y, distance, cb, sb, cp, sp, anchor)
                        || !project(snapshot, tile, label.x + label.dx, label.y + label.dy,
                                distance, cb, sb, cp, sp, tangent)) continue;
                float vx = tangent[0] - anchor[0], vy = tangent[1] - anchor[1];
                if (vx * vx + vy * vy < 1f) continue;
                float angle = (float) Math.toDegrees(Math.atan2(vy, vx));
                IosLabelAppearance.Profile look = (snapshot.appleColors ? appearance.road(label, zoom) : legacyRoad);
                if (look.height <= 0f) continue;
                IosLabelAppearance.apply(fill, null, look);
                String key = look.key(label.text, false);
                float labelScale = textScale * look.height / 10f;
                float spacingScale = Math.max(1f, labelScale);
                float textWidth = fill.measureText(label.text) * spacingScale;
                float textHeight = fill.getTextSize() * spacingScale;
                // Purpose: withhold crowded diagonal words at overview until zoom gives their segment room.
                // Invocation: candidate admission before collision, texture upload and fade clocks.
                // Contract: original angle/anchor stay unchanged. Horizontal/vertical labels retain existing
                // policy. Live axis tolerance and segment/text fit ratio apply to every road, never a name.
                // Visual: diagonal names appear road-aligned only once their projected segment fits the word.
                // Verification: host fit/axis/zoom cases; exact bridge screenshots and Android UI untested.
                if (!RoadLabelReadability.visible(vx, vy, fill.measureText(label.text) * labelScale,
                        axisTolerance, diagonalFit)) continue;
                double radians = Math.toRadians(angle);
                float boxWidth = (float) (Math.abs(Math.cos(radians)) * textWidth + Math.abs(Math.sin(radians)) * textHeight);
                float boxHeight = (float) (Math.abs(Math.sin(radians)) * textWidth + Math.abs(Math.cos(radians)) * textHeight);
                RectF box = new RectF(anchor[0] - boxWidth / 2 - 3, anchor[1] - boxHeight / 2 - 3,
                        anchor[0] + boxWidth / 2 + 3, anchor[1] + boxHeight / 2 + 3);
                if (box.right < 0 || box.left > width || box.bottom < 0 || box.top > height) continue;
                if (occupied.intersects(box.left, box.top, box.right, box.bottom)) continue;
                Glyph glyph = glyph(key, label.text, false, look);
                if (glyph == null) continue; // completion or deferred upload requests its own frame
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
                angle = fades.angle(key, wx, wy, angle,
                        (cb * label.dx - sb * label.dy) / Math.hypot(label.dx, label.dy), deadband);
                drawGlyph(glyph, angle, opacity, labelScale);
            }
        }
        // Reuse the same projection, collision grid, text worker and GPU atlas pages.
        // App-owned zoom/collision policy replaces the abandoned inferred native class gate.
        poiSeen.clear();
        float poiSp = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl(
                "TESTAPP_POI_TEXT_SP", snapshot.appleColors ? 10.5d : 10d);
        float iconScale = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_POI_ICON_SCALE", 1d);
        float gap = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_POI_LABEL_GAP_DP", 2d) * density;
        if (Float.isFinite(poiSp) && poiSp > 0f && Float.isFinite(iconScale) && iconScale > 0f && zoom >= poiMinZoom)
            for (NativeGpuRenderer.Tile tile : tiles) for (NativeMapGeometry.Poi poi : tile.geometry.pois) {
                float down = 1f - poi.y;
                if (poi.x < tile.left || poi.x >= tile.right || down < tile.top || down >= tile.bottom
                        || !project(snapshot, tile, poi.x, poi.y, distance, cb, sb, cp, sp, anchor)) continue;
                double wx = tile.x + poi.x * tile.span, wy = tile.y + tile.span - poi.y * tile.span;
                String identity = poi.type + ":" + poi.text + ":" + Math.round(wx * 1000000) + ":" + Math.round(wy * 1000000);
                if (!poiSeen.add(identity)) continue;
                int[] rect = poiAtlas.rect(poi.type);
                if (rect == null) continue;
                IosLabelAppearance.Profile look = poiAtlas.look(poi.type);
                poiFill.set(fill); IosLabelAppearance.apply(poiFill, null, look);
                float scale = poiSp / RASTER_TEXT_SP;
                float imageScale = density * iconScale / poiAtlas.rasterScale;
                if (!snapshot.appleColors) imageScale = density * iconScale * 17f / Math.max(rect[2], rect[3]);
                float iw = rect[2] * imageScale, ih = rect[3] * imageScale;
                float visible = poiAtlas.visualSize(poi.type) * density * iconScale;
                if (snapshot.appleColors && visible > 0f) { iw = Math.min(iw, visible); ih = Math.min(ih, visible); }
                float tw = poiFill.measureText(poi.text) * scale, th = poiFill.getTextSize() * scale;
                float left = anchor[0] - Math.max(iw, tw) / 2 - gap, right = anchor[0] + Math.max(iw, tw) / 2 + gap;
                float top = anchor[1] - ih / 2 - gap, bottom = anchor[1] + ih / 2 + gap + (poi.text.isEmpty() ? 0 : gap + th);
                if (right < 0 || left > width || bottom < 0 || top > height || occupied.intersects(left, top, right, bottom)) continue;
                Glyph text = poi.text.isEmpty() ? null : glyph("poi:" + look.key(poi.text, false), poi.text, false, look);
                if (!poi.text.isEmpty() && text == null) continue;
                Glyph icon = poiIcon(palette, poi.type, rect);
                occupied.insert(left, top, right, bottom);
                float opacity = poiFades.opacity(identity, wx, wy, 0, 0);
                if (opacity < 1f) deferred = true;
                float textOffset = text == null ? 0f : ih / 2 + gap - text.top * scale;
                String iconKey = "poi-icon:" + palette + ":" + (poiAtlas.records().containsKey(poi.type) ? poi.type : -1);
                poiDraws.put(identity, new PoiDraw(iconKey, text == null ? null : "poi:" + look.key(poi.text, false),
                        imageScale, scale, textOffset));
                drawGlyph(icon, 0f, opacity, imageScale);
                if (text != null) {
                    anchor[1] += textOffset;
                    drawGlyph(text, 0f, opacity, scale);
                }
            }
        // Departing POIs (zoomed below the gate, collided, or left coverage) fade out at their world anchor.
        HashSet<String> poiLive = new HashSet<>(poiSeen);
        for (RoadLabelFade.Placement place : poiFades.endFrame()) {
            PoiDraw drawn = poiDraws.get(place.text);
            if (drawn == null) continue;
            poiLive.add(place.text);
            wanted.add(drawn.iconKey);
            if (drawn.textKey != null) wanted.add(drawn.textKey);
            deferred = true;
            Glyph icon = glyphs.get(drawn.iconKey);
            Glyph label = drawn.textKey == null ? null : glyphs.get(drawn.textKey);
            if (icon == null || !projectWorld(snapshot, place.x, place.y, distance, cb, sb, cp, sp, anchor)) continue;
            drawGlyph(icon, 0f, place.opacity, drawn.imageScale);
            if (label != null) {
                anchor[1] += drawn.textOffset;
                drawGlyph(label, 0f, place.opacity, drawn.textScale);
            }
        }
        poiDraws.keySet().retainAll(poiLive);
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
            if (!projectWorld(snapshot, label.x, label.y, distance, cb, sb, cp, sp, anchor)
                    || !projectWorld(snapshot, label.x + label.dx, label.y + label.dy,
                            distance, cb, sb, cp, sp, tangent)) continue;
            float vx = tangent[0] - anchor[0], vy = tangent[1] - anchor[1];
            if (vx * vx + vy * vy >= 1f) drawGlyph(glyph, RoadLabelFade.angle(label,
                    (float) Math.toDegrees(Math.atan2(vy, vx)),
                    (cb * label.dx + sb * label.dy) / Math.hypot(label.dx, label.dy), deadband), label.opacity);
        }
        deferred |= occlusion.endFrame();
        flush();
        trim();
        int error = GLES30.glGetError();
        if (error != GLES30.GL_NO_ERROR) throw new IllegalStateException("Road label GL error " + error);
        return deferred;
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

    // Atlas decoding/fonts happen in the constructor; this is a single GL upload per palette/context.
    private Glyph poiIcon(int palette, int type, int[] rect) {
        if (!poiAtlases[palette].records().containsKey(type)) type = -1;
        String key = "poi-icon:" + palette + ":" + type;
        Glyph value = glyphs.get(key);
        if (value != null) return value;
        PoiIconAtlas atlas = poiAtlases[palette];
        Page page = poiPages[palette];
        if (page == null) {
            int side = 1;
            while (side < Math.max(atlas.bitmap.getWidth(), atlas.bitmap.getHeight()) + 2) side *= 2;
            if (side > maxTexture) throw new IllegalStateException("POI atlas exceeds texture size");
            page = newPage(side);
            int[] reserve = page.layout.allocate(atlas.bitmap.getWidth(), atlas.bitmap.getHeight());
            if (reserve == null) throw new IllegalStateException("POI atlas does not fit");
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, page.texture);
            GLUtils.texSubImage2D(GLES30.GL_TEXTURE_2D, 0, reserve[0], reserve[1], atlas.bitmap);
            poiPages[palette] = page;
            for (Map.Entry<Integer, int[]> entry : atlas.records().entrySet()) {
                int[] r = entry.getValue(); if (r == null) continue;
                glyphs.put("poi-icon:" + palette + ":" + entry.getKey(), new Glyph(page,
                        reserve[0] + r[0], reserve[1] + r[1], r[2], r[3], -r[2] / 2f, -r[3] / 2f, 10f));
            }
        }
        return glyphs.get(key);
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
            for (int i = 0; i < poiPages.length; i++) if (poiPages[i] == page) poiPages[i] = null;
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
    void abandon() { java.util.Arrays.fill(poiPages, null); rasters.reset(); glyphs.clear(); pages.clear(); runs.clear(); wanted.clear(); occupied.reset(1, 1, 1); fades.clear(); placeFades.clear(); poiFades.clear(); poiDraws.clear(); occlusion.abandon(); cacheBytes = 0; program = vao = vbo = 0; }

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
