package com.iosmaps.renderer.demo;

import android.opengl.GLSurfaceView;
import java.util.IdentityHashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.function.Consumer;
import javax.microedition.khronos.egl.EGL10;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.egl.EGLDisplay;
import javax.microedition.khronos.opengles.GL10;

/** Purpose: submit retained tile buffers while camera/style changes remain uniforms.
 * Invocation: NativeMapView publishes immutable latest-only scenes; GLSurfaceView
 * invokes callbacks on its GL thread, never the main/network threads.
 * Contract: GPU LRU mirrors TileStore's 32-tile residency policy, pinning current
 * coverage even when larger. No queued historical camera frames, per-pan geometry
 * rebuilding. Existing retained geometry and upload budgets stay intact.
 * Visual: native map with switchable Apple/current polygon, water and road colors.
 * Verification: native owner host checks and Java parse; APK/Redroid pending.
 */
final class NativeGpuRenderer implements GLSurfaceView.Renderer {
    static final class Tile {
        final NativeMapGeometry geometry;
        final double x, y, span;
        final float left, top, right, bottom;
        Tile(NativeMapGeometry g, double x, double y, double span, float l, float t, float r, float b) {
            geometry = g; this.x = x; this.y = y; this.span = span;
            left = l; top = t; right = r; bottom = b;
        }
    }
    static final class Scene {
        final Tile[] tiles;
        final double x, y, unit;
        final float density;
        final float pitch;        // camera pitch, radians (0 = flat top-down), applied by begin() (Claude 2026-12-01)
        final int mode;           // NativeMapView.MODE_MAP / MODE_3D / MODE_FLYOVER (Claude 5zer 2026-12-02)
        final float bearing;      // camera bearing, radians (two-finger twist; Claude 5zer 2026-12-02)
        // Purpose: keep the palette choice coherent with the camera/coverage in this GL snapshot.
        // Invocation: NativeMapView.publishFrame after a palette tap or ordinary camera change.
        // Contract: immutable UI-to-GL value; no preference or View access on the GL thread.
        // Visual: selected polygon, water, road and surface colors; geometry is retained.
        // Verification: source/Java parsing; device pixels remain UNVERIFIED.
        final boolean appleColors;
        final SatelliteTiles.Placement[] satelliteTiles;
        Scene(Tile[] tiles, double x, double y, double unit, float density, float pitch, int mode, float bearing,
                boolean appleColors, SatelliteTiles.Placement[] satelliteTiles) {
            this.tiles = tiles; this.x = x; this.y = y; this.unit = unit; this.density = density;
            this.pitch = pitch; this.mode = mode; this.bearing = bearing; this.appleColors = appleColors;
            this.satelliteTiles = satelliteTiles;
        }
    }
    private static final class Cached {
        // GPU IDs have no strong references to decoded tile/path arrays after TileStore releases them.
        final LongLongMap paths = new LongLongMap();   // TilePath.gpuId -> GPU id, no boxing per draw
        long frame;
        long bytes;         // vertex+index bytes this tile holds on the GPU (cache budget)
        boolean uploaded;   // every path of this tile has been sent to the GPU once
        long buildingsId;   // retained 3D building mesh (0 = none / not uploaded yet)
        long terrainBuildingsId; // float source-Z mesh; legacy MAP mesh is separate
        long[] buildingMaterials;
        float[] buildingFactors; // presence + exact native float RGBA, five scalars per material
        float[] buildingSsao; // independently resolved key35, absent -> 1
        long[] detailedIds;  // float source surfaces; same upload budget and LRU as other geometry
        TreeAssets.GroundMaterial[] detailedMaterials;
        TreeAssets.MaterialHandle[] detailedBindings, buildingBindings;
        boolean uploaded3d;
        long diagnosticReadyFrame;
        long[] treeInstanceIds;   // iOS trees: one retained instance buffer per (model, material map) group, null = not uploaded
        BuildingFootprints footprints;   // flat-map fill/outline taken from the geometry once built (Java arrays freed after upload)
        boolean footprintsUploaded;
        boolean drawFootprints;   // set by prepare(): this frame's draw includes the building fill/outline
        IosRoadStyles orderStyles;
        float orderZoom = Float.NaN;
        int[] polygons, roads, surfaces, detailed;

        // Purpose: reuse style-sorted index arrays across camera-only redraws.
        // Invocation: resident Apple-color tile before draw; exact zoom/style identity invalidates.
        // Contract: stable original tie order, primitive indices only; never retain tile/path arrays.
        // Visual: identical draw order and zoom-dependent styles. Verification: host stable-sort check.
        void prepareOrder(NativeMapGeometry g, IosRoadStyles styles, float z) {
            if (orderStyles == styles && Float.floatToIntBits(orderZoom) == Float.floatToIntBits(z)) return;
            polygons = TileDrawOrder.sorted(g.polygons.length, i -> styles.appleOrder(g.polygons[i].style, g.polygons[i].variant, z));
            roads = TileDrawOrder.sorted(g.roads.length, i -> styles.appleOrder(g.roads[i].style, g.roads[i].variant, z));
            surfaces = TileDrawOrder.sorted(g.surfaces.length, i -> styles.appleOrder(g.surfaces[i].style, g.surfaces[i].variant, z));
            detailed = null; // 3D sorting is lazy; MAP never prepares the new resources.
            orderStyles = styles; orderZoom = z;
        }
    }
    // Upload budget (Claude 2026-12-01 perf): phone trace showed 40-144 ms frames exactly when several new tiles
    // (avg 1.3 MB, up to 5.4 MB of vertices) were first drawn in one frame. A frame now uploads new tiles only
    // until ~2 MB is spent; the rest draw on the next frames (requestRender), so panning keeps moving.
    private long uploadedThisFrame;
    private int deferredThisFrame;
    private volatile Runnable renderAgain;
    // Purpose/invocation: share on-demand wakeups with completed CPU word preparation.
    // Contract: requestRender only; GL remains on its owner thread. Existing caller reviewed.
    void setRenderAgain(Runnable value) { renderAgain = value; roadLabels.setRenderAgain(value); TreeAssets.INSTANCE.setRenderAgain(value); }
    private volatile Scene scene;
    // GL-thread depth revision includes upload-only redraws with the same immutable Scene.
    private final float[] labelCamera = new float[16];
    private long depthVersion;
    private long[] lastLiveIds;
    private float[] lastLiveParams;
    private int lastLiveCount;
    private boolean liveDepthDrawn;
    private final Consumer<String> failure;
    /** GPU-resident tiles kept beyond the current scene (was 32; raised with the bigger TileStore cache
     *  so panning back does not re-upload; Claude 2026-12-01). */
    // GPU tile cache (Claude 2026-12-01; build-15 log: up to 12 tiles/s evicted at the 64-tile cap, then re-uploaded
    // when panning back). Now bounded by BYTES: 192 MB of vertex/index buffers (tiles are ~0.2-2.5 MB, so roughly
    // 100-250 tiles) plus a 256-tile hard cap. gpuMB is logged in the gl line.
    private static final int GPU_TILES = 256;
    private static final long GPU_BUDGET_BYTES = 192L << 20;
    private long gpuBytes;
    // Purpose: retain GPU buffers for pan-back without also pinning up to 192 MiB of Java geometry.
    // Invocation: GL thread renders Map/3D tiles, then evicts old buffers by GPU budget.
    // Contract: unique geometry/path IDs preserve identity; eviction and EGL reset still remove native buffers.
    // Verification: DropBox proved 256 MiB Java-heap OOM; Java parse/source checks only until an APK test is allowed.
    private final LinkedHashMap<Long, Cached> cache = new LinkedHashMap<>(GPU_TILES, 0.75f, true);
    private final float[] widths = new float[2];
    private long owner, frame;
    private int width, height;
    private boolean failed;
    // Purpose: one live terrain choice for the whole GL frame, including flat-copy
    // suppression and model bases. Invocation: MODE_3D + TESTAPP_TERRAIN (default 1).
    // Contract: toggle uses retained buffers; MAP and Flyover stay on their old paths.
    // Visual: raised ground and sections; 0 restores flat terrain/model placement.
    // Verification: host geometry/shader checks; no phone rendering claim.
    private boolean terrain;
    private float frameStyleQ;
    private boolean materialWaiting;
    // Purpose: aggregate shading admission/draw evidence without draw-loop strings.
    // Invocation: MODE_3D only; native diagnosticsEnd decides the single 1 Hz line.
    // Contract: observation never feeds readiness, colours, uniforms or frame wakeups.
    // Per-id strings occur only on first resolved use, with primitive ID lookup.
    // Verification: Java parse/JNI syntax and native byte/pixel baseline checks.
    private boolean shadeFrame;
    private final LongLongMap shadeMaterialIds = new LongLongMap();
    private long shadeConsidered,shadeDrawn,shadeSkipped,shadePending,shadeFailed,shadeTexturePending,shadeHeld,shadeZero,shadeCulled,shadeMissing;
    private long shadeRibbons,shadeRibbonSkipped,shadeCrosswalks,shadeFlatDrawn,shadeFlatSuppressed;
    private long shadeDisabled,shadeBindingPending;
    private double shadeQ,shadeC;
    private long shadeLabelsBefore,shadeLabelTrianglesBefore;
    private void shadeMaterial(long id,TreeAssets.GroundMaterial m,float zoom,boolean uvUnavailable,String upload) {
        if(!shadeFrame || shadeMaterialIds.containsKey(id))return;
        shadeMaterialIds.put(id,1);
        DiagLog.log("DBG/shade3d material id="+Long.toUnsignedString(id)+" zoom="+zoom
                +" factorRGBA="+java.util.Arrays.toString(m.factor)+" key27="+((m.diagnosticPresence&1)!=0)
                +" key26="+((m.diagnosticPresence&2)!=0)+" key8="+((m.diagnosticPresence&4)!=0)
                +" textureBytes="+m.diagnosticTextureBytes+" rgbaBytes="+(m.pixels==null?0:m.pixels.length)
                +" textureGL="+upload+" UV-unavailable="+uvUnavailable);
    }
    private void shadeFinish() {
        if(!shadeFrame)return;
        diagnosticsStage(owner,15,true);
        String report=diagnosticsEnd(owner,roadLabels.diagnosticDrawCount()-shadeLabelsBefore,
                roadLabels.diagnosticTriangles-shadeLabelTrianglesBefore,roadLabels.diagnosticGlErrors);
        if(report==null)return;
        DiagLog.log(report+" Q="+shadeQ+" C="+shadeC
                +" ground={considered:"+shadeConsidered+",drawn:"+shadeDrawn+",skipped:"+shadeSkipped
                +",materialPending:"+shadePending+",materialFailed:"+shadeFailed+",texturePending:"+shadeTexturePending
                +",readinessHeld:"+shadeHeld+",zeroAlpha:"+shadeZero+",culled:"+shadeCulled+",missingGpu:"+shadeMissing+"}"
                +" disabledOrNoStyle="+shadeDisabled+" factorBindingPending="+shadeBindingPending
                +" ribbons={drawn:"+shadeRibbons+",skipped:"+shadeRibbonSkipped+"} crosswalks="+shadeCrosswalks
                +" flatSTYL={submitted:"+shadeFlatDrawn+",suppressed:"+shadeFlatSuppressed+"}"
                +" countScope=interval;admissionReasons=once_per_tile_frame;drawCounts=receiver_submissions;culled=CPU_only;polygon/water/roadBase=retained");
        shadeConsidered=shadeDrawn=shadeSkipped=shadePending=shadeFailed=shadeTexturePending=shadeHeld=shadeZero=shadeCulled=shadeMissing=0;
        shadeRibbons=shadeRibbonSkipped=shadeCrosswalks=shadeFlatDrawn=shadeFlatSuppressed=0;
        shadeDisabled=shadeBindingPending=0;
    }
    private boolean optionalTerrainUnavailable, optionalBuildingsUnavailable;
    private boolean optionalSsaoUnavailable,optionalShadowsUnavailable;
    private final IdentityHashMap<NativeMapGeometry, Boolean> buildingPassSeen = new IdentityHashMap<>();

