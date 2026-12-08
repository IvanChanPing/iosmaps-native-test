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
    // GL-thread projection/layout scratch; the background LabelStager owns its own (2026-12-04, iOS staging split).
    private final LabelProjector gl = new LabelProjector();
    private final float[] anchor = gl.anchor;
    private final LabelStager stager;
    private final java.util.IdentityHashMap<NativeMapGeometry, NativeGpuRenderer.Tile> tileOf = new java.util.IdentityHashMap<>();
    // Staged names the depth test last found hidden: re-tested every frame, kept out of staging until visible.
    private final java.util.HashMap<String, LabelStager.Entry> hiddenEntries = new java.util.HashMap<>();
    private java.util.Set<String> hidden = java.util.Collections.emptySet();
    private final LinkedHashMap<String, Glyph> glyphs = new LinkedHashMap<>(32, 0.75f, true);
    private final HashSet<String> wanted = new HashSet<>();
    private final RoadLabelFade fades = new RoadLabelFade();
    private final RoadLabelFade placeFades = new RoadLabelFade();
    private final RoadLabelOcclusion occlusion = new RoadLabelOcclusion();
    // iOS curved-name layout result of the GL projector; letter cuts of drawn names (from staging) for exits.
    private final RoadLabelPath layout = gl.layout;
    private final LinkedHashMap<String, float[]> letterCuts = new LinkedHashMap<String, float[]>(64, 0.75f, true) {
        @Override protected boolean removeEldestEntry(Map.Entry<String, float[]> eldest) { return size() > 4096; }
    };
    private int diagPlaced, diagBent, diagOffPath, diagCulled, diagNumbersMax, diagNumbersShownMax, diagNumbersTooBigMax;
    // GL-thread time split of the label pass (roadLabelDiag v=2): word-image upload, staged display layout, exits.
    private long diagUploadNs, diagEntriesNs, diagExitsNs, diagOcclusionNs; private int diagUploads;
    private long diagWindow;
    // DEBUG (Claude 2026-12-08, frame drops): per-FRAME split of this label pass for NativeGpuRenderer's slowFrame line.
    // roadLabelDiag v=2 only has per-second sums, which cannot say what makes a single 20-35 ms label frame.
    private long frStageNs, frUploadNs, frPageNs, frPlaceNs, frFadeNs, frEmitNs, frOccNs, frEntriesNs, frExitsNs, frFlushNs;
    private int frUploads, frEntries, frExits, frHidden; private long frExitMaxNs, frPreNs, frHideNs;
    private long frPlcNs; private int frPlc;   // place-name (non-road) branch of the entries loop
    String frameSplit() {
        return " lStage=" + frStageNs / 1000 + " lEnt=" + frEntriesNs / 1000 + " lPlace=" + frPlaceNs / 1000
                + " lFade=" + frFadeNs / 1000 + " lEmit=" + frEmitNs / 1000 + " lOcc=" + frOccNs / 1000
                + " lUp=" + frUploadNs / 1000 + " lUps=" + frUploads + " lPage=" + frPageNs / 1000
                + " lPre=" + frPreNs / 1000 + " lHide=" + frHideNs / 1000 + " lHid=" + frHidden
                + " lExit=" + frExitsNs / 1000 + " lExits=" + frExits + " lExitMax=" + frExitMaxNs / 1000 + " lFlush=" + frFlushNs / 1000 + " lN=" + frEntries
                + " lPlc=" + frPlcNs / 1000 + " lPlcN=" + frPlc;
    }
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
        stager = new LabelStager(fill, placeFill, legacyRoad, legacyPlace);
    }

    // Purpose/invocation: share on-demand GL wakeups with completed CPU word preparation.
    // Contract: road/place styles remain separate; callback only requests a frame. Source-reviewed.
    void setRenderAgain(Runnable callback) { renderAgain = callback; rasters.setWake(callback); stager.setWake(callback); }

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
        frStageNs = frUploadNs = frPageNs = frPlaceNs = frFadeNs = frEmitNs = frOccNs = frEntriesNs = frExitsNs = frFlushNs = 0;
        frUploads = frEntries = frExits = frHidden = 0; frExitMaxNs = frPreNs = frHideNs = 0; frPlcNs = 0; frPlc = 0;
        if (width <= 0 || height <= 0) return false;
        this.width = width; this.height = height;
        IosRoadStyles sheet = IosRoadStyles.loaded();
        if (sheet == null) return false;
        IosLabelAppearance appearance = sheet.labelAppearance;
        double fadeMillis = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_FADE_MS", 300d);
        // TESTAPP_LABEL_TEXT_SP controls displayed road-name size (native10 fallback); rasters stay 13sp.
        double textSp = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_TEXT_SP", NATIVE_DEFAULT_TEXT_SP);
        textScale = Double.isFinite(textSp) && textSp > 0d && textSp <= Float.MAX_VALUE
                ? (float) textSp / RASTER_TEXT_SP : NATIVE_DEFAULT_TEXT_SP / RASTER_TEXT_SP;
        double placeSp = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_PLACE_TEXT_SP", 10d);
        placeScale = Double.isFinite(placeSp) && placeSp > 0d && placeSp <= Float.MAX_VALUE
                ? (float) placeSp / RASTER_TEXT_SP : 10f / RASTER_TEXT_SP;
        double deadband = Math.max(0d, com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_DIRECTION_EPS", 0.01d));
        // iOS placeGlyphsOnRoadPath bend limits (VectorKit 0.8 / 0.6; <= 0 disables), live keys.
        float bendShort = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_BEND_SHORT", 0.8d);
        float bendLong = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_BEND_LONG", 0.6d);
        // User 2026-12-04: building numbers only from this zoom (live key, default 18).
        float numberMinZoom = (float) com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_NUMBER_MIN_ZOOM", 18d);
        // iOS staging/display split (LabelStager header): choosing + colliding names runs in the background on a
        // snapshot (layoutForStaging); this GL pass only re-lays the staged names with this frame's camera
        // (layoutForDisplay), uploads their words, runs the depth test, fades and draws.
        long stageStarted = System.nanoTime();
        boolean stagingDue = stager.request(new LabelStager.Input(snapshot, tiles, width, height, zoom, textScale,
                placeScale, bendShort, bendLong, numberMinZoom, appearance, hidden));
        LabelStager.Staged staged = stager.latest();
        wanted.clear();
        if (staged != null) wanted.addAll(staged.wanted);
        rasters.retain(wanted);
        frStageNs = System.nanoTime() - stageStarted;
        if ((staged == null || staged.entries.isEmpty()) && fades.isEmpty() && placeFades.isEmpty()
                && occlusion.isEmpty() && hiddenEntries.isEmpty()) { trim(); return stagingDue; }
        long preStarted = System.nanoTime();
        initialize();
        gl.begin(snapshot, width, height);
        occlusion.beginFrame(snapshot, camera, depthVersion, width, height);
        GLES30.glDisable(GLES30.GL_DEPTH_TEST); GLES30.glDisable(GLES30.GL_STENCIL_TEST);
        GLES30.glDisable(GLES30.GL_SCISSOR_TEST); GLES30.glDisable(GLES30.GL_CULL_FACE);
        GLES30.glEnable(GLES30.GL_BLEND);
        GLES30.glBlendFunc(GLES30.GL_ONE, GLES30.GL_ONE_MINUS_SRC_ALPHA); // Canvas bitmaps are premultiplied
        GLES30.glUseProgram(program); GLES30.glBindVertexArray(vao);
        GLES30.glBindBuffer(GLES30.GL_ARRAY_BUFFER, vbo); GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
        rasterStarted = System.nanoTime(); rasterCount = 0;
        quad.clear(); runs.clear();
        fades.beginFrame(rasterStarted, (long) (Math.max(0d, fadeMillis) * 1_000_000d));
        placeFades.beginFrame(rasterStarted, (long) (Math.max(0d, fadeMillis) * 1_000_000d));
        boolean deferred = stagingDue;
        // A staged name belongs to its decoded tile (geometry), found again in this frame's drawn tiles even when
        // the Scene was rebuilt since staging; a tile no longer drawn drops its names until the next staging.
        tileOf.clear();
        for (NativeGpuRenderer.Tile tile : tiles) tileOf.putIfAbsent(tile.geometry, tile);
        long hideStarted = System.nanoTime(); frPreNs = hideStarted - preStarted; frHidden = hiddenEntries.size();
        // Names hidden behind 3D geometry stay out of staging until the depth test sees them again.
        for (Iterator<Map.Entry<String, LabelStager.Entry>> it = hiddenEntries.entrySet().iterator(); it.hasNext(); ) {
            LabelStager.Entry e = it.next().getValue();
            NativeGpuRenderer.Tile tile = tileOf.get(e.geometry);
            if (tile == null) { it.remove(); continue; }
            float lx = e.road ? e.roadLabel.x : e.placeLabel.x, ly = e.road ? e.roadLabel.y : e.placeLabel.y;
            if (occlusion.visible(e.key, tile.x + lx * tile.span, tile.y + tile.span - ly * tile.span, pixelsPerMetre(snapshot, tile)))
                it.remove();
        }
        long entriesStarted = System.nanoTime(); frHideNs = entriesStarted - hideStarted;
        if (staged != null) for (LabelStager.Entry e : staged.entries) {
            NativeGpuRenderer.Tile tile = tileOf.get(e.geometry);
            if (tile == null) continue;
            frEntries++;
            if (!e.road) {
                long plcStarted = System.nanoTime();   // lPlc: place-name branch (was untimed; FrameDiag 6d9ad2d)
                try {
                NativeMapGeometry.PlaceLabel place = e.placeLabel;
                float down = 1f - place.y;
                if (place.x < tile.left || place.x > tile.right || down < tile.top || down > tile.bottom
                        || !gl.project(tile, place.x, place.y, anchor)) continue;
                Glyph glyph = glyph(e.key, e.text, true, e.look);
                if (glyph == null) continue;   // word still rasterizing: its space was kept by staging
                double wx = tile.x + place.x * tile.span, wy = tile.y + tile.span - place.y * tile.span;
                if (!occlusion.visible(e.key, wx, wy, pixelsPerMetre(snapshot, tile))) { hiddenEntries.put(e.key, e); continue; }
                float opacity = placeFades.opacity(e.key, wx, wy, 0, 0);
                if (opacity < 1f) deferred = true;
                drawGlyph(glyph, 0f, opacity, e.scale);
                continue;
                } finally { frPlcNs += System.nanoTime() - plcStarted; frPlc++; }
            }
            NativeMapGeometry.RoadLabel label = e.roadLabel;
            float down = 1f - label.y; // coverage clips are Y-down; decoded road coordinates are Y-up
            if (label.x < tile.left || label.x > tile.right || down < tile.top || down > tile.bottom) continue;
            // layoutForDisplay: the staged name's letters walk its road again with this frame's camera; a name
            // that no longer fits its road or now crosses a sharp bend is not drawn this frame.
            long placeStarted = System.nanoTime();
            int placed = gl.place(tile.x, tile.y, tile.span, label, e.cut, e.scale, false, bendShort, bendLong);
            frPlaceNs += System.nanoTime() - placeStarted;
            if (placed != RoadLabelPath.OK) continue;
            Glyph glyph = glyph(e.key, label.text, false, e.look);
            if (glyph == null) continue;
            double wx = tile.x + label.x * tile.span, wy = tile.y + tile.span - label.y * tile.span;
            // Native antenna admission tests shared mesh depth; unknown first results wait.
            long occlusionStarted = System.nanoTime();
            boolean seen = occlusion.visible(e.key, wx, wy, pixelsPerMetre(snapshot, tile));
            diagOcclusionNs += System.nanoTime() - occlusionStarted; frOccNs += System.nanoTime() - occlusionStarted;
            if (!seen) { hiddenEntries.put(e.key, e); continue; }
            long fadeStarted = System.nanoTime();
            float opacity = fades.opacity(e.key, wx, wy, label.dx * tile.span, -label.dy * tile.span);
            if (opacity < 1f) deferred = true;
            fades.shape(e.key, wx, wy, label, tile.x, tile.y, tile.span);
            // Reading direction: iOS findLineLayoutDirection vector, kept through the +/-0.01 deadband.
            float forward = (float) Math.toDegrees(Math.atan2(layout.dirY, layout.dirX));
            if (fades.angle(e.key, wx, wy, forward, layout.dirX, deadband) != forward)
                gl.place(tile.x, tile.y, tile.span, label, e.cut, e.scale, true, 0f, 0f);
            letterCuts.put(e.key, e.cut);   // exiting name keeps its curved letters
            long emitStarted = System.nanoTime();
            frFadeNs += emitStarted - fadeStarted;   // includes the reversed re-place, if any
            drawLetters(glyph, e.cut, opacity, e.scale);
            frEmitNs += System.nanoTime() - emitStarted;
            diagPlaced++;
        }
        long exitsStarted = System.nanoTime();
        diagEntriesNs += exitsStarted - entriesStarted; frEntriesNs = exitsStarted - entriesStarted;
        hidden = hiddenEntries.isEmpty() ? java.util.Collections.emptySet() : new HashSet<>(hiddenEntries.keySet());
        for (RoadLabelFade.Placement place : placeFades.endFrame()) {
            wanted.add(place.text);
            deferred = true;
            Glyph glyph = glyphs.get(place.text);
            if (glyph == null) throw new IllegalStateException("Missing fading place texture");
            if (gl.projectWorld(place.x, place.y, anchor))
                drawGlyph(glyph, 0f, place.opacity, placeScale * glyph.sourceHeight / 10f);
        }
        long exitLoopStarted = System.nanoTime();
        for (RoadLabelFade.Placement label : fades.endFrame()) {
            long oneExitStarted = System.nanoTime(); frExits++;
            frExitMaxNs = Math.max(frExitMaxNs, oneExitStarted - exitLoopStarted); exitLoopStarted = oneExitStarted;
            wanted.add(label.text); // pin the existing word texture until the exit completes
            deferred = true;
            Glyph glyph = glyphs.get(label.text);
            if (glyph == null) throw new IllegalStateException("Missing fading label texture");
            // Exiting names keep their curved letters while their road still fits on screen (no bend limit).
            float[] cut = label.shape == null ? null : letterCuts.get(label.text);
            float exitScale = textScale * glyph.sourceHeight / 10f;
            if (cut != null && gl.place(label.tileX, label.tileY, label.span, label.shape, cut, exitScale,
                    false, 0f, 0f) == RoadLabelPath.OK) {
                float forward = (float) Math.toDegrees(Math.atan2(layout.dirY, layout.dirX));
                if (RoadLabelFade.angle(label, forward, layout.dirX, deadband) != forward)
                    gl.place(label.tileX, label.tileY, label.span, label.shape, cut, exitScale, true, 0f, 0f);
                drawLetters(glyph, cut, label.opacity, exitScale);
                continue;
            }
            if (!gl.projectWorld(label.x, label.y, anchor)
                    || !gl.projectWorld(label.x + label.dx, label.y + label.dy, gl.tangent)) continue;
            float vx = gl.tangent[0] - anchor[0], vy = gl.tangent[1] - anchor[1];
            if (vx * vx + vy * vy >= 1f) drawGlyph(glyph, RoadLabelFade.angle(label,
                    (float) Math.toDegrees(Math.atan2(vy, vx)),
                    (gl.cosBearing() * label.dx + gl.sinBearing() * label.dy) / Math.hypot(label.dx, label.dy), deadband), label.opacity);
        }
        diagExitsNs += System.nanoTime() - exitsStarted; frExitsNs = System.nanoTime() - exitsStarted;
        deferred |= occlusion.endFrame();
        if (staged != null) {
            diagBent = Math.max(diagBent, staged.bent); diagOffPath = Math.max(diagOffPath, staged.offPath);
            diagCulled = Math.max(diagCulled, staged.culled);
            diagNumbersMax = Math.max(diagNumbersMax, staged.numbersSeen);
            diagNumbersShownMax = Math.max(diagNumbersShownMax, staged.numbersShown);
            diagNumbersTooBigMax = Math.max(diagNumbersTooBigMax, staged.numbersTooBig);
        }
        if (rasterStarted - diagWindow >= 1_000_000_000L) {
            if (diagWindow != 0) DiagLog.log("roadLabelDiag v=2 placedFrames=" + diagPlaced + " bentMax=" + diagBent
                    + " offPathMax=" + diagOffPath + " bendShort=" + bendShort + " bendLong=" + bendLong
                    + " culledOffscreenMax=" + diagCulled + " numbersMax=" + diagNumbersMax + " numbersOnScreenMax=" + diagNumbersShownMax
                    + " numbersTooBigMax=" + diagNumbersTooBigMax
                    + " stages=" + stager.diagStages
                    + " stageMsMax=" + String.format(java.util.Locale.ROOT, "%.1f", stager.diagStageNanosMax / 1e6)
                    + " staged=" + (staged == null ? 0 : staged.entries.size()) + " hidden=" + hiddenEntries.size()
                    + " glUploadMs=" + String.format(java.util.Locale.ROOT, "%.1f", diagUploadNs / 1e6) + " glUploads=" + diagUploads
                    + " glEntriesMs=" + String.format(java.util.Locale.ROOT, "%.1f", diagEntriesNs / 1e6)
                    + " glExitsMs=" + String.format(java.util.Locale.ROOT, "%.1f", diagExitsNs / 1e6)
                    + " glOcclusionMs=" + String.format(java.util.Locale.ROOT, "%.1f", diagOcclusionNs / 1e6)
                    + " projVerts=" + gl.diagProjected + " places=" + gl.diagPlaces
                    + " fillRings=" + TilePath.FILL_RINGS.get() + " fillFallbackPaths=" + TilePath.FILL_FALLBACK_PATHS.get()
                    + " footprintTiles=" + BuildingFootprints.diagTiles
                    + " footprintMsMax=" + String.format(java.util.Locale.ROOT, "%.1f", BuildingFootprints.diagNanosMax / 1e6)
                    + " footprintKB=" + BuildingFootprints.diagBytes / 1024
                    + " footprintDiskHits=" + FootprintDiskCache.diagHits + " footprintDiskMisses=" + FootprintDiskCache.diagMisses
                    + " footprintDiskMsMax=" + String.format(java.util.Locale.ROOT, "%.1f", FootprintDiskCache.diagReadNanosMax / 1e6)
                    + " heapMB=" + (Runtime.getRuntime().totalMemory() - Runtime.getRuntime().freeMemory()) / (1 << 20));
            diagWindow = rasterStarted; diagPlaced = diagBent = diagOffPath = diagCulled = diagNumbersMax = diagNumbersShownMax = diagNumbersTooBigMax = 0;
            stager.diagStages = 0; stager.diagStageNanosMax = 0;
            diagUploadNs = diagEntriesNs = diagExitsNs = diagOcclusionNs = 0; diagUploads = 0;
            gl.diagProjected = 0; gl.diagPlaces = 0;
            BuildingFootprints.diagTiles = 0; BuildingFootprints.diagNanosMax = 0; BuildingFootprints.diagBytes = 0;
            FootprintDiskCache.diagHits = 0; FootprintDiskCache.diagMisses = 0; FootprintDiskCache.diagReadNanosMax = 0;
        }
        long flushStarted = System.nanoTime();
        flush();
        trim();
        frFlushNs = System.nanoTime() - flushStarted;
        int error = GLES30.glGetError();
        if (error != GLES30.GL_NO_ERROR) throw new IllegalStateException("Road label GL error " + error);
        return deferred;
    }

    // Screen pixels per metre at this tile's latitude (antenna probe length), as computed before the split.
    private static double pixelsPerMetre(NativeGpuRenderer.Scene snapshot, NativeGpuRenderer.Tile tile) {
        double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * (tile.y + tile.span / 2) / 4096.0)));
        return snapshot.unit * 4096.0 / (40075016.686 * Math.cos(lat));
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
        long uploadStarted = System.nanoTime();
        LabelRasterQueue.Raster raster = rasters.poll(key, text, place, maxTexture, look);
        if (raster == null) { diagUploadNs += System.nanoTime() - uploadStarted; frUploadNs += System.nanoTime() - uploadStarted; return null; }
        Bitmap bitmap = raster.bitmap;
        int w = bitmap.getWidth(), h = bitmap.getHeight();
        try {
            Page page = null; int[] slot = null;
            for (Page candidate : pages) {
                slot = candidate.layout.allocate(w, h);
                if (slot != null) { page = candidate; break; }
            }
            if (page == null) {
                long pageStarted = System.nanoTime();
                page = newPage(Math.min(maxTexture, Math.max(1024, Math.max(w, h) + 2)));
                frPageNs += System.nanoTime() - pageStarted;
                slot = page.layout.allocate(w, h);
                if (slot == null) throw new IllegalStateException("Atlas region does not fit");
            }
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, page.texture);
            GLUtils.texSubImage2D(GLES30.GL_TEXTURE_2D, 0, slot[0], slot[1], bitmap);
            if (!page.cleared) clearRing(slot[0], slot[1], w, h);
            Glyph value = new Glyph(page, slot[0], slot[1], w, h, raster.left, raster.top, look.height);
            glyphs.put(key, value); rasterCount++; diagUploads++; frUploads++;
            return value;
        } finally { bitmap.recycle(); diagUploadNs += System.nanoTime() - uploadStarted; frUploadNs += System.nanoTime() - uploadStarted; }
    }

    private volatile Runnable renderAgain;

    // Purpose (Claude 2026-12-08, frame drops: slowFrame lPage 10-23 ms = newPage zero-filling a whole 1024x1024 page,
    // 4 MB, in one frame): only the one-texel transparent border around each word is ever sampled outside the word
    // (LabelAtlasLayout keeps a 1-texel border; GL_LINEAR without mipmaps reads at most one texel past the UV edge),
    // so a page made with TESTAPP_LABEL_PAGE_RING=1 skips the full clear and zeroes just that ring after each upload.
    // Same sampled texels as before. 0 = old full clear.
    private ByteBuffer ringZero;
    private void clearRing(int x, int y, int w, int h) {
        int longest = Math.max(w, h) + 2;
        if (ringZero == null || ringZero.capacity() < longest * 4) ringZero = ByteBuffer.allocateDirect(longest * 4);
        ringZero.rewind(); GLES30.glTexSubImage2D(GLES30.GL_TEXTURE_2D, 0, x - 1, y - 1, w + 2, 1, GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, ringZero);
        ringZero.rewind(); GLES30.glTexSubImage2D(GLES30.GL_TEXTURE_2D, 0, x - 1, y + h, w + 2, 1, GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, ringZero);
        ringZero.rewind(); GLES30.glTexSubImage2D(GLES30.GL_TEXTURE_2D, 0, x - 1, y, 1, h, GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, ringZero);
        ringZero.rewind(); GLES30.glTexSubImage2D(GLES30.GL_TEXTURE_2D, 0, x + w, y, 1, h, GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, ringZero);
    }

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
            page.cleared = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_PAGE_RING", 1d) < 0.5;
            if (page.cleared) {
            // Clear by rows: avoid allocating a second full atlas-sized CPU bitmap.
            int rows = Math.min(32, side);
            ByteBuffer zero = ByteBuffer.allocateDirect(side * rows * 4);
            for (int row = 0; row < side; row += rows) {
                zero.rewind(); GLES30.glTexSubImage2D(GLES30.GL_TEXTURE_2D, 0, 0, row, side, Math.min(rows, side - row),
                        GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, zero);
            }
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
    void abandon() { rasters.reset(); glyphs.clear(); pages.clear(); runs.clear(); wanted.clear(); hiddenEntries.clear(); hidden = java.util.Collections.emptySet(); stager.clear(); fades.clear(); placeFades.clear(); occlusion.abandon(); cacheBytes = 0; program = vao = vbo = 0; }

    private static final class Page {
        final int texture;
        final LabelAtlasLayout layout;
        boolean cleared = true;   // false = ring mode: each word's border is zeroed at upload (clearRing)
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


}
