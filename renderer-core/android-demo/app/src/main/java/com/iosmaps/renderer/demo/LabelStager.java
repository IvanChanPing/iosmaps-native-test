package com.iosmaps.renderer.demo;

import android.graphics.Paint;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.atomic.AtomicReference;

/**
 * LabelStager — chooses which street/place names are shown, on a background thread (iOS "staging").
 *
 * Why (phone log 2026-12-04, build e05c8b5): the whole label pass ran on the GL thread every frame and took
 * 0.4 s of every second while pinching over 10+ tiles (labelPassDiag wallTotalUs 565-626k), so frames dropped.
 * iOS splits the same work in two (VectorKit 24B156 symbols): md::LabelManager::layoutForStaging /
 * StandardLabeler::layoutLabelsForStaging pick and collide labels in the background (LabelManager::
 * tryWaitForBkgdUpdateComplete), at md::LabelManager::updateIntervalInMs (per-mode table, fallback constant
 * 100 ms: `mov w0,#0x64` at 0x1b6677158); md::Label::layoutForDisplay then re-lays only the staged labels every
 * frame with the current camera.
 * What: this class is the staging half. From one immutable frame snapshot it walks every drawn tile's names
 * (same order, zoom gates, house-number gate, iOS curved-road layout and bend limits, collision grid, "pending
 * word keeps its space" rule as MapRoadLabels had on the GL thread) and returns the admitted names in admission
 * order plus the raster "wanted" key set. Names the GL thread last found hidden behind 3D geometry (occlusion)
 * are skipped without taking space, as before.
 * Invocation: MapRoadLabels.draw (GL thread) calls request() with a snapshot; one daemon worker runs at most one
 * staging at a time (latest snapshot wins) and wakes the renderer when a result is ready; latest() returns it.
 * Contract: worker-only state = its own Paint copies, collision grid, RoadLabelPath, cut cache and the label
 * objects' cachedKey/measured* fields. Scene/Tile are immutable; nothing here touches GL.
 * Live keys: TESTAPP_LABEL_STAGE_MS (default 100 = iOS fallback interval; 0 = stage again as soon as idle).
 * Verification: Java parse + host projection/layout checks; phone frame times pending (roadLabelDiag stageMsMax).
 */
final class LabelStager {
    /** One admitted name, in admission order. geometry identifies its tile across Scene rebuilds. */
    static final class Entry {
        final boolean road;
        final NativeMapGeometry geometry;
        final NativeMapGeometry.RoadLabel roadLabel;
        final NativeMapGeometry.PlaceLabel placeLabel;
        final String key, text;
        final IosLabelAppearance.Profile look;
        final float scale;
        final float[] cut;   // road letter cuts (immutable once published); null for places
        Entry(boolean road, NativeMapGeometry geometry, NativeMapGeometry.RoadLabel roadLabel,
              NativeMapGeometry.PlaceLabel placeLabel, String key, String text, IosLabelAppearance.Profile look,
              float scale, float[] cut) {
            this.road = road; this.geometry = geometry; this.roadLabel = roadLabel; this.placeLabel = placeLabel;
            this.key = key; this.text = text; this.look = look; this.scale = scale; this.cut = cut;
        }
    }

    /** Immutable staging input captured on the GL thread. */
    static final class Input {
        final NativeGpuRenderer.Scene scene;
        final NativeGpuRenderer.Tile[] tiles;
        final int width, height;
        final float zoom, textScale, placeScale, bendShort, bendLong, numberMinZoom;
        final IosLabelAppearance appearance;
        final Set<String> hidden;
        Input(NativeGpuRenderer.Scene scene, List<NativeGpuRenderer.Tile> tiles, int width, int height, float zoom,
              float textScale, float placeScale, float bendShort, float bendLong, float numberMinZoom,
              IosLabelAppearance appearance, Set<String> hidden) {
            this.scene = scene; this.tiles = tiles.toArray(new NativeGpuRenderer.Tile[0]);
            this.width = width; this.height = height; this.zoom = zoom; this.textScale = textScale;
            this.placeScale = placeScale; this.bendShort = bendShort; this.bendLong = bendLong;
            this.numberMinZoom = numberMinZoom; this.appearance = appearance; this.hidden = hidden;
        }
        /** Same names would be chosen: same camera snapshot, same drawn tiles, same live values. */
        boolean sameAs(Input o) {
            if (o == null || o.scene != scene || o.width != width || o.height != height || o.zoom != zoom
                    || o.textScale != textScale || o.placeScale != placeScale || o.bendShort != bendShort
                    || o.bendLong != bendLong || o.numberMinZoom != numberMinZoom || o.appearance != appearance
                    || o.tiles.length != tiles.length || !o.hidden.equals(hidden)) return false;
            for (int i = 0; i < tiles.length; i++) if (o.tiles[i] != tiles[i]) return false;
            return true;
        }
    }