    private final MapRoadLabels roadLabels;
    NativeGpuRenderer(android.content.Context context, Consumer<String> failure) {
        this.failure = failure;
        roadLabels = new MapRoadLabels(context);
    }
    void submit(Scene value) { scene = value; }
    private volatile SatelliteTiles satellite;
    /** Purpose/Invocation: attach UI-created raster owner. Contract: GL resources stay on GL;
     * immutable scene carries placements. Verification: caller review. */
    void setSatellite(SatelliteTiles value) { satellite = value; }

    // Purpose: create a fresh context owner and forget only genuinely lost GL names.
    // Invocation: platform onSurfaceCreated (new EGL context), including resume.
    // Contract: previous context is already lost; false destruction makes no GL calls.
    // Failure is visible in the host's existing status label, with no silent fallback.
    // Verification: AOSP lifecycle source reviewed; Android lifecycle test pending.
    @Override public void onSurfaceCreated(GL10 gl, EGLConfig config) {
        abandon(); failed = false;optionalTerrainUnavailable=optionalBuildingsUnavailable=false;
        optionalSsaoUnavailable=optionalShadowsUnavailable=false;
        try { System.loadLibrary("iosmaps_renderer"); owner = create(); }
        catch (RuntimeException | UnsatisfiedLinkError error) { fail(error); }
    }
    @Override public void onSurfaceChanged(GL10 gl, int w, int h) {
        width = w; height = h;
        if (!benchDone && owner != 0 && !failed) {   // DEBUG: once per process, measures this phone's GPU upload speed
            benchDone = true;
            try {
                for (int size : new int[] {256 << 10, 1 << 20, 2 << 20, 4 << 20, 8 << 20})
                    for (int rep = 0; rep < 3; rep++) {
                        long[] r = bench(size);
                        DiagLog.log(String.format(java.util.Locale.US, "gpubench bytes=%d bufferDataMs=%.2f finishMs=%.2f",
                                size, r[0] / 1e6, r[1] / 1e6));
                    }
            } catch (RuntimeException error) { DiagLog.log("gpubench failed " + error); }
        }
    }
    private static boolean benchDone;