    static final class Staged {
        final ArrayList<Entry> entries;
        final HashSet<String> wanted;
        final int culled, bent, offPath, numbersSeen, numbersShown;
        int numbersTooBig;   // building numbers held back because they do not fit their building yet
        // DBG/labels (Claude 2026-12-09, debugging-mode, REMOVE after fix): run 48231715309 had 276 road names, culled=27,
        // bent=0, offPath=0, entries=0, so 249 left stage() through uncounted exits. Order: zoom, tile, look, box, overlap, hidden.
        int[] dbgRoadDrops = new int[6];
        String dbgRoadSample = "";
        final long nanos;
        Staged(ArrayList<Entry> entries, HashSet<String> wanted, int culled, int bent, int offPath,
               int numbersSeen, int numbersShown, long nanos) {
            this.entries = entries; this.wanted = wanted; this.culled = culled; this.bent = bent;
            this.offPath = offPath; this.numbersSeen = numbersSeen; this.numbersShown = numbersShown; this.nanos = nanos;
        }
    }

    private static final float NUMBER_MARGIN_PX = 96f;   // a number's label box reaches this far from its anchor
    private final Paint fill, placeFill;                 // worker-private copies (Paint is not thread-safe)
    private final IosLabelAppearance.Profile legacyRoad, legacyPlace;
    private final LabelCollisionGrid occupied = new LabelCollisionGrid();
    private final LabelProjector projector = new LabelProjector();
    private float[] widths = new float[32];
    private final LinkedHashMap<String, float[]> letterCuts = new LinkedHashMap<String, float[]>(64, 0.75f, true) {
        @Override protected boolean removeEldestEntry(Map.Entry<String, float[]> eldest) { return size() > 4096; }
    };
    private final AtomicReference<Staged> latest = new AtomicReference<>();
    private final Object lock = new Object();
    private Input pendingInput;        // guarded by lock
    private Input lastSubmitted;       // GL thread only
    private long lastSubmitNanos;      // GL thread only
    private boolean running;           // guarded by lock
    private volatile Runnable wake;
    private final Thread worker;
    // Diagnostics (worker writes, GL reads once a second; approximate is fine).
    volatile long diagStages, diagStageNanosMax;

    LabelStager(Paint fill, Paint placeFill, IosLabelAppearance.Profile legacyRoad, IosLabelAppearance.Profile legacyPlace) {
        this.fill = new Paint(fill); this.placeFill = new Paint(placeFill);
        this.legacyRoad = legacyRoad; this.legacyPlace = legacyPlace;
        worker = new Thread(this::loop, "label-stage");
        worker.setDaemon(true);
        worker.setPriority(Thread.NORM_PRIORITY - 1);
        worker.start();
    }

    void setWake(Runnable callback) { wake = callback; }

    /** GL context lost or render thread joined: drop the last result so no decoded tile stays referenced. */
    void clear() { latest.set(null); lastSubmitted = null; lastSubmitNanos = 0; }
    Staged latest() { return latest.get(); }

    /**
     * GL thread, once per frame. Submits a new staging when the snapshot changed and the interval has passed.
     * Returns true when a changed snapshot still waits to be staged (caller keeps frames coming).
     */
    boolean request(Input input) {
        if (input.sameAs(lastSubmitted)) return false;
        double intervalMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LABEL_STAGE_MS", 100d);
        long now = System.nanoTime();
        if (latest.get() != null && now - lastSubmitNanos < (long) (Math.max(0d, intervalMs) * 1_000_000d)) return true;
        synchronized (lock) {
            if (running) return true;          // one staging at a time; resubmitted when it finishes
            pendingInput = input; running = true; lock.notifyAll();
        }
        lastSubmitted = input; lastSubmitNanos = now;
        return true;
    }

    private void loop() {
        while (true) {
            Input input;
            synchronized (lock) {
                while (pendingInput == null) {
                    try { lock.wait(); } catch (InterruptedException e) { return; }
                }
                input = pendingInput; pendingInput = null;
            }
            long started = System.nanoTime();
            Staged staged = null;
            String failure = null;
            try {
                staged = stage(input, started);
                latest.set(staged);
                diagStages++; diagStageNanosMax = Math.max(diagStageNanosMax, staged.nanos);
            } catch (RuntimeException error) {
                failure = error.toString();
                DiagLog.log("labelStage failed " + error);
            } finally {
                logStage(input, staged, failure, started);
                synchronized (lock) { running = false; }
                Runnable callback = wake;
                if (callback != null) callback.run();
            }
        }
    }

    // Canonical staging line (Claude 2026-12-09, user-asked logging research: Stripe/brandur canonical log lines = one
    // key=value line per unit of work, written in finally, guarded so logging can never break the work; PostHog/
    // Honeycomb = keep every failure/slow case, sample the boring ones). One staging = one unit of work. Logged:
    // the first staging, every failure, every slow one (> 50 ms), and whenever the result flips between "names
    // found" and "no names"; quiet stagings are only counted (quietSince=). Worker thread; DiagLog is bounded+async.
    private Boolean lastStageEmpty;   // worker thread only
    private long stagesQuiet;         // worker thread only
    private void logStage(Input in, Staged staged, String failure, long started) {
        try {
            long nanos = System.nanoTime() - started;
            boolean empty = staged == null || staged.entries.isEmpty();
            boolean flipped = lastStageEmpty == null || lastStageEmpty != empty;
            lastStageEmpty = empty;
            if (failure == null && !flipped && nanos <= 50_000_000L) { stagesQuiet++; return; }
            int roads = 0, places = 0;
            for (NativeGpuRenderer.Tile tile : in.tiles) { roads += tile.geometry.labels.length; places += tile.geometry.places.length; }
            DiagLog.log("labelStage n=" + diagStages + " ms=" + String.format(java.util.Locale.ROOT, "%.1f", nanos / 1e6)
                    + " tiles=" + in.tiles.length + " roadLabels=" + roads + " places=" + places
                    + " entries=" + (staged == null ? -1 : staged.entries.size())
                    + " culled=" + (staged == null ? -1 : staged.culled) + " bent=" + (staged == null ? -1 : staged.bent)
                    + " offPath=" + (staged == null ? -1 : staged.offPath)
                    + " zoom=" + in.zoom + " size=" + in.width + "x" + in.height + " quietSince=" + stagesQuiet
                    + (staged == null ? "" : " DBG/labels drops(zoom,tile,look,box,overlap,hidden)="
                            + java.util.Arrays.toString(staged.dbgRoadDrops) + " sample[" + staged.dbgRoadSample + "]")
                    + (failure == null ? "" : " failed=" + failure));
            stagesQuiet = 0;
        } catch (RuntimeException logError) {
            android.util.Log.w("LabelStager", "labelStage log line failed", logError);   // never break staging for a log line
        }
    }