    // Purpose: render the latest scene using resident immutable resources.
    // Invocation: on-demand GL callback after gesture, resize, tile/style arrival.
    // Contract: draw all current coverage before LRU eviction; no GL access from UI.
    // Visual: parent clips stay while detail loads, with the original Y-up mapping.
    // Verification: host submission/translation tests; device frame timing pending.
    @Override public void onDrawFrame(GL10 gl) {
        if (failed || owner == 0 || width <= 0 || height <= 0) return;
        try {
            long started = System.nanoTime();
            Scene value = scene;
            shadeFrame=value!=null && value.mode==NativeMapView.MODE_3D;
            diagnosticsBegin(owner,shadeFrame);
            shadeLabelsBefore=roadLabels.diagnosticDrawCount();shadeLabelTrianglesBefore=roadLabels.diagnosticTriangles;
            roadLabels.diagnosticGlErrors=0;
            liveDepthDrawn = false;
            setPitch(owner, value == null ? 0f : value.pitch);   // camera pitch for this frame (begin builds the camera)
            setBearing(owner, value == null ? 0f : value.bearing);
            begin(owner, width, height);
            if (value == null) return;
            // Purpose: pure satellite bypasses every vector, label, tree and fade path (iOS mode 3).
            // Invocation: GL frame. Contract: reuse native camera; Activity overlays remain above GL.
            // Visual: immediate opaque raster quads/gray gaps. Verification: source-only, UI unbuilt.
            SatelliteTiles raster = satellite;
            if (value.mode == NativeMapView.MODE_SATELLITE) {
                if (live != null && live.hasGpuTiles()) live.glReleaseAll(liveGl);
                copyCamera(owner, labelCamera);
                if (raster != null) raster.draw(value, labelCamera);
                return;
            }
            terrain = value.mode == NativeMapView.MODE_3D
                    && !optionalTerrainUnavailable && com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TERRAIN", 1d) > 0d;
            if(value.mode==NativeMapView.MODE_3D) {
                com.iosmaps.rea.flyover.FlyoverRules r=com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
                double range=IosSceneLighting.cameraRange(height,Math.toRadians(BUILDING_FOV_DEG),4096*value.unit);
                frameStyleQ=(float)IosSceneLighting.cameraQ(range,Math.toRadians(BUILDING_FOV_DEG),width,height,
                        r.dbl("TESTAPP_STYLE_RENDER_SCALE",1),r.dbl("TESTAPP_STYLE_REFERENCE_WIDTH",512));
            }
            materialWaiting=false;
            frame++;
            IosRoadStyles styles = IosRoadStyles.loaded();
            float z = (float) (Math.log(16.0 * value.unit / value.density) / Math.log(2));
            uploadedThisFrame = 0; deferredThisFrame = 0; freshNanosFrame = residentNanosFrame = freshTilesFrame = 0;
            uploadNanosFrame = stencilNanosFrame = directNanosFrame = 0; uploadPiecesFrame = 0; treeNanosFrame = 0;
            value = holdOrSwitch(value);
            // No-flash hand-over (Claude 2026-12-01, user: "noticeable flash when it switches from one tile to the next";
            // build-11 log: 125 tile-frames where a chosen tile was still uploading and drew NOTHING -> bare land).
            // Like Apple's pending scene, keep showing what was on screen there until the new tile is GPU-ready:
            // a tile that can't draw yet is replaced by last frame's drawn tiles, clipped to its area.
            // Tile cross-fade (on by default, live key TESTAPP_TILE_FADE_MS). Pass 1 draws fading tiles opaque
            // into the offscreen layer; pass 2 below shows their predecessors; pass 3 blends the layer over them.
            long now = System.nanoTime();
            // Tile fade-in ON by default again (user 2026-12-03 "make tiles fade in"; builds 9-10 user liked it, felt no lag).
            // Live key TESTAPP_TILE_FADE_MS (default 300 ms, 0 = off) via the existing rules reader: no rebuild to tune/disable.
            double fadeMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TILE_FADE_MS", 300d);
            boolean tileFade = Double.isFinite(fadeMs) && fadeMs > 0d;
            fadeNs = tileFade ? (long) (Math.min(fadeMs, 5000d) * 1_000_000d) : FADE_NS;
            if (!tileFade) fades.clear();
            java.util.ArrayList<Tile> fading = tileFade ? classifyFades(value, now) : NO_TILES;
            if (!fading.isEmpty()) {
                beginLayer(owner, width, height);
                for (Tile tile : fading) {
                    Fade f = fades.get(tile.geometry);
                    float gUnit = (float) (value.unit * tile.span);
                    float gx = (float) ((tile.x - value.x) * value.unit + width / 2.0);
                    float gy = (float) ((tile.y + tile.span - value.y) * value.unit + height / 2.0);
                    // the tile's own ground (same land colour as begin()'s clear), so the layer is opaque only here
                    groundTile(owner, gx, gy, gUnit, tile.left, 1 - tile.bottom, tile.right, 1 - tile.top, 0xfff9f5ed);
                    if (render(tile, value, styles, z)) { if (f.start < 0) f.start = now; }
                    else f.start = -1;
                }
                endLayer(owner);
                begin(owner, width, height);
            }
            java.util.ArrayList<Tile> drawn = new java.util.ArrayList<>(value.tiles.length);
            for (Tile tile : value.tiles) {
                Fade fade = fading.isEmpty() ? null : fades.get(tile.geometry);
                if (fade != null) {
                    for (Tile under : fade.under) { if (render(under, value, styles, z)) drawn.add(under); else perfFadeUnderMiss++; }
                    continue;
                }
                if (render(tile, value, styles, z)) { drawn.add(tile); continue; }
                perfHeld++;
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
                    if (render(held, value, styles, z)) drawn.add(held);
                }
            }
            // Purpose: keep Map flat, draw iOS style-73 raised buildings only in 3D, and keep Flyover separate.
            // Invocation: every GL frame after the flat map tiles, using the button-selected scene mode.
            // Contract: leaving Flyover releases its GPU tiles; the 3D pass ends by restoring depth state.
            // Visual: MAP has no raised buildings; 3D has vector buildings; FLYOVER has photo-3D.
            // Verification: mode source/log and Java parse; updated phone UI remains unbuilt and untested.
            LiveFlyover live = this.live;
            boolean liveAgain = false;
            if (value.mode == NativeMapView.MODE_FLYOVER && live != null) {
                liveAgain = live.glFrame(new LiveFlyover.Cam(value.x, value.y, value.unit, value.pitch, value.bearing, width, height), liveGl);
            } else {
                if (live != null && live.hasGpuTiles()) live.glReleaseAll(liveGl);
                if (value.mode == NativeMapView.MODE_3D) {
                    diagnosticsStage(owner,4,true);
                    drawSsaoPass(value, drawn, frameStyleQ);
                    diagnosticsStage(owner,2,true);
                    drawShadowPass(value, drawn, frameStyleQ);
                    diagnosticsStage(owner,10,true);
                    drawDetailedPass(value, drawn);
                    diagnosticsStage(owner,12,true);
                    drawBuildingPass(value, drawn);
                    diagnosticsStage(owner,15,true);
                    String optionalReport=takeMaterialReport(owner);
                    if(optionalReport!=null)DiagLog.log("optional 3D effect: "+optionalReport);
                }
            }
            boolean animating = false;
            // What the user actually sees this frame: drawn/held tiles plus every fade already composited.
            java.util.ArrayList<Tile> shown = new java.util.ArrayList<>(drawn);
            for (Tile tile : fading) {
                Fade f = fades.get(tile.geometry);
                if (f == null) continue;
                if (f.start < 0) { animating = true; continue; }
                shown.add(tile);
                float t = Math.min(1f, (now - f.start) / (float) fadeNs);
                float unit = (float) (value.unit * tile.span);
                float tx = (float) ((tile.x - value.x) * value.unit + width / 2.0);
                float ty = (float) ((tile.y + tile.span - value.y) * value.unit + height / 2.0);
                // native side projects the tile through the camera (bearing/pitch) and blends only pixels it painted
                composite(owner, FADE_EASE.getInterpolation(t), tx, ty, unit, tile.left, 1 - tile.bottom, tile.right, 1 - tile.top);
                if (t >= 1f) fades.remove(tile.geometry); else animating = true;
            }
            // Flash fix (user 2026-12-04 "a tile flash sometimes"): a new tile used to fade in over the previous SCENE
            // list, which can name tiles that were never drawn (still uploading / waiting for buildings). If those
            // could not draw either, that area showed only background for the fade -> a flash. Fades now start from
            // what was actually on screen. Live key TESTAPP_FADE_FROM_DRAWN (1 default, 0 = old scene-list behaviour).
            boolean fromDrawn = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_FADE_FROM_DRAWN", 1d) > 0d;
            if (tileFade) rememberFrame(value, fromDrawn ? shown : java.util.Arrays.asList(value.tiles)); else prevTiles = null;
            lastDrawn = drawn;
            // Purpose: keep road names attached to the map frame actually being presented.
            // Invocation: final drawing pass, after map/building/Flyover/fade composition.
            // Contract: use this exact camera and drawn/held tiles; no later native draw before swap.
            // Native begin() resets the label pass's GL state before the next map frame.
            // Visual: unchanged text styling follows the same pan/zoom/pitch/bearing as its road.
            // Verification: source ordering/projection checks; device frame synchronization pending.
            // Probes consume retained mesh depth before label composition. Upload completion can
            // change depth without a new Scene; an empty live draw also invalidates old results.
            if (uploadPiecesFrame > 0) depthVersion++;
            if (!liveDepthDrawn && lastLiveCount != 0) {
                lastLiveCount = 0; lastLiveIds = null; lastLiveParams = null; depthVersion++;
            }
            copyCamera(owner, labelCamera);
            // Purpose: isolate the final label pass from existing geometry/upload timings.
            // Invocation: same GL frame. Contract: balanced platform trace; wall time, not GPU completion;
            // no extra frames or changes to label admission. Verification: source-only, phone untested.
            long labelsStarted = System.nanoTime();
            if(shadeFrame)diagnosticsStage(owner,14,true);
            boolean labelsAgain;
            android.os.Trace.beginSection("map.labels.draw");
            try { labelsAgain = roadLabels.draw(value, drawn, width, height, z, labelCamera, depthVersion); }
            finally {
                android.os.Trace.endSection();
                long labelsSpent = System.nanoTime() - labelsStarted;
                if(shadeFrame)diagnosticsStage(owner,15,true);
                perfLabelNanos += labelsSpent; perfLabelMax = Math.max(perfLabelMax, labelsSpent);
            }
            if (labelsAgain) perfLabelAgain++;
            perf(started, value.tiles.length);
            Runnable again = renderAgain;
            if ((deferredThisFrame > 0 || animating || liveAgain || labelsAgain) && again != null) again.run();
            Iterator<Map.Entry<Long, Cached>> entries = cache.entrySet().iterator();
            while ((cache.size() > GPU_TILES || gpuBytes + materialTextureBytes(owner) > GPU_BUDGET_BYTES) && entries.hasNext()) {
                Cached item = entries.next().getValue();
                if (item.frame == frame) continue;
                item.paths.forEachValue(id -> remove(owner, id));
                if (item.buildingsId != 0) remove(owner, item.buildingsId);
                if (item.terrainBuildingsId != 0) remove(owner, item.terrainBuildingsId);
                if (item.detailedIds != null) for (long id : item.detailedIds) if (id != 0) remove(owner, id);
                if (item.treeInstanceIds != null) for (long id : item.treeInstanceIds) remove(owner, id);
                gpuBytes -= item.bytes;
                releaseMaterials(item);
                entries.remove(); perfEvicted++;
            }
        } catch (RuntimeException error) { fail(error); }
        finally { shadeFinish(); }
    }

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
    private java.util.List<Tile> lastDrawn = java.util.Collections.emptyList();
    /** Tile cross-fade: parked 2026-12-01 (build-10 log 10-20 ms, worst 107.6 ms per fading frame), user liked it and
     *  felt no lag; re-enabled 2026-12-03 on request, live key TESTAPP_TILE_FADE_MS (0 = off). */
    private long fadeNs = 300_000_000L;
    private static final java.util.ArrayList<Tile> NO_TILES = new java.util.ArrayList<>(0);
    private static final long FADE_NS = 300_000_000L;
    private static final android.view.animation.PathInterpolator FADE_EASE =
            new android.view.animation.PathInterpolator(0f, 0f, 0.25f, 1f);
    private static final class Fade {
        long start = -1; final java.util.List<Tile> under;
        Fade(java.util.List<Tile> under) { this.under = under; }
    }
    private final IdentityHashMap<NativeMapGeometry, Fade> fades = new IdentityHashMap<>();
    private java.util.List<Tile> prevTiles;
    private final IdentityHashMap<NativeMapGeometry, Boolean> prevGeometries = new IdentityHashMap<>();
    private double prevX0, prevY0, prevX1, prevY1;
    private java.util.ArrayList<Tile> classifyFades(Scene s, long now) {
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
    private static double overlap(double ax0, double ay0, double ax1, double ay1, double bx0, double by0, double bx1, double by1) {
        double w = Math.min(ax1, bx1) - Math.max(ax0, bx0), h = Math.min(ay1, by1) - Math.max(ay0, by0);
        return w > 0 && h > 0 ? w * h : 0;
    }
    private void rememberFrame(Scene s, java.util.List<Tile> visible) {
        prevTiles = visible; prevGeometries.clear();
        for (Tile t : visible) prevGeometries.put(t.geometry, Boolean.TRUE);
        double hw = width / 2.0 / s.unit, hh = height / 2.0 / s.unit;
        prevX0 = s.x - hw; prevX1 = s.x + hw; prevY0 = s.y - hh; prevY1 = s.y + hh;
    }
    private long perfHeld, perfFadeUnderMiss, perfHoldFrames, perfHoldSwitches, perfHoldTimeouts, perfHoldNoCover;

    // Whole-view switch (iOS md::PendingSceneLogic, user 2026-12-04 "switches to the new view all at once"): every tile
    // of the incoming view is prepared first (uploads within the frame budget, buildings ready) without being drawn.
    // While any is not ready, the last COMPLETE view keeps being drawn with the new camera; when all are ready the
    // whole view switches at once (the tile fade then runs from what was on screen). The hold is only used while the
    // complete view fully covers the area still loading - otherwise its edge would be blank - and at most
    // TESTAPP_SCENE_HOLD_MS (live key, default 1500, 0 = off); past that, the per-tile hold below takes over.
    private Tile[] complete;
    private long holdSince;
    private Scene holdOrSwitch(Scene incoming) {
        double holdMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_SCENE_HOLD_MS", 1500d);
        java.util.ArrayList<Tile> waiting = new java.util.ArrayList<>();
        for (Tile t : incoming.tiles) if (!prepare(t, incoming)) waiting.add(t);
        if (waiting.isEmpty()) {
            if (holdSince != 0) perfHoldSwitches++;
            complete = incoming.tiles; holdSince = 0;
            return incoming;
        }
        long now = System.nanoTime();
        if (holdSince == 0) holdSince = now;
        boolean expired = incoming.mode!=NativeMapView.MODE_3D && (!(holdMs > 0d) || now - holdSince > (long) (holdMs * 1_000_000d));
        if (expired) { if (holdMs > 0d && complete != null) perfHoldTimeouts++; complete = null; return incoming; }
        if (complete == null) return incoming;
        // Partial cover (user 2026-12-04: outlines "swipe across the screen", phone log a9555e3: holdNoCover 7-20/s,
        // holdTimeouts 0): one new tile reaching past the old view used to drop the hold for the WHOLE screen, so every
        // tile then appeared on its own. Now the part the old view covers keeps holding and switches together; only
        // new tiles outside it (nothing else to show there) are drawn as they become ready, under the old view.
        if (!covers(complete, waiting)) perfHoldNoCover++;
        for (Tile t : complete) if (!prepare(t, incoming)) return incoming;   // complete view must still be drawable
        perfHoldFrames++;
        if(shadeFrame)for(int i=0;i<waiting.size();i++)shadeHeld+=waiting.get(i).geometry.detailed.length;
        if(!materialWaiting)deferredThisFrame++; // worker completion/retry wakes a material-only hold
        // Ready incoming tiles that reach past the complete view (pan edges) are drawn first, under it, so the held
        // frame never shows bare background where the new view already has a drawable tile.
        java.util.ArrayList<Tile> held = new java.util.ArrayList<>(complete.length + 4);
        java.util.List<Tile> completeList = java.util.Arrays.asList(complete);
        for (Tile t : incoming.tiles) if (!coveredBy(t, completeList)) held.add(t);   // ready or not: per-tile no-flash path
        java.util.Collections.addAll(held, complete);
        return new Scene(held.toArray(new Tile[0]), incoming.x, incoming.y, incoming.unit, incoming.density, incoming.pitch,
                incoming.mode, incoming.bearing, incoming.appleColors, incoming.satelliteTiles);
    }
    /** True when every waiting tile's area is covered by the union of the tiles in {@code view}.
     *  Fix 2026-12-04 (user video 01:47:41, 4.4-4.6 s, rotated pinch): the old test required {@code view} to fill its
     *  whole bounding rectangle. A rotated view's tile set is an L/staircase shape, never a full rectangle, so the
     *  whole-view hold was refused every time (log holdFrames=0) and each tile faded in on its own: a pale half-faded
     *  tile with a slanted (rotated) edge next to the old view. Now the exact union is tested (rectangle subtraction). */
    private static boolean covers(Tile[] view, java.util.List<Tile> waiting) {
        if (view.length == 0) return false;
        java.util.List<Tile> list = java.util.Arrays.asList(view);
        for (Tile t : waiting) if (!coveredBy(t, list)) return false;
        return true;
    }
    /** World-space area of {@code t} (its clip) lies inside the union of the clips of {@code view}. */
    private static boolean coveredBy(Tile t, java.util.List<Tile> view) {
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
    private boolean render(Tile tile, Scene s, IosRoadStyles styles, float z) {
        NativeMapGeometry g = tile.geometry;
        Cached before = cache.get(g.gpuId);
        boolean fresh = before == null || !before.uploaded;
        long tileStart = System.nanoTime();   // DEBUG perf: split frame time into first-draw (upload) vs resident tiles
        if (!prepare(tile, s)) return false;
        Cached item = cache.get(g.gpuId);
        BuildingFootprints footprints = item.drawFootprints ? item.footprints : null;
        drawPrepared(tile, s, styles, z, g, item, footprints);
        long spent = System.nanoTime() - tileStart;
        if (fresh) { freshNanosFrame += spent; freshTilesFrame++; } else residentNanosFrame += spent;
        return true;
    }

    /** Uploads (within the frame budget) and readies buildings for one tile without drawing it. True = drawable now.
     *  Used by render() and by the whole-view hold pre-pass (iOS PendingSceneLogic: prepare the new view off-screen). */
    private boolean prepare(Tile tile, Scene s) {
        int previous=shadeFrame?diagnosticsStage(owner,0,false):15;
        try { return prepareObserved(tile,s); }
        finally { if(shadeFrame)diagnosticsStage(owner,previous,false); }
    }
    // Purpose/invocation: unchanged preparation body under the diagnostic timer.
    // Contract: every existing return is preserved. Verification: parse/diff review.
    private boolean prepareObserved(Tile tile, Scene s) {
        NativeMapGeometry g = tile.geometry;
        Cached item = cache.get(g.gpuId);
        boolean fresh = item == null || !item.uploaded;
        if (item == null) { item = new Cached(); cache.put(g.gpuId, item); }
        item.frame = frame;
        // Codex #2 (Claude 2026-12-01): a new tile is sent to the GPU path by path, at most ~2 MB per frame across
        // all tiles, and drawn once every path is resident. Before, a whole tile (up to 5.4 MB) went up in one frame.
        if (fresh) {
            if (!uploadSome(item, g)) { deferredThisFrame++; return false; }
            item.uploaded = true;
        }
        // Buildings are part of the tile (user 2026-12-03: "the buildings layer is also async"): in Map mode with the
        // iOS look, a tile is not drawn until its building fill/outline is built and on the GPU. Until then the
        // caller keeps showing what was there (held tiles / tile fade), so tile and buildings appear together.
        // Footprints are still built off the tile-load path and their Java arrays freed after upload.
        BuildingFootprints footprints = null;
        IosBuildingAppearance buildingLook = IosBuildingAppearance.loaded();
        if (s.mode == NativeMapView.MODE_MAP && s.appleColors && buildingLook != null && g.buildings.length > 0) {
            // User 2026-12-03: layers appear together, never piecemeal, so by default a tile always waits for its
            // buildings (TESTAPP_FOOTPRINT_WAIT_MS 0 = wait; a positive value is an emergency limit, live key).
            double waitMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_FOOTPRINT_WAIT_MS", 0d);
            boolean mayWait = !(waitMs > 0d) || !g.footprintsOverdue(System.nanoTime(), (long) (waitMs * 1_000_000d));
            footprints = item.footprints;
            if (footprints == null) {
                footprints = g.takeFootprints();
                if (footprints == null && !g.footprintsFailed()) {
                    g.requestFootprints(renderAgain);
                    deferredThisFrame++;
                    if (mayWait) return false;
                }
                item.footprints = footprints;
            }
            if (footprints != null && !(upload(item, footprints.fill) && upload(item, footprints.outline))) {
                deferredThisFrame++;
                if (mayWait) return false;
                footprints = null;   // already waited long enough: draw the tile now, buildings next frame
            }
            if (footprints != null && !item.footprintsUploaded) {
                item.footprintsUploaded = true;
                footprints.fill.releasePacked(); footprints.outline.releasePacked();
            }
        }
        item.drawFootprints = footprints != null;
        // Purpose: admit complete 3D bindings before suppressing their flat copies.
        // Invocation: incoming and held scene preparation. Contract: MAP keeps its
        // old readiness; pending materials retain the preceding complete view and
        // use worker/retry wakeups. No network or decode occurs on the GL thread.
        // Verification: host readiness tests and unchanged MAP packed-byte checks.
        if(s.mode==NativeMapView.MODE_3D) {
            if(!item.uploaded3d) {
                if(!upload3d(item,g)){deferredThisFrame++;return false;}
                item.uploaded3d=true;
            }
            if(terrain && !prepareMaterials(item,g,s))return false;
        }
        return true;
    }

    private void drawPrepared(Tile tile, Scene s, IosRoadStyles styles, float z, NativeMapGeometry g, Cached item,
                              BuildingFootprints footprints) {
        float unit = (float) (s.unit * tile.span);
        float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
        float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
        if (s.appleColors && styles != null) item.prepareOrder(g, styles, z);
        // Purpose: replace only the same detailed source records in 3D, never roads
        // beneath a bridge. Contract: MAP/Flyover and older XY-only streams unchanged.
        // Visual: no duplicate flat bridge/paint. Verification: real-tile source checks.
        boolean detailed3d = terrain && g.detailed.length > 0;
        // Purpose: draw matched Apple landcover from full feature attrs before higher-order water.
        // Invocation: one resident tile in Apple-colors mode; current-colors mode omits these new fills.
        // Contract: reuse stable PID104 index order; paths and tile geometry remain immutable.
        // Visual: parks, sand and other native polygon colors use conditional PID92.
        // Verification: real-tile/STYL host comparison; Android pixels pending.
        if (s.appleColors && styles != null && g.polygons.length > 0) {
            for (int index : item.polygons) {
                NativeMapGeometry.PolygonGroup polygon = g.polygons[index];
                int color = styles.appleFill(polygon.style, polygon.variant, z);
                if ((color >>> 24) != 0) path(item, polygon.path, tile, tx, ty, unit, 0, color, 0, 0, 0, 0);
            }
        }
        // Purpose: sample Apple's WaterPolygon PID92 at the existing map zoom; off restores the exact old fill.
        // Invocation: each GL tile draw from the palette-bearing immutable Scene.
        // Contract: reuse the loaded style asset; before it loads, retain the previous water color.
        // Visual: Apple blue varies with zoom; Current colors keeps #A2DAF2.
        // Verification: real-tile/STYL host values; on-device frame remains UNVERIFIED.
        int waterColor = s.appleColors && styles != null ? styles.waterFill(z) : 0xffa2daf2;
        path(item, g.water, tile, tx, ty, unit, 0, waterColor, 0, 0, 0, 0);
        // Purpose: draw worker-packed iOS footprints through the retained TilePath engine.
        // Invocation: regular Map mode, after water and before roads; existing 3D/Flyover passes stay intact.
        // Contract: immutable palette and geometry only; no decoding or allocation on the GL thread.
        // Visual: pale building roof fills with a thin zoom-scaled outline. Device pixels pending.
        IosBuildingAppearance buildings = IosBuildingAppearance.loaded();
        // Footprints were made ready above (the tile is not drawn without them in Map mode + iOS look).
        if (footprints != null && buildings != null) {
            path(item, footprints.fill, tile, tx, ty, unit, 0, buildings.fill(z), 0, 0, 0, 0);
            path(item, footprints.outline, tile, tx, ty, unit,
                    buildings.width(z) * s.density / (2 * unit), buildings.outline(z), 0, 0, 0, 0);
        }
        if (styles != null) {
            // Apple mode uses native conditional color/order for each full road attribute set.
            // Current mode retains feature-group order and the prior base IRS2 color sampler.
            for (int pass = 0; pass < 2; pass++) for (int i = 0; i < g.roads.length; i++) {
                NativeMapGeometry.RoadGroup road = g.roads[s.appleColors ? item.roads[i] : i];
                // Purpose: use the existing group's worker-resolved widths in Apple appearance mode.
                // Invocation: both road casing/fill passes; other engines and lane units are unchanged.
                // Contract: no GL-thread matching/IO/allocation; Current colors keeps its prior base widths.
                // Verification: source/data checks; Actions compilation and real-screen checks are separate.
                if (!(s.appleColors ? styles.widths(road.style, road.variant, z, widths)
                        : styles.widths(road.style, z, widths))) continue;
                float w = pass == 0 ? widths[1] : widths[0];
                int color = s.appleColors
                        ? (pass == 0 ? styles.appleCasing(road.style, road.variant, z)
                                : styles.appleFill(road.style, road.variant, z))
                        : (pass == 0 ? styles.casing(road.style, z) : styles.fill(road.style, z));
                if (w > 0 && (color >>> 24) != 0) path(item, road.path, tile, tx, ty, unit,
                        w * s.density / (2 * unit), color, 0, 0, 0, 0);
            }
            for (int i = 0; i < g.surfaces.length; i++) {
                NativeMapGeometry.SurfaceGroup surface = g.surfaces[s.appleColors ? item.surfaces[i] : i];
                if (detailed3d) { if(shadeFrame)shadeFlatSuppressed++; continue; }
                int color = s.appleColors ? styles.appleFill(surface.style, surface.variant, z)
                        : styles.fill(surface.style, z);
                if ((color >>> 24) != 0) {
                    if(shadeFrame)shadeFlatDrawn++;
                    path(item, surface.path, tile, tx, ty, unit, 0, color, 0, 0, 0, 0);
                }
            }
            double yc = tile.y + tile.span / 2;
            double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * yc / 4096.0)));
            double metres = tile.span * 40075016.686 / 4096.0 * Math.cos(lat);
            for (NativeMapGeometry.LaneGroup lane : g.lanes) {
                if (detailed3d) { if(shadeFrame)shadeFlatSuppressed++; continue; }
                if (styles.widths(lane.style, z, widths)) {
                    if(shadeFrame)shadeFlatDrawn++;
                    path(item, lane.path, tile, tx, ty, unit,
                            (float) (widths[0] / (2 * metres)), lane.color, 0, 0, 0, 0);
                }
            }
        }
        for (NativeMapGeometry.Crosswalk crosswalk : g.crosswalks) {
            if (detailed3d) { if(shadeFrame)shadeFlatSuppressed++; continue; }
            if(shadeFrame)shadeFlatDrawn++;
            float len = crosswalk.dirX * crosswalk.dirX + crosswalk.dirY * crosswalk.dirY;
            boolean stripe = crosswalk.mapped && len > 0;
            float a = stripe ? crosswalk.dirX / len : 0, b = stripe ? crosswalk.dirY / len : 0;
            path(item, crosswalk.path, tile, tx, ty, unit, 0, 0xffffffff, a, b,
                    -(a * crosswalk.originX + b * crosswalk.originY), stripe ? 1 : 0);
        }
        path(item, g.pointPath, tile, tx, ty, unit, 3f / unit, 0xff276fc0, 0, 0, 0, 0);
    }
    private boolean uploadSome(Cached item, NativeMapGeometry g) {
        boolean done = upload(item, g.water) && upload(item, g.pointPath);
        for (NativeMapGeometry.PolygonGroup x : g.polygons) done = done && upload(item, x.path);
        for (NativeMapGeometry.RoadGroup x : g.roads) done = done && upload(item, x.path);
        for (NativeMapGeometry.SurfaceGroup x : g.surfaces) done = done && upload(item, x.path);
        for (NativeMapGeometry.LaneGroup x : g.lanes) done = done && upload(item, x.path);
        for (NativeMapGeometry.Crosswalk x : g.crosswalks) done = done && upload(item, x.path);
        return done;
    }
    // Purpose/invocation: lazy 3D-only resource preparation under the existing budget.
    // Contract: no call from MAP; same Cached owns eventual eviction/context loss.
    // Verification: source call gate and MAP-byte host comparison.
    private boolean upload3d(Cached item,NativeMapGeometry g) {
        if(optionalTerrainUnavailable)return true;
        boolean failed=false;saveOptionalState(owner);
        try{return upload3dResources(item,g);}
        catch(IllegalStateException error) {
            failed=true;optionalTerrainUnavailable=true;terrain=false;
            DiagLog.log("optional 3D terrain preparation disabled for this GL context: "+error);
            return true; // flat paths are already resident; preserve map drawing
        } finally {restoreOptionalState(owner,failed);}
    }
    private boolean upload3dResources(Cached item,NativeMapGeometry g) {
        boolean done=true;
        if (item.detailedIds == null) {
            item.detailedIds = new long[g.detailed.length];
            item.detailedMaterials = new TreeAssets.GroundMaterial[g.detailed.length];
            item.detailedBindings = new TreeAssets.MaterialHandle[g.detailed.length];
        }
        for (int i = 0; done && i < g.detailed.length; i++) {
            if (item.detailedIds[i] != 0) continue;
            if (uploadPiecesFrame > 0 && uploadNanosFrame >= UPLOAD_TIME_BUDGET_NS) return false;
            long t = System.nanoTime();
            item.detailedIds[i] = addDetailed(owner, g.detailed[i].vertices, g.detailed[i].uv, g.detailed[i].lane);
            long bytes = g.detailed[i].vertexCount * 44L; // face normals and native UVs
            item.bytes += bytes; gpuBytes += bytes; uploadedThisFrame += bytes;
            uploadNanosFrame += System.nanoTime() - t; uploadPiecesFrame++;
        }
        if (done && g.buildings.length > 0 && item.buildingsId == 0) {   // 3D buildings: same per-frame time budget
            if (uploadPiecesFrame > 0 && uploadNanosFrame >= UPLOAD_TIME_BUDGET_NS) return false;
            long t = System.nanoTime();
            item.buildingsId = addBuildings(owner, g.buildings, false);
            item.bytes += g.buildings.length; gpuBytes += g.buildings.length;
            uploadNanosFrame += System.nanoTime() - t;
            uploadedThisFrame += g.buildings.length; uploadPiecesFrame++;
        }
        if (done && g.terrainBuildings.length > 0 && item.terrainBuildingsId == 0) {
            if (uploadPiecesFrame > 0 && uploadNanosFrame >= UPLOAD_TIME_BUDGET_NS) return false;
            long t = System.nanoTime();
            item.terrainBuildingsId = addBuildings(owner, g.terrainBuildings, true);
            item.buildingMaterials = buildingMaterials(owner, item.terrainBuildingsId);
            item.buildingFactors = new float[item.buildingMaterials.length * 5];
            item.buildingSsao = new float[item.buildingMaterials.length];
            item.buildingBindings = new TreeAssets.MaterialHandle[item.buildingMaterials.length];
            item.bytes += g.terrainBuildings.length; gpuBytes += g.terrainBuildings.length;
            uploadedThisFrame += g.terrainBuildings.length;
            uploadNanosFrame += System.nanoTime() - t; uploadPiecesFrame++;
        }
        return done;
    }

    private void releaseMaterials(Cached item) {
        if(item.detailedBindings!=null)for(TreeAssets.MaterialHandle h:item.detailedBindings)TreeAssets.INSTANCE.releaseMaterial(h);
        if(item.buildingBindings!=null)for(TreeAssets.MaterialHandle h:item.buildingBindings)TreeAssets.INSTANCE.releaseMaterial(h);
    }
    /** Purpose: prepare immutable handles, images and uniform rows before scene admission.
     * Invocation: prepare in 3D; draw passes only consume the ready arrays. Contract:
     * actual image IDs retain GPU texture names across factor/width-only row changes;
     * shared resident bytes join the existing GPU budget. Failures are auto-uploaded.
     * Verification: material residency/readiness host probes; device UI separate. */
    private boolean prepareMaterials(Cached item,NativeMapGeometry g,Scene s) {
        int previous=shadeFrame?diagnosticsStage(owner,1,false):15;
        try { return prepareMaterialsObserved(item,g,s); }
        finally { if(shadeFrame)diagnosticsStage(owner,previous,false); }
    }
    // Purpose/invocation: observe worker/cache outcomes without re-resolving materials.
    // Contract: once-per-tile/frame admission counters; original returns/GL calls intact.
    // Verification: parser and existing material/GPU verification paths.
    private boolean prepareMaterialsObserved(Cached item,NativeMapGeometry g,Scene s) {
        float zoom=(float)(Math.log(16.0*s.unit/s.density)/Math.log(2));
        boolean observe=shadeFrame && item.diagnosticReadyFrame!=frame;item.diagnosticReadyFrame=frame;
        boolean ready=true;
        TreeAssets assets=TreeAssets.INSTANCE;
        for(int i=0;i<g.detailed.length;i++) {
            DetailedSurface d=g.detailed[i];
            if(item.detailedBindings[i]==null)item.detailedBindings[i]=assets.bindMaterial(d.materialId,d.attrs,d.lane);
            TreeAssets.GroundMaterial material=assets.material(item.detailedBindings[i],zoom);
            if(material==null){
                if(observe){if(TreeAssets.diagnosticFailed(item.detailedBindings[i]))shadeFailed++;else shadePending++;}
                materialWaiting=true;ready=false;continue;
            }
            if(item.detailedMaterials[i]==material)continue;
            double budget=com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_GROUND_UPLOAD_MS",4)*1_000_000;
            if(uploadPiecesFrame>0 && uploadNanosFrame>=budget){
                if(observe){if(material.imageId!=0 && (d.lane || d.uv.length!=0) && !hasSurfaceTexture(owner,material.imageId))shadeTexturePending++;else shadeBindingPending++;}
                deferredThisFrame++;ready=false;continue;
            }
            long start=System.nanoTime();
            long image=d.uv.length==0 && !d.lane?0:material.imageId;
            byte[] pixels=image!=0 && !hasSurfaceTexture(owner,image)?material.pixels:null;
            surfaceMaterial(owner,item.detailedIds[i],material.factor,pixels,material.width,material.height,material.ssaoIntensity,image);
            if(pixels!=null)uploadedThisFrame+=pixels.length;
            item.detailedMaterials[i]=material;uploadPiecesFrame++;uploadNanosFrame+=System.nanoTime()-start;
            shadeMaterial(d.materialId,material,zoom,d.uv.length==0 && !d.lane,
                    image==0?"not-requested":hasSurfaceTexture(owner,image)?"ok":"failed-factor-only");
        }
        if(item.buildingBindings!=null)for(int i=0;i<item.buildingBindings.length;i++) {
            if(item.buildingBindings[i]==null) {
                long index=item.buildingMaterials[i];
                if(index<0 || index>=g.buildingBindings.length)throw new IllegalStateException("Building binding index");
                NativeMapGeometry.BuildingMaterial binding=g.buildingBindings[(int)index];
                item.buildingBindings[i]=assets.bindMaterial(binding.id,binding.attrs,false);
            }
            TreeAssets.GroundMaterial m=assets.material(item.buildingBindings[i],zoom);
            if(m==null){materialWaiting=true;ready=false;continue;}
            shadeMaterial(item.buildingBindings[i].id,m,zoom,true,"not-used-by-building-program");
            item.buildingFactors[i*5]=1;System.arraycopy(m.factor,0,item.buildingFactors,i*5+1,4);item.buildingSsao[i]=m.ssaoIntensity;
        }
        String report=takeMaterialReport(owner);
        if(report!=null)DiagLog.log("optional 3D effect: "+report);
        return ready;
    }

    // Purpose: draw source XYZ/material/mapping, ordered by PID104 and clipped to
    // each visible tile region (including parent/child coverage), before buildings.
    // Invocation: MODE_3D only. Contract: retained buffers, common camera/depth,
    // fractional stylesheet sampling, no IO/geometry rebuilding on the GL thread.
    // Visual: source-shaped pale bridge deck and elevated paint, with bevel shading.
    // Verification: host data/GLES tests; Android click path remains separate.
    private void drawDetailedPass(Scene s, java.util.List<Tile> drawn) {
        if(!shadowCollection)for(int tileIndex=0;tileIndex<drawn.size();tileIndex++) {
            Tile t=drawn.get(tileIndex);
            shadeConsidered+=t.geometry.detailed.length;
            if(optionalTerrainUnavailable || !terrain || IosRoadStyles.loaded()==null) {
                shadeSkipped+=t.geometry.detailed.length;shadeDisabled+=t.geometry.detailed.length;
                for(DetailedSurface d:t.geometry.detailed)if(d.lane)shadeRibbonSkipped++;
            }
        }
        if(optionalTerrainUnavailable)return;
        if(shadowCollection){drawDetailedResources(s,drawn);return;}
        boolean failed=false;saveOptionalState(owner);
        try{drawDetailedResources(s,drawn);}
        catch(IllegalStateException error) {
            failed=true;optionalTerrainUnavailable=true;terrain=false;
            DiagLog.log("optional 3D terrain receiver disabled for this GL context: "+error);
            deferredThisFrame++; // next frame restores its resident flat copies
        } finally {restoreOptionalState(owner,failed);}
    }
    private void drawDetailedResources(Scene s, java.util.List<Tile> drawn) {
        if (!terrain) return;
        IosRoadStyles styles = IosRoadStyles.loaded();
        if (styles == null) return;
        float z = (float) (Math.log(16.0 * s.unit / s.density) / Math.log(2));
        com.iosmaps.rea.flyover.FlyoverRules rules = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        float factor = (float) rules.dbl("TESTAPP_SURFACE_STEEPNESS_FACTOR", 0);
        float minimum = (float) rules.dbl("TESTAPP_SURFACE_STEEPNESS_MIN", 0.05);
        float maximum = (float) rules.dbl("TESTAPP_SURFACE_STEEPNESS_MAX", 0.3);
        for (Tile tile : drawn) {
            NativeMapGeometry g = tile.geometry;
            Cached item = cache.get(g.gpuId);
            if (item == null || item.detailedIds == null) {
                if(!shadowCollection){shadeSkipped+=g.detailed.length;shadeMissing+=g.detailed.length;for(DetailedSurface d:g.detailed)if(d.lane)shadeRibbonSkipped++;}
                continue;
            }
            item.prepareOrder(g, styles, z);
            if(item.detailed==null)item.detailed=TileDrawOrder.sorted(g.detailed.length, i -> g.detailed[i].style<0?-1
                    :styles.appleOrder(g.detailed[i].style,g.detailed[i].variant,z));
            float unit = (float) (s.unit * tile.span);
            float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
            float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
            double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * (tile.y + tile.span / 2) / 4096.0)));
            configureDaVinci(s, tile, unit, z);
            for (int i : item.detailed) {
                DetailedSurface d = g.detailed[i];
                if (item.detailedIds[i] == 0) {if(!shadowCollection){shadeSkipped++;shadeMissing++;if(d.lane)shadeRibbonSkipped++;}continue;}
                // Purpose: use the native bound material for every 3D surface.
                // Invocation: every ribbon pass needs key10; casters never inspect diffuse alpha.
                // Contract: background decode, budgeted GL upload; full feature attrs.
                // Missing UVs never become invented stripes. Verification: host corpus/GLES.
                TreeAssets.GroundMaterial material=item.detailedMaterials[i];
                // Native width is required for every ribbon pass, including depth.
                if(d.lane && material==null){if(!shadowCollection){shadeSkipped++;shadeRibbonSkipped++;}continue;}
                if (!shadowCollection) {
                    if(material==null){shadeSkipped++;continue;}
                    if(material.factor[3]<=0){shadeSkipped++;shadeZero++;if(d.lane)shadeRibbonSkipped++;continue;}
                }
                int color=0xffffffff;
                float radius = 0;
                int diagnosticPrevious=d.lane && !shadowCollection?diagnosticsStage(owner,11,false):15;
                if (d.lane) {
                    // Native +0x518 uses the same meridional metric as SSAO; never
                    // substitute zDiv or the flat MAP cosine approximation here.
                    float fullWidth=(float)rules.dbl("TESTAPP_RIBBON_WIDTH_M",-1);
                    if(fullWidth<0)fullWidth=material.lineWidth==null?(float)rules.dbl("TESTAPP_RIBBON_DEFAULT_WIDTH_M",.2):material.lineWidth;
                    float units=(float)rules.dbl("TESTAPP_RIBBON_UNITS_PER_METRE",-1);
                    if(units<0)units=(float)(1/IosSceneLighting.metresPerPixel(lat,4096/tile.span));
                    ribbonStyle(owner,item.detailedIds[i],fullWidth,units,
                            (float)rules.dbl("TESTAPP_RIBBON_V_SCALE",1),
                            (float)rules.dbl("TESTAPP_RIBBON_ELEVATION_M",0),
                            (float)rules.dbl("TESTAPP_RIBBON_EPSILON_SQ",1e-10),
                            rules.dbl("TESTAPP_RIBBON_TEXTURES",1)>0);
                }
                drawDetailed(owner, item.detailedIds[i], tx, ty, unit,
                        tile.left, 1-tile.bottom, tile.right, 1-tile.top, radius, color,
                        d.stripe[0], d.stripe[1], d.stripe[2], d.stripe[3], factor, minimum, maximum);
                if(d.lane && !shadowCollection)diagnosticsStage(owner,diagnosticPrevious,false);
                if(!shadowCollection){shadeDrawn++;if(d.lane)shadeRibbons++;else if(Integer.valueOf(11).equals(d.attrs.get(100)))shadeCrosswalks++;}
            }
        }
    }

    // 3D buildings pass (Claude 2026-12-01). Runs once per frame after every tile's 2D layers, so a tall building's
    // walls/roof are drawn over neighbouring tiles' roads instead of under them; depth test sorts the buildings.
    // Each tile geometry draws once (held/clipped duplicates of the same tile are skipped) and is NOT clipped:
    // Apple stores a border building whole in every tile it touches. Camera: perspective at pitch 0 about the screen
    // centre, distance = (height / 2) / tan(BUILDING_FOV_DEG / 2). BUILDING_FOV_DEG is OUR value - VectorKit's camera
    // field of view has not been read yet. lift = screen px per ground metre / distance (TileGpuRenderer::drawBuildings).
    static final double BUILDING_FOV_DEG = 30;
    private boolean shadowCollection;
    private boolean ssaoCollection;
    private final float[] ssaoUniforms = new float[25];
    /** Purpose: native linear-depth/downsample/16-tap/two-blur chain in 3D only.
     * Invocation: before light shadows. Contract: same retained geometry and camera;
     * normal day STYL inputs, pitch attenuation once in producer, no GL-thread IO.
     * Trees drawn in 3D enter this camera depth even when light-shadow casting is off.
     * Visual: indirect corner shading. Verification: GPU synthetic/real-data host tests. */
    private void drawSsaoPass(Scene s, java.util.List<Tile> drawn, float zoom) {
        if(optionalSsaoUnavailable)return;
        boolean failed=false;saveOptionalState(owner);
        try{drawSsaoResources(s,drawn,zoom);}
        catch(IllegalStateException error){failed=true;optionalSsaoUnavailable=true;DiagLog.log("SSAO collection disabled for this GL context: "+error);}
        finally{restoreOptionalState(owner,failed);}
    }
    private void drawSsaoResources(Scene s,java.util.List<Tile> drawn,float zoom) {
        IosSceneLighting style = IosSceneLighting.loaded();
        com.iosmaps.rea.flyover.FlyoverRules r = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        if (drawn.isEmpty() || style == null || !style.hasDay || r.dbl("TESTAPP_SSAO", 1) <= 0) return;
        float intensity = (float) r.dbl("TESTAPP_SSAO_INTENSITY", -1);
        if (intensity < 0) intensity = style.day(0, zoom);
        float top = (float) r.dbl("TESTAPP_SSAO_TOP_DOWN", -1);
        if (top < 0) top = style.day(1, zoom);
        ssaoUniforms[0] = intensity*(1+(1-Math.min(s.pitch*(float)r.dbl("TESTAPP_SSAO_PITCH_SCALE",12.73239517211914),1))*(top-1));
        float radius = (float) r.dbl("TESTAPP_SSAO_RADIUS", -1);
        ssaoUniforms[1] = (radius < 0 ? style.day(2,zoom) : radius)*(float)r.dbl("TESTAPP_SSAO_RADIUS_SCALE",20);
        ssaoUniforms[2]=(float)r.dbl("TESTAPP_SSAO_SCALE",.4);
        ssaoUniforms[3]=(float)r.dbl("TESTAPP_DEPTH_SCALE",.8);
        ssaoUniforms[4]=(float)r.dbl("TESTAPP_SSAO_BIAS",.02);
        ssaoUniforms[5]=(float)r.dbl("TESTAPP_SSAO_DEPTH_THRESHOLD",5);
        ssaoUniforms[6]=(float)r.dbl("TESTAPP_SSAO_FALLOFF",40);
        ssaoUniforms[7]=(float)r.dbl("TESTAPP_SSAO_MAX_DISTANCE",.04);
        ssaoUniforms[8]=(float)r.dbl("TESTAPP_SSAO_MAX_INTENSITY",1);
        ssaoUniforms[9]=(float)r.dbl("TESTAPP_SSAO_BLURRINESS",4);
        ssaoUniforms[10]=(float)r.dbl("TESTAPP_SSAO_DEPTH_BLURRINESS",.1);
        ssaoUniforms[11]=(float)r.dbl("TESTAPP_SSAO_BLUR",1);
        ssaoUniforms[12]=(float)r.dbl("TESTAPP_SSAO_HIGH_COUNT",1);
        ssaoUniforms[13]=(float)r.dbl("TESTAPP_SSAO_DEPTH_AWARE_BLUR",0);
        ssaoUniforms[14]=(float)r.dbl("TESTAPP_SSAO_BLUR_SIZE",1);
        ssaoUniforms[15]=(float)r.dbl("TESTAPP_SSAO_MIN_INTENSITY",.01);
        int tint=(int)r.dbl("TESTAPP_SSAO_TINT",-1);
        for(int k=0;k<3;k++)ssaoUniforms[16+k]=tint<0?style.day(3+k,zoom):((tint>>(16-8*k))&255)/255f;
        double metresPerPixel=r.dbl("TESTAPP_SSAO_METRES_PER_PIXEL",-1);
        if(metresPerPixel<0)metresPerPixel=IosSceneLighting.metresPerPixel(Math.atan(Math.sinh(Math.PI*(1-2*s.y/4096))),4096*s.unit);
        ssaoUniforms[19]=(float)metresPerPixel;
        ssaoUniforms[20]=(float)r.dbl("TESTAPP_SSAO_RECONSTRUCTION_SCALE",1000);
        ssaoUniforms[21]=(float)r.dbl("TESTAPP_SSAO_DISTANCE_SCALE",.0010000000474974513);
        ssaoUniforms[22]=(float)r.dbl("TESTAPP_SSAO_GAIN",1.75);
        ssaoUniforms[23]=(float)r.dbl("TESTAPP_SSAO_DIAGONAL_SCALE",.7070000171661377);
        ssaoUniforms[24]=(float)r.dbl("TESTAPP_SSAO_NOISE_EPSILON",.000010013580322265625);
        configureDaVinci(s,drawn.get(0),(float)(s.unit*drawn.get(0).span),zoom);
        if(!beginSsao(owner,ssaoUniforms)) {
            String disabled=finishSsao(owner);
            if(disabled!=null)DiagLog.log("SSAO disabled for this GL context: "+disabled);
            return;
        }
        ssaoCollection=shadowCollection=true;
        try { drawDetailedPass(s,drawn);drawBuildingPass(s,drawn); }
        finally { ssaoCollection=shadowCollection=false; }
        String disabled=finishSsao(owner);
        if(disabled!=null)DiagLog.log("SSAO disabled for this GL context: "+disabled);
    }
    /** Purpose: submit the same retained visible ground/buildings once from the primary light.
     * Invocation: 3D before receivers. Contract: scene key80 or its live override; zero
     * performs no collection/pass. Tree/landmark casting is opt-in because its native ECS
     * producers are untraced. No speculative casting claim. Visual: directional shadows.
     * Verification: native host pass and Java syntax; phone UI remains separate. */
    private void drawShadowPass(Scene s, java.util.List<Tile> drawn, float zoom) {
        if(optionalShadowsUnavailable)return;
        boolean failed=false;saveOptionalState(owner);
        try{drawShadowResources(s,drawn,zoom);}
        catch(IllegalStateException error){failed=true;optionalShadowsUnavailable=true;DiagLog.log("shadow collection disabled for this GL context: "+error);}
        finally{restoreOptionalState(owner,failed);}
    }
    private void drawShadowResources(Scene s,java.util.List<Tile> drawn,float zoom) {
        if (drawn.isEmpty()) return;
        com.iosmaps.rea.flyover.FlyoverRules r = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        IosSceneLighting lighting = IosSceneLighting.loaded();
        float intensity = (float) r.dbl("TESTAPP_SHADOW_INTENSITY", -1);
        if (intensity < 0) intensity = lighting == null ? 0 : lighting.sample(80, zoom);
        if (!(intensity > 0) || r.dbl("TESTAPP_LIGHTING", 1) <= 0) return;
        Tile first = drawn.get(0);
        configureDaVinci(s, first, (float) (s.unit * first.span), zoom);
        if (!beginShadows(owner, intensity, (float) r.dbl("TESTAPP_SHADOW_SCALE", .25),
                (float) r.dbl("TESTAPP_SHADOW_MODE_SCALE", 2.0/3.0),
                (float) r.dbl("TESTAPP_SHADOW_EXPONENT", -50),
                (float) r.dbl("TESTAPP_SHADOW_FADE_START", 1.5),
                (float) r.dbl("TESTAPP_SHADOW_FADE_SPAN", .5))) {
            String disabled=finishShadows(owner);
            if(disabled!=null)DiagLog.log("shadows disabled for this GL context: "+disabled);
            return;
        }
        shadowCollection = true;
        try { drawDetailedPass(s, drawn); drawBuildingPass(s, drawn); }
        finally { shadowCollection = false; }
        String shadowsOff = finishShadows(owner);
        if (shadowsOff != null) DiagLog.log("shadows disabled for this GL context: " + shadowsOff);
    }
    private void drawBuildingPass(Scene s, java.util.List<Tile> drawn) {
        if(optionalBuildingsUnavailable)return;
        if(shadowCollection){drawBuildingResources(s,drawn);return;}
        boolean failed=false;saveOptionalState(owner);
        try{drawBuildingResources(s,drawn);}
        catch(IllegalStateException error) {
            failed=true;optionalBuildingsUnavailable=true;
            DiagLog.log("optional 3D building receiver disabled for this GL context: "+error);
        } finally {restoreOptionalState(owner,failed);}
    }
    private void drawBuildingResources(Scene s,java.util.List<Tile> drawn) {
        IdentityHashMap<NativeMapGeometry, Boolean> done=buildingPassSeen;done.clear();
        double distance = (height / 2.0) / Math.tan(Math.toRadians(BUILDING_FOV_DEG) / 2);
        boolean trees = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREES", 1d) > 0d;
        trees &= !shadowCollection || ssaoCollection || com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_SHADOW_CAST", 0) > 0;
        for (Tile tile : drawn) {
            NativeMapGeometry g = tile.geometry;
            boolean hasTrees = trees && g.trees.groupAsset.length > 0;
            if (g.trees.count() > 0 || !g.trees.error.isEmpty()) noteTreeTile(g);
            if (((terrain ? g.terrainBuildings.length : g.buildings.length) == 0 && !hasTrees) || done.put(g, Boolean.TRUE) != null) continue;
            Cached item = cache.get(g.gpuId);
            if (item == null) continue;
            if (hasTrees) {   // instances are tiny (24 B each): upload once per resident tile, outside the vertex budget
                float unit = (float) (s.unit * tile.span);
                float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
                float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
                long treeStart = System.nanoTime();   // treeMaxMs in the gl line: trees+landmarks incl. first texture uploads
                int previous=shadeFrame && !shadowCollection?diagnosticsStage(owner,13,false):15;
                drawTileTrees(item, g.trees, tx, ty, unit, distance);
                if(shadeFrame && !shadowCollection)diagnosticsStage(owner,previous,true);
                treeNanosFrame += System.nanoTime() - treeStart;
            }
            long buildingId = terrain ? item.terrainBuildingsId : item.buildingsId;
            if (buildingId == 0) continue;
            float unit = (float) (s.unit * tile.span);
            float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
            float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
            double yc = tile.y + tile.span / 2;
            double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * yc / 4096.0)));
            double metres = tile.span * 40075016.686 / 4096.0 * Math.cos(lat);   // ground metres across this tile
            configureDaVinci(s, tile, unit, (float) (Math.log(16.0 * s.unit / s.density) / Math.log(2)));
            // Purpose: live native albedo per material, 3D only; fetch/cache work stays
            // on TreeAssets' worker. Presence is separate from exact float RGBA;
            // missing retains old RGB, whereas real zero alpha stays transparent.
            // Verification: host material fixtures; phone presentation is separate.
            drawBuildings(owner, buildingId, tx, ty, unit, (float) (unit / metres / distance),
                    terrain && !shadowCollection ? item.buildingFactors : null, terrain && !shadowCollection ? item.buildingSsao : null);
        }
        endBuildings(owner);
        treeDiag();
    }

    private final float[] daVinciUniforms = new float[25];
    // Purpose: live scene lighting shared by detailed ground and building materials.
    // Invocation: 3D only, once per source tile draw. Contract: camera/geometry never
    // rebuild for tuning; AO defaults sample the generated native scene asset. The native
    // AO U is native 2^tileZoom/40075017; Q uses horizontal display span and viewport
    // correction, C is forward range in paired Mercator-equivalent metres. Negative
    // U/Q/C selects these camera values; nonnegative live overrides remain available.
    // Fog uses native style sky colours and the actual native camera near/far planes.
    // Verification: host native/GLES and real DvMt fixtures; device UI separate.
    private void configureDaVinci(Scene s, Tile tile, float unit, float zoom) {
        zoom=frameStyleQ; // one native scene Q; material selection retains its separate zoom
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
        double cameraRange = IosSceneLighting.cameraRange(height, Math.toRadians(BUILDING_FOV_DEG), 4096*s.unit);
        if (q < 0) q = frameStyleQ;
        if (c < 0) c = cameraRange;
        if(shadeFrame){shadeQ=q;shadeC=c;}
        // Purpose: distinguish scene zeros from debug overrides. Invocation: 3D draws.
        // Contract: negative overrides mean scene; unloaded scene disables AO. Both
        // source values must be positive and scaled radius/intensity must meet native
        // submission thresholds. Verification: 24 scene rows plus fractional host probe.
        IosSceneLighting scene = IosSceneLighting.loaded();
        double radius = r.dbl("TESTAPP_AO_RADIUS", -1), intensity = r.dbl("TESTAPP_AO_INTENSITY", -1);
        if (radius < 0) radius = scene == null ? 0 : scene.sample(81, (float) q);
        if (intensity < 0) intensity = scene == null ? 0 : scene.sample(82, (float) q);
        daVinciUniforms[8] = (float) Math.max(0, radius * u
                * Math.max(0, 0.125*q-0.875) * Math.max(250, 0.5*c));
        daVinciUniforms[9] = (float) Math.max(0, Math.min(1, intensity));
        daVinciUniforms[10] = r.dbl("TESTAPP_LIGHTING", 1) > 0 ? 1 : 0;
        daVinciUniforms[11] = r.dbl("TESTAPP_AO", 1) > 0 && radius > 0 && intensity > 0
                && daVinciUniforms[8] >= r.dbl("TESTAPP_AO_MIN_RADIUS", 0.01)
                && daVinciUniforms[9] >= r.dbl("TESTAPP_AO_MIN_INTENSITY", 0.01) ? 1 : 0;
        daVinciUniforms[12] = (float) r.dbl("TESTAPP_LIGHT_ATTENUATION_START", .1);
        daVinciUniforms[13] = (float) r.dbl("TESTAPP_LIGHT_ATTENUATION_SPAN", .1);
        daVinciUniforms[14] = (float) r.dbl("TESTAPP_LIGHT_ATTENUATION_SCALE", 10);
        daVinciUniforms[15] = scene != null && scene.hasDay && r.dbl("TESTAPP_GROUND_FOG", 1) > 0 ? 1 : 0;
        daVinciUniforms[16] = (float) r.dbl("TESTAPP_FOG_RANGE_K", 1.0309277772903442);
        int top = (int) r.dbl("TESTAPP_SKY_TOP", -1), bottom = (int) r.dbl("TESTAPP_SKY_BOTTOM", -1);
        for (int k = 0; k < 3; k++) {
            daVinciUniforms[17+k] = top >= 0 ? ((top >> (16-8*k)) & 255)/255f
                    : scene != null && scene.hasDay ? scene.day(6+k, zoom) : 0;
            daVinciUniforms[20+k] = bottom >= 0 ? ((bottom >> (16-8*k)) & 255)/255f
                    : scene != null && scene.hasDay ? scene.day(9+k, zoom) : 0;
        }
        // Native half distance/style boundaries are in Mercator metres, before
        // this adapter's pixel-world remapping (same C convention as camera Q).
        daVinciUniforms[23]=(float)(cameraRange/((height/2.0)/Math.tan(Math.toRadians(BUILDING_FOV_DEG)/2)));
        daVinciUniforms[24]=(float)r.dbl("TESTAPP_LIGHT_EXPOSURE",-1); // -1 auto: upward face = albedo, no white-out
        setDaVinciLighting(owner, daVinciUniforms);
    }

    // iOS 3D trees (Claude 2026-12-04; spec TREES_JOURNAL.md). One instanced draw per (model, material map) group of a
    // tile, inside the building pass (shared depth buffer). Instance x/y/scale are tile units, so lift = unit / distance
    // (TileGpuRenderer::drawTrees). LOD: iOS keeps 3 LODs per model (DVas thresholds 250/100/50, metric NOT read);
    // OURS = projected mean tree height in px vs live keys TESTAPP_TREE_LOD0_PX (default 60) / TESTAPP_TREE_LOD1_PX (20).
    // Meshes come from TreeAssets (background download + native build); missing meshes are skipped and counted.
    private final java.util.HashMap<String, Long> treeMeshes = new java.util.HashMap<>();
    private long treeDiagAt, treeTilesSeen, treeInstancesDrawn, treeGroupsDrawn, treeGroupsPending, treeTileErrors;
    private final long[] treeLodDraws = new long[TreeAssets.LODS];
    private String treeFirstError = "";
    private final java.util.Set<NativeMapGeometry> treeTilesNoted = java.util.Collections.newSetFromMap(new java.util.WeakHashMap<>());
    private void noteTreeTile(NativeMapGeometry g) {
        if (!treeTilesNoted.add(g)) return;
        treeTilesSeen++;
        if (!g.trees.error.isEmpty()) { treeTileErrors++; if (treeFirstError.isEmpty()) treeFirstError = g.trees.error; }
    }
    private void drawTileTrees(Cached item, NativeMapGeometry.TreeInstances t, float tx, float ty, float unit, double distance) {
        if (item.treeInstanceIds == null) {
            long[] ids = new long[t.groupBytes.length];
            for (int i = 0; i < ids.length; i++) {
                ids[i] = addTreeInstances(owner, t.groupBytes[i]);
                item.bytes += t.groupBytes[i].length; gpuBytes += t.groupBytes[i].length;
            }
            item.treeInstanceIds = ids;
        }
        int variant = TreeAssets.variant(), zoom = TreeAssets.colourZoom();
        double lod0 = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_LOD0_PX", 60d);
        double lod1 = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_LOD1_PX", 20d);
        boolean textured = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_TEXTURES", 1d) >= 0.5;   // DvMt textures on/off
        for (int i = 0; i < t.groupBytes.length; i++) {
            double px = t.groupMeanHeight[i] * unit;
            int lod = px >= lod0 ? 0 : px >= lod1 ? 1 : 2;
            String key = TreeAssets.key(t.groupAsset[i], t.groupMap[i], variant, zoom);
            String meshKey = key + "/" + lod;
            Long mesh = treeMeshes.get(meshKey);
            if (mesh == null) {
                byte[] bytes = TreeAssets.INSTANCE.mesh(key, t.groupAsset[i], t.groupMap[i], variant, zoom, lod);
                if (bytes == null) { treeGroupsPending++; continue; }
                mesh = addTreeMesh(owner, bytes, TreeAssets.INSTANCE.atlas(key));
                treeMeshes.put(meshKey, mesh);
            }
            drawTrees(owner, mesh, item.treeInstanceIds[i], tx, ty, unit, (float) (unit / distance), textured, terrain);
            treeGroupsDrawn++; treeLodDraws[lod]++; treeInstancesDrawn += t.groupBytes[i].length / 28;
        }
    }
    /** Auto-uploaded (DiagLog) once per second while the 3D pass runs: tiles with trees, draws per LOD, pending meshes. */
    private void treeDiag() {
        long now = System.nanoTime();
        if (now - treeDiagAt < 1_000_000_000L) return;
        treeDiagAt = now;
        DiagLog.log("treeDiag v=1 tilesSeen=" + treeTilesSeen + " tileErrors=" + treeTileErrors
                + " groupsDrawn=" + treeGroupsDrawn + " instancesDrawn=" + treeInstancesDrawn + " pending=" + treeGroupsPending
                + " lod=" + treeLodDraws[0] + "/" + treeLodDraws[1] + "/" + treeLodDraws[2] + " meshes=" + treeMeshes.size()
                + " " + TreeAssets.INSTANCE.diag() + (treeFirstError.isEmpty() ? "" : " firstTileErr=" + treeFirstError));
        treeGroupsDrawn = 0; treeInstancesDrawn = 0; treeGroupsPending = 0;
        java.util.Arrays.fill(treeLodDraws, 0);
    }
    /** Uploads one path if the frame budget allows (always at least one per frame, so a single path larger
     *  than the budget still progresses). False = not resident yet; stops further uploads this frame. */
    private boolean upload(Cached item, TilePath path) {
        if (path.vertexCount() == 0 || item.paths.containsKey(path.gpuId)) return true;
        // Build-7 phone test (CPH2583 gpubench): 8 MB glBufferData ~0.6-0.9 ms warm, so bytes are not the cost; but one
        // frame spent 25 ms in this per-piece path. Budget by measured TIME instead (>=1 piece per frame still progresses).
        if (uploadPiecesFrame > 0 && uploadNanosFrame >= UPLOAD_TIME_BUDGET_NS) return false;
        long t = System.nanoTime();
        item.paths.put(path.gpuId, add(owner, path.vertexBytes(), path.indexBytes(), path.wideIndices(), path.isStroke()));
        item.bytes += path.byteSize(); gpuBytes += path.byteSize();
        uploadNanosFrame += System.nanoTime() - t;
        uploadedThisFrame += path.byteSize(); uploadPiecesFrame++;
        return true;
    }
    private long freshNanosFrame, residentNanosFrame, freshTilesFrame;
    private long perfFreshMaxNanos, perfFreshTiles, perfResidentMaxNanos;
    private long uploadNanosFrame, stencilNanosFrame, directNanosFrame, treeNanosFrame, perfTreeMax;
    private static final long UPLOAD_TIME_BUDGET_NS = 4_000_000L;   // of an 11.1 ms (90 Hz) frame
    private int uploadPiecesFrame; private long perfPiecesMax, perfUploadBytesMax;
    private long perfUploadMax, perfStencilMax, perfDirectMax, perfLate, perfEvicted;

    // Purpose: register one immutable path on first use; subsequent draws send uniforms.
    // Invocation: render's ordered layer passes, including reuse for road casing/fill.
    // Contract: only prepared worker output may cross JNI; empty geometry draws nothing.
    // Verification: native buffer/upload tests; Android JNI execution pending.
    private void path(Cached item, TilePath path, Tile tile, float tx, float ty, float unit,
                      float radius, int color, float a, float b, float c, float stripe) {
        if (path.vertexCount() == 0) return;
        long id = item.paths.get(path.gpuId);
        if (id == LongLongMap.MISSING) {
            if (path.vertexBytes() == null) return;   // released footprint whose GPU copy is gone: rebuilt via its tile   // should not happen any more: uploadSome sends every path first (counted as "late")
            long t = System.nanoTime();
            id = add(owner, path.vertexBytes(), path.indexBytes(), path.wideIndices(), path.isStroke());
            uploadNanosFrame += System.nanoTime() - t; perfLate++;
            item.bytes += path.byteSize(); gpuBytes += path.byteSize();
            item.paths.put(path.gpuId, id);
        }
        boolean direct = (color >>> 24) == 255 && (path.isStroke() || path.isTriangles());
        long t = System.nanoTime();   // DEBUG: masked (stencil) vs direct draw submission time
        draw(owner, id, tx, ty, unit, tile.left, 1 - tile.bottom, tile.right, 1 - tile.top,
                radius, color, a, b, c, stripe, direct);
        if (direct) directNanosFrame += System.nanoTime() - t; else stencilNanosFrame += System.nanoTime() - t;
    }

    // Purpose: expose GL-frame cost and Java-heap pressure during Map→3D OOM diagnosis.
    // Invocation: onDrawFrame reports once per second through the existing DiagLog uploader.
    // Contract: GL-thread only, no UI I/O; heap is Java-used bytes, separate from native/GPU memory.
    // Verification: Java parse and source review; new APK/phone telemetry remains untested.
    private long perfWindow, perfFrames, perfNanos, perfMax, perfDirect, perfStencil, perfTiles, perfDeferred;
    private long perfLabelNanos, perfLabelMax, perfLabelAgain;
    private void perf(long started, int tiles) {
        long spent = System.nanoTime() - started;
        long s = stats(owner);
        perfFrames++; perfNanos += spent; perfMax = Math.max(perfMax, spent);
        perfDirect += s >>> 32; perfStencil += s & 0xffffffffL; perfTiles += tiles; perfDeferred += deferredThisFrame;
        perfFreshMaxNanos = Math.max(perfFreshMaxNanos, freshNanosFrame); perfFreshTiles += freshTilesFrame;
        perfResidentMaxNanos = Math.max(perfResidentMaxNanos, residentNanosFrame);
        perfUploadMax = Math.max(perfUploadMax, uploadNanosFrame); perfTreeMax = Math.max(perfTreeMax, treeNanosFrame);
        perfPiecesMax = Math.max(perfPiecesMax, uploadPiecesFrame); perfUploadBytesMax = Math.max(perfUploadBytesMax, uploadedThisFrame);
        perfStencilMax = Math.max(perfStencilMax, stencilNanosFrame); perfDirectMax = Math.max(perfDirectMax, directNanosFrame);
        long now = System.nanoTime();
        if (perfWindow == 0) perfWindow = now;
        if (now - perfWindow >= 1_000_000_000L) {
            Runtime runtime = Runtime.getRuntime();
            long javaHeapMB = (runtime.totalMemory() - runtime.freeMemory()) >> 20;
            DiagLog.log("labelPassDiag v=1 frame=" + frame + " frames=" + perfFrames
                    + " wallTotalUs=" + perfLabelNanos / 1000 + " wallMaxUs=" + perfLabelMax / 1000
                    + " redrawRequests=" + perfLabelAgain);
            perfLabelNanos = perfLabelMax = perfLabelAgain = 0;
            DiagLog.log(String.format(java.util.Locale.US,
                    "gl frames=%d avgMs=%.2f maxMs=%.2f tiles/f=%.1f direct/f=%.0f stencil/f=%.0f gpuCache=%d gpuMB=%d javaHeapMB=%d deferred=%d"
                    + " freshTiles=%d freshMaxMs=%.2f residentMaxMs=%.2f uploadMaxMs=%.2f stencilMaxMs=%.2f directMaxMs=%.2f"
                    + " late=%d evicted=%d piecesMax=%d uploadKBMax=%d held=%d fadeUnderMiss=%d holdFrames=%d holdSwitches=%d holdTimeouts=%d holdNoCover=%d treeMaxMs=%.2f",
                    perfFrames, perfNanos / 1e6 / perfFrames, perfMax / 1e6, (double) perfTiles / perfFrames,
                    (double) perfDirect / perfFrames, (double) perfStencil / perfFrames, cache.size(), gpuBytes >> 20, javaHeapMB, perfDeferred,
                    perfFreshTiles, perfFreshMaxNanos / 1e6, perfResidentMaxNanos / 1e6, perfUploadMax / 1e6,
                    perfStencilMax / 1e6, perfDirectMax / 1e6, perfLate, perfEvicted, perfPiecesMax, perfUploadBytesMax >> 10, perfHeld, perfFadeUnderMiss, perfHoldFrames, perfHoldSwitches, perfHoldTimeouts, perfHoldNoCover, perfTreeMax / 1e6));
            perfHeld = 0; perfFadeUnderMiss = 0; perfHoldFrames = perfHoldSwitches = perfHoldTimeouts = perfHoldNoCover = 0;
            perfPiecesMax = perfUploadBytesMax = 0;
            perfUploadMax = perfStencilMax = perfDirectMax = perfLate = perfEvicted = perfTreeMax = 0;
            perfDeferred = 0; perfFreshMaxNanos = perfFreshTiles = perfResidentMaxNanos = 0;
            perfWindow = now; perfFrames = perfNanos = perfMax = perfDirect = perfStencil = perfTiles = 0;
        }
    }
    private void fail(Throwable error) {
        failed = true;
        failure.accept("Map rendering unavailable: " + error.getMessage());
    }

    // Purpose: reclaim native CPU ownership after confirmed EGL context destruction.
    // Invocation: onSurfaceCreated or UI thread only after super.onDetachedFromWindow
    // has joined the GL thread. Never called during a live frame or transient pause.
    // Contract: destroy(false) makes no GL calls; cache identities cannot survive contexts.
    // Verification: AOSP join/finally ordering reviewed; host context-loss tests pass.
    void abandon() {
        if (owner != 0) { destroy(owner, false); owner = 0; }
        roadLabels.abandon(); // old context destroyed, or GL thread already joined: no GL calls
        SatelliteTiles raster = satellite;
        if (raster != null) raster.release(false);
        LiveFlyover live = this.live;
        if (live != null) live.glContextLost();   // its GL names died with the context; tiles reload from disk
        for(Cached item:cache.values())releaseMaterials(item);
        cache.clear(); gpuBytes = 0;
        treeMeshes.clear();   // GL names died with the context; rebuilt from TreeAssets' retained bytes
    }

    // Purpose: select supported multisampling for the old anti-aliased map appearance.
    // Invocation: NativeMapView before setRenderer; EGL owns configuration enumeration.
    // Contract: require GLES3/RGBA8/stencil8 window configs; select greatest available
    // sample count. Missing prerequisites fail explicitly rather than drop antialiasing.
    // Verification: source contract; actual Android EGL config acceptance pending.
    static EGLConfig choose(EGL10 egl, EGLDisplay display) {
        int[] attrs = {EGL10.EGL_RENDERABLE_TYPE, 0x40, EGL10.EGL_SURFACE_TYPE, EGL10.EGL_WINDOW_BIT,
                EGL10.EGL_RED_SIZE, 8, EGL10.EGL_GREEN_SIZE, 8, EGL10.EGL_BLUE_SIZE, 8,
                EGL10.EGL_ALPHA_SIZE, 8, EGL10.EGL_STENCIL_SIZE, 8,
                EGL10.EGL_DEPTH_SIZE, 16, EGL10.EGL_NONE};   // depth: 3D buildings pass (2026-12-01)
        int[] count = new int[1];
        if (!egl.eglChooseConfig(display, attrs, null, 0, count) || count[0] == 0) {
            throw new IllegalStateException("No GLES3 stencil map surface");
        }
        EGLConfig[] configs = new EGLConfig[count[0]];
        if (!egl.eglChooseConfig(display, attrs, configs, configs.length, count)) {
            throw new IllegalStateException("Cannot enumerate map surfaces");
        }
        // MSAA cap (Claude 2026-12-01): was "most samples available". Each extra sample costs GPU fill and
        // bandwidth on every covered pixel; MapLibre Android picks NO MSAA (EGLConfigChooser: samples == 0) and
        // smooths in shaders. Our shaders have no edge smoothing, so keep MSAA but at most 4x.
        EGLConfig best = null, overCap = null; int samples = 0, maxAvailable = 0, overSamples = 0; int[] value = new int[1];
        for (int i = 0; i < count[0]; i++) {
            if (!egl.eglGetConfigAttrib(display, configs[i], EGL10.EGL_SAMPLES, value)) {
                throw new IllegalStateException("Cannot inspect map antialiasing");
            }
            maxAvailable = Math.max(maxAvailable, value[0]);
            if (value[0] <= 4 && value[0] > samples) { samples = value[0]; best = configs[i]; }
            if (value[0] > 4 && (overCap == null || value[0] < overSamples)) { overSamples = value[0]; overCap = configs[i]; }
        }
        if (best == null && overCap != null) { best = overCap; samples = overSamples; }   // only >4x offered: smallest of those
        DiagLog.log("egl msaa chosen=" + samples + " maxAvailable=" + maxAvailable);
        if (best == null) throw new IllegalStateException("Multisampled map surface unavailable");
        return best;
    }

    private static native long create();
    private static native void diagnosticsBegin(long owner,boolean enabled);
    private static native int diagnosticsStage(long owner,int stage,boolean probe);
    private static native String diagnosticsEnd(long owner,long labelDraws,long labelTriangles,int labelErrors);
    private static native void destroy(long owner, boolean current);
    private static native long add(long owner, byte[] vertices, byte[] indices, boolean wideIndices, boolean stroke);
    private static native void remove(long owner, long item);
    private static native void begin(long owner, int width, int height);
    private static native void saveOptionalState(long owner);
    private static native void restoreOptionalState(long owner,boolean failed);
    private static native void copyCamera(long owner, float[] matrix);
    private static native void beginLayer(long owner, int width, int height);
    private static native void endLayer(long owner);
    private static native void composite(long owner, float alpha, float tx, float ty, float unit,
                                         float left, float bottom, float right, float top);
    private static native void groundTile(long owner, float tx, float ty, float unit,
                                          float left, float bottom, float right, float top, int color);
    private static native void draw(long owner, long item, float tx, float ty, float unit,
            float left, float bottom, float right, float top, float radius, int color,
            float a, float b, float c, float stripe, boolean direct);
    private static native long stats(long owner);
    private static native long addBuildings(long owner, byte[] vertices, boolean terrain);
    private static native long addDetailed(long owner, byte[] vertices, float[] uv, boolean ribbon);
    private static native void ribbonStyle(long owner, long item, float width, float units, float scale,
            float elevation, float epsilon, boolean textured);
    private static native void surfaceMaterial(long owner, long item, float[] factor, byte[] pixels, int width, int height, float ssao, long image);
    private static native long materialTextureBytes(long owner);
    private static native boolean hasSurfaceTexture(long owner,long image);
    private static native String takeMaterialReport(long owner);
    private static native void drawDetailed(long owner, long item, float tx, float ty, float unit,
            float left, float bottom, float right, float top, float radius, int color,
            float a, float b, float c, float stripe, float factor, float minimum, float maximum);
    private static native long[] buildingMaterials(long owner, long item);
    private static native void setDaVinciLighting(long owner, float[] values);
    private static native boolean beginSsao(long owner, float[] values);
    private static native String finishSsao(long owner);
    private static native boolean beginShadows(long owner, float intensity, float scale, float modeScale,
            float exponent, float fadeStart, float fadeSpan);
    private static native String finishShadows(long owner);
    private static native void drawBuildings(long owner, long item, float tx, float ty, float unit, float lift, float[] factors, float[] ssao);
    private static native void endBuildings(long owner);
    private static native long addTreeMesh(long owner, byte[] vertices, byte[] atlas);
    private static native long addTreeInstances(long owner, byte[] instances);
    private static native void drawTrees(long owner, long mesh, long instances, float tx, float ty, float unit, float lift, boolean textured, boolean terrain);
    private static native long[] bench(int bytes);
    private static native void setPitch(long owner, float radians);
    private static native void setBearing(long owner, float radians);
    private static native long addLiveFlyover(long owner, byte[][] meshes, int[] counts, byte[][] atlases, int[] wh,
            byte[] splats, int splatVerts, float[] groups, java.nio.ByteBuffer[] planesY,
            java.nio.ByteBuffer[] planesUv, float[] color);
    private static native void removeLiveFlyover(long owner, long id);
    private static native long liveFlyoverBytes(long owner, long id);
    private static native long drawLiveFlyover(long owner, long[] ids, float[] params, int count, float sortRel, float sortBudgetMs);

    // LIVE iOS Flyover (Claude 5zer 2026-12-02): NativeMapView creates the LiveFlyover the first time the "Flyover" mode
    // button is pressed and hands it over here; its GL-thread work runs inside onDrawFrame through these natives.
    private volatile LiveFlyover live;
    void setLive(LiveFlyover value) { live = value; }
    private final LiveFlyover.Gl liveGl = new LiveFlyover.Gl() {
        @Override public long add(LiveFlyover.Decoded d) {
            // Purpose: forward full-resolution hardware planes or unchanged RGBA through the same GL claim.
            // Invocation: LiveFlyover upload budget. Contract: direct plane buffers stay owned by Decoded until JNI
            // returns; native owner validates sizes and generates full mip chains. No Surface texture path.
            // Verification: JNI signature/native GL checks and Android compile; phone throughput pending.
            return addLiveFlyover(owner, d.getMeshes(), d.getCounts(), d.getAtlases(), d.getWh(), d.getSplats(),
                    d.getSplatVerts(), d.getGroups(), d.getPlanesY(), d.getPlanesUv(), d.getColor());
        }
        @Override public void remove(long id) { removeLiveFlyover(owner, id); }
        @Override public long bytes(long id) { return liveFlyoverBytes(owner, id); }
        @Override public long draw(long[] ids, float[] params, int count) {
            // Purpose: invalidate label depth evidence after same-Scene live mesh changes.
            // Contract: GL-thread exact array comparison; copies numeric submissions only, never meshes.
            // Visual: newly arrived occluders affect labels. Verification: upload/redraw call-chain review.
            liveDepthDrawn = true;
            if (lastLiveCount != count || !java.util.Arrays.equals(lastLiveIds, ids)
                    || !java.util.Arrays.equals(lastLiveParams, params)) {
                lastLiveCount = count; lastLiveIds = ids.clone(); lastLiveParams = params.clone(); depthVersion++;
            }
            return drawLiveFlyover(owner, ids, params, count, LiveFlyover.SORT_REL, LiveFlyover.SORT_BUDGET_MS);
        }
    };
}