    private Staged stage(Input in, long started) {
        NativeGpuRenderer.Scene snapshot = in.scene;
        IosLabelAppearance appearance = in.appearance;
        boolean iosAppearance = snapshot.appleColors;
        float zoom = in.zoom;
        projector.begin(snapshot, in.width, in.height);
        HashSet<String> wanted = new HashSet<>();
        ArrayList<Entry> entries = new ArrayList<>();
        for (NativeGpuRenderer.Tile tile : in.tiles)
            for (NativeMapGeometry.RoadLabel label : tile.geometry.labels) wanted.add(roadKey(roadLook(appearance, label, zoom, iosAppearance), label));
        // Building numbers (type 190) only count from their minimum zoom in Map mode with the iOS appearance ON,
        // and only those on screen (plus a margin) become candidates. Live key TESTAPP_NUMBER_MIN_ZOOM (default 18).
        ArrayList<PlaceCandidate> visibleNumbers = new ArrayList<>();
        boolean numbersOn = iosAppearance && snapshot.mode == NativeMapView.MODE_MAP;
        int numbersSeen = 0;
        float[] numberAnchor = new float[2];
        for (NativeGpuRenderer.Tile tile : in.tiles)
            for (NativeMapGeometry.PlaceLabel place : tile.geometry.places) {
                if (place.type == 190) {
                    if (!numbersOn || Math.max(place.minZoom, in.numberMinZoom) > zoom) continue;
                    numbersSeen++;
                    float down = 1f - place.y;
                    if (place.x < tile.left || place.x > tile.right || down < tile.top || down > tile.bottom
                            || !projector.project(tile, place.x, place.y, numberAnchor)
                            || numberAnchor[0] < -NUMBER_MARGIN_PX || numberAnchor[0] > in.width + NUMBER_MARGIN_PX
                            || numberAnchor[1] < -NUMBER_MARGIN_PX || numberAnchor[1] > in.height + NUMBER_MARGIN_PX) continue;
                    visibleNumbers.add(new PlaceCandidate(tile, place));
                }
                wanted.add(placeKey(placeLook(appearance, place, zoom, iosAppearance), place, iosAppearance));
            }
        occupied.reset(fill.getTextSize() * Math.max(1f, Math.max(in.textScale, in.placeScale)), in.width, in.height);
        float labelZoom = Math.max(0f, Math.round(zoom * 100f) * 0.01f);
        float[] anchor = projector.anchor;
        ArrayList<PlaceCandidate> placeCandidates = new ArrayList<>();
        com.iosmaps.rea.flyover.FlyoverRules rules = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        boolean numberFit = rules.dbl("TESTAPP_NUMBER_FIT", 1d) > 0d;
        float numberFitPad = (float) rules.dbl("TESTAPP_NUMBER_FIT_PAD_PX", 2d);
        float[] roomAnchor = new float[2];
        int numbersTooBig = 0;
        for (NativeGpuRenderer.Tile tile : in.tiles)
            for (NativeMapGeometry.PlaceLabel place : tile.geometry.places)
                if (place.type != 190 && place.minZoom <= labelZoom && labelZoom < place.maxZoom())
                    placeCandidates.add(new PlaceCandidate(tile, place));
        for (PlaceCandidate number : visibleNumbers)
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
                    || !projector.project(tile, place.x, place.y, anchor)) continue;
            IosLabelAppearance.Profile look = placeLook(appearance, place, zoom, iosAppearance);
            if (look.height <= 0f) continue;
            String text = placeText(place, iosAppearance), key = placeKey(look, place, iosAppearance);
            if (place.measuredLook != look) {   // measured once per appearance
                IosLabelAppearance.apply(placeFill, null, look);
                place.measuredWidth = placeFill.measureText(text); place.measuredSize = placeFill.getTextSize();
                place.measuredLook = look;
            }
            float labelScale = in.placeScale * look.height / 10f;
            float boxWidth = place.measuredWidth * Math.max(1f, labelScale);
            float boxHeight = place.measuredSize * Math.max(1f, labelScale);
            float l = anchor[0] - boxWidth / 2 - 3, t = anchor[1] - boxHeight / 2 - 3;
            float r = anchor[0] + boxWidth / 2 + 3, b = anchor[1] + boxHeight / 2 + 3;
            if (r < 0 || l > in.width || b < 0 || t > in.height) continue;
            // A building number shows only once its text fits inside its building (user 2026-12-05): the text box's
            // half diagonal plus a small margin must be within the anchor's distance to the nearest wall, measured on
            // screen at this zoom. Live keys TESTAPP_NUMBER_FIT (1 on, 0 off) and TESTAPP_NUMBER_FIT_PAD_PX (2).
            if (place.type == 190 && place.room >= 0f && numberFit) {
                if (place.room == 0f || !projector.project(tile, place.x + place.room, place.y, roomAnchor)) { numbersTooBig++; continue; }
                float roomPx = (float) Math.hypot(roomAnchor[0] - anchor[0], roomAnchor[1] - anchor[1]);
                if (Math.hypot(boxWidth / 2, boxHeight / 2) + numberFitPad > roomPx) { numbersTooBig++; continue; }
            }
            if (occupied.intersects(l, t, r, b)) continue;
            if (in.hidden.contains(key)) continue;   // last seen behind 3D geometry: takes no space (as before)
            occupied.insert(l, t, r, b);             // pending word keeps its space too (iOS collides on layout)
            entries.add(new Entry(false, tile.geometry, null, place, key, text, look, labelScale, null));
        }
        int culled = 0, bent = 0, offPath = 0;
        int[] dbgDrops = new int[6];   // DBG/labels
        String dbgSample = "";         // DBG/labels
        for (NativeGpuRenderer.Tile tile : in.tiles) {
            for (NativeMapGeometry.RoadLabel label : tile.geometry.labels) {
                if (dbgSample.isEmpty()) dbgSample = "minZoom=" + label.minZoom + " maxZoom=" + label.maxZoom + " labelZoom=" + labelZoom
                        + " x=" + label.x + " y=" + label.y + " tileLTRB=" + tile.left + "," + tile.top + "," + tile.right + "," + tile.bottom
                        + " span=" + tile.span + " lookH=" + roadLook(appearance, label, zoom, iosAppearance).height;   // DBG/labels
                if (!(label.minZoom <= labelZoom && labelZoom < label.maxZoom)) { dbgDrops[0]++; continue; }
                float down = 1f - label.y; // coverage clips are Y-down; decoded road coordinates are Y-up
                if (label.x < tile.left || label.x > tile.right || down < tile.top || down > tile.bottom) { dbgDrops[1]++; continue; }
                IosLabelAppearance.Profile look = roadLook(appearance, label, zoom, iosAppearance);
                if (look.height <= 0f) { dbgDrops[2]++; continue; }
                IosLabelAppearance.apply(fill, null, look);
                String key = roadKey(look, label);
                float labelScale = in.textScale * look.height / 10f;
                float[] cut = cuts(key, label.text);
                // Exact early skip: a word whose anchor is farther off screen than its full length + text height
                // can never produce an on-screen box.
                float reach = (cut[cut.length - 1] + fill.getTextSize()) * Math.max(1f, labelScale) + 4f;
                if (!projector.projectWorld(tile.x + label.x * tile.span, tile.y + tile.span - label.y * tile.span, anchor)
                        || anchor[0] < -reach || anchor[0] > in.width + reach || anchor[1] < -reach || anchor[1] > in.height + reach) {
                    culled++;
                    continue;
                }
                int placed = projector.place(tile.x, tile.y, tile.span, label, cut, labelScale, false, in.bendShort, in.bendLong);
                if (placed != RoadLabelPath.OK) {
                    if (placed == RoadLabelPath.BENT) bent++; else offPath++;
                    continue;
                }
                // Collision footprint: union of every letter box (never smaller than the 13sp raster).
                RoadLabelPath layout = projector.layout;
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
                float l = left - 3, t = top - 3, r = right + 3, b = bottom + 3;
                if (r < 0 || l > in.width || b < 0 || t > in.height) { dbgDrops[3]++; continue; }
                if (occupied.intersects(l, t, r, b)) { dbgDrops[4]++; continue; }
                if (in.hidden.contains(key)) { dbgDrops[5]++; continue; }
                occupied.insert(l, t, r, b);
                entries.add(new Entry(true, tile.geometry, label, null, key, label.text, look, labelScale, cut));
            }
        }
        Staged result = new Staged(entries, wanted, culled, bent, offPath, numbersSeen, visibleNumbers.size(),
                System.nanoTime() - started);
        result.numbersTooBig = numbersTooBig;
        result.dbgRoadDrops = dbgDrops; result.dbgRoadSample = dbgSample;   // DBG/labels
        return result;
    }

    // Per-letter advances of the exact word raster, merged so zero-width code units stay with their base letter.
    // Worker thread, after Appearance.apply on its own `fill`. cuts[0]=0, cuts[n]=measureText(text).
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

    private IosLabelAppearance.Profile roadLook(IosLabelAppearance appearance, NativeMapGeometry.RoadLabel label,
                                                float zoom, boolean enabled) {
        return enabled ? appearance.road(label, zoom) : legacyRoad;
    }

    private IosLabelAppearance.Profile placeLook(IosLabelAppearance appearance, NativeMapGeometry.PlaceLabel place,
                                                 float zoom, boolean enabled) {
        return enabled ? appearance.place(place, zoom) : legacyPlace;
    }

    // Raster/fade keys without rebuilding strings each staging. Worker-thread-only label caches.
    private static String placeKey(IosLabelAppearance.Profile look, NativeMapGeometry.PlaceLabel place, boolean enabled) {
        if (place.cachedLook != look) { place.cachedKey = look.key(placeText(place, enabled), true); place.cachedLook = look; }
        return place.cachedKey;
    }

    private static String roadKey(IosLabelAppearance.Profile look, NativeMapGeometry.RoadLabel label) {
        if (label.cachedLook != look) { label.cachedKey = look.key(label.text, false); label.cachedLook = look; }
        return label.cachedKey;
    }

    static String placeText(NativeMapGeometry.PlaceLabel place, boolean enabled) {
        return enabled ? IosLabelAppearance.placeText(place) : place.text.toUpperCase(java.util.Locale.ROOT);
    }

    private static final class PlaceCandidate {
        final NativeGpuRenderer.Tile tile;
        final NativeMapGeometry.PlaceLabel label;
        PlaceCandidate(NativeGpuRenderer.Tile tile, NativeMapGeometry.PlaceLabel label) { this.tile = tile; this.label = label; }
    }
}
