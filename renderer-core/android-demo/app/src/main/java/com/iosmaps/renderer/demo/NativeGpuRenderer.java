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
    /** Purpose: retain one drawable placement and its immutable coverage-demand provenance.
     * Invocation: existing UI placement construction; GL also makes clipped draw-only copies.
     * Contract: UI captures the thread-local snapshot once; GL copies need no mutable store access.
     * Visual: geometry/clipping is unchanged. Verification: caller review and host Java parsing. */
    static final class Tile {
        final NativeMapGeometry geometry;
        final TileStore.SceneDemand demand;
        final double x, y, span;
        final float left, top, right, bottom;
        Tile(NativeMapGeometry g, double x, double y, double span, float l, float t, float r, float b) {
            geometry = g; this.x = x; this.y = y; this.span = span;
            demand = TileStore.currentSceneDemand();
            left = l; top = t; right = r; bottom = b;
        }
    }
    /** Purpose: preserve required visible members, including missing exact data, independently of fallbacks.
     * Invocation: existing UI Scene constructor; held scenes copy this immutable demand on GL.
     * Contract: required is readiness-only, never drawn; null geometry means data is still absent.
     * UI row-major keys determine membership; nearest world copies are used only for hold diagnostics.
     * Visual: all required tiles promote together. Verification: host parse/source checks, UI untested. */
    static final class Scene {
        final Tile[] tiles;
        final TileStore.SceneDemand demand;
        final Tile[] required;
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
            demand = tiles.length == 0 ? TileStore.currentSceneDemand() : tiles[0].demand;
            required = new Tile[demand == null ? 0 : demand.requested.length];
            for (int i = 0; i < required.length; i++) {
                TileKey key = demand.requested[i];
                double span = Math.scalb(1.0, 12 - key.z);
                double px = key.x * span;
                px += Math.rint((x - px - span / 2) / 4096.0) * 4096.0;
                required[i] = new Tile(demand.exact[i], px, key.y * span, span, 0, 0, 1, 1);
            }
        }
        Scene(Scene camera, Tile[] tiles) {
            this.tiles = tiles; demand = camera.demand; required = camera.required;
            x = camera.x; y = camera.y; unit = camera.unit; density = camera.density;
            pitch = camera.pitch; mode = camera.mode; bearing = camera.bearing;
            appleColors = camera.appleColors; satelliteTiles = camera.satelliteTiles;
        }
    }
    private static final class Cached {
        final long gpuId;
        Object treeContent;
        Cached(long gpuId) { this.gpuId = gpuId; }
        // GPU IDs have no strong references to decoded tile/path arrays after TileStore releases them.
        final LongLongMap paths = new LongLongMap();   // TilePath.gpuId -> GPU id, no boxing per draw
        long frame;
        long bytes;         // vertex+index bytes this tile holds on the GPU (cache budget)
        boolean uploaded;   // every path of this tile has been sent to the GPU once
        long buildingsId;   // retained 3D building mesh (0 = none / not uploaded yet)
        long terrainBuildingsId; // float source-Z mesh; legacy MAP mesh is separate
        long[] buildingMaterials;
        int[] buildingColours;
        long[] detailedIds;  // float source surfaces; same upload budget and LRU as other geometry
        // iOS ground material raster (Claude 2026-12-07): GL_R8 index texture of this tile's style-58 chapter 155
        // (0 = none / not uploaded) and its stack colours for groundZoom (null = materials still loading).
        long groundId;
        int groundZoom = -1;
        float[] groundColours;
        boolean groundLogged;
        long[] treeInstanceIds;   // iOS trees: one retained instance buffer per (model, material map) group, null = not uploaded
        long treeBytes;           // bytes of treeInstanceIds (freed when the tile's 3D content changes)
        // 3D layers (Claude 2026-12-07, OOM + loading fix): uploaded only in 3D mode, freed when 3D is left. A tile's
        // flat and 3D copies share one gpuId, so the 3D ids remember WHICH arrays they were made from.
        Object token3dFor;      // NativeMapGeometry.token3d whose 3D layers these GPU ids hold (step 2: copies share it)
        boolean releaseSent;    // TileStore was told once that this token is on the GPU (it then drops the Java copy)
        Object reloadAskedFor;  // token whose re-read TileStore was asked for (GPU lost a released tile's 3D layers)
        long bytes3d;
        boolean ready3d;   // every 3D layer of token3dFor is on the GPU (3D preload gate, 2026-12-07)
        boolean lateBuildings;   // horizon section: drawn before its 3D layers were on the GPU, so its buildings rise in
        long riseStart;          // System.nanoTime() when those buildings first drew (0 = not yet)
        BuildingFootprints footprints;   // flat-map fill/outline taken from the geometry once built (Java arrays freed after upload)
        boolean footprintsUploaded;
        boolean drawFootprints;   // set by prepare(): this frame's draw includes the building fill/outline
        IosRoadStyles orderStyles;
        float orderZoom = Float.NaN;
        Object orderDetailed;
        int[] polygons, roads, surfaces, detailed;

        // Purpose: reuse style-sorted index arrays across camera-only redraws.
        // Invocation: resident Apple-color tile before draw; exact zoom/style identity invalidates.
        // Contract: stable original tie order, primitive indices only; never retain tile/path arrays.
        // Visual: identical draw order and zoom-dependent styles. Verification: host stable-sort check.
        void prepareOrder(NativeMapGeometry g, IosRoadStyles styles, float z) {
            if (orderStyles == styles && Float.floatToIntBits(orderZoom) == Float.floatToIntBits(z) && orderDetailed == g.detailed) return;
            orderDetailed = g.detailed;   // a tile's 3D copy (same gpuId) brings a different detailed array
            polygons = TileDrawOrder.sorted(g.polygons.length, i -> styles.appleOrder(g.polygons[i].style, g.polygons[i].variant, z));
            roads = TileDrawOrder.sorted(g.roads.length, i -> styles.appleOrder(g.roads[i].style, g.roads[i].variant, z));
            surfaces = TileDrawOrder.sorted(g.surfaces.length, i -> styles.appleOrder(g.surfaces[i].style, g.surfaces[i].variant, z));
            detailed = TileDrawOrder.sorted(g.detailed.length, i -> g.detailed[i].style < 0 ? -1
                    : styles.appleOrder(g.detailed[i].style, g.detailed[i].variant, z));
            orderStyles = styles; orderZoom = z;
        }
    }
    // Upload budget (Claude 2026-12-01 perf): phone trace showed 40-144 ms frames exactly when several new tiles
    // (avg 1.3 MB, up to 5.4 MB of vertices) were first drawn in one frame. A frame now uploads new tiles only
    // until 4 ms of measured upload work is spent; at least one piece progresses even when it exceeds 4 ms.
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
    // Purpose: one ready-only geometry authority, including tree and late/LOD work.
    // Invocation: all current* helpers; explicit eviction and confirmed EGL loss.
    // Contract: GL-thread confined; dedicated backend deletion remains native.
    // Verification: production job-owner JVM tests plus native real-data checks.
    private final GpuUploadJobs geometryJobs = new GpuUploadJobs(this::uploadJobLog, id -> remove(owner, id));
    private void uploadJobLog(String line) { DiagLog.log(line + " s=" + uploadSession); }
    private int width, height;
    private boolean failed;
    // Purpose: one live terrain choice for the whole GL frame, including flat-copy
    // suppression and model bases. Invocation: MODE_3D + TESTAPP_TERRAIN (default 1).
    // Contract: toggle uses retained buffers; MAP and Flyover stay on their old paths.
    // Visual: raised ground and sections; 0 restores flat terrain/model placement.
    // Verification: host geometry/shader checks; no phone rendering claim.
    private boolean terrain;
    private boolean groundRelative = true;

    private final MapRoadLabels roadLabels;
    NativeGpuRenderer(android.content.Context context, Consumer<String> failure) {
        this.failure = failure;
        roadLabels = new MapRoadLabels(context);
        glHint = new GlPerfHint(context);
    }
    private final GlPerfHint glHint;   // ADPF frame hint for this GL thread (GlPerfHint, 2026-12-08)
    /** Purpose: frame-boundary selection and isolated geometry telemetry for step 1.
     * Invocation: outer GL callback, context creation and Activity status observer.
     * Contract: Current and successfully probed ordinary/coherent pools are eligible. Requested revision is immutable for a callback;
     * switching never reuploads residents. Callbacks post UI status via NativeMapView.
     * Geometry timing includes JNI preparation/copy/API; excludes nav/glass/swap/textures.
     * Verification: host selection/schema and Java parsing; phone interaction deferred.
     */
    private final long uploadSession = System.nanoTime();
    private long uploadFrame, uploadContext, uploadRevision = -1, uploadPreviousStart;
    private int uploadRequested;
    private int uploadActive;
    private boolean ordinaryPoolAvailable, persistentPoolAvailable, sharedContextAvailable, hardwareBufferAvailable, geometryPressure;
    private long geometryStatsAt;
    private long geometryCapacityDefers;
    private long geometryPressureBytes;
    private long geometryBytesFrame, geometryNanosFrame, treeSetupNanosFrame;
    // Actual adopted backend, independent of the requested method and mixed residency.
    private final long[] geometryMethodBytes = new long[5], geometryMethodNanos = new long[5];
    private volatile Consumer<String> uploadStatusListener;
    private volatile String uploadStatus;
    void setUploadStatusListener(Consumer<String> listener) {
        uploadStatusListener = listener;
        String status = uploadStatus;
        if (listener != null && status != null) listener.accept(status);
    }

    private void selectUploadMethod(com.iosmaps.rea.flyover.FlyoverRules.UploadSelection selection) {
        if (uploadRevision == selection.getRevision()) return;
        int previous = uploadRequested;
        uploadRequested = selection.getMethod(); uploadRevision = selection.getRevision();
        int[] candidates = GpuUploadMethod.candidates(uploadRequested);
        uploadActive = 0;
        for (int i = 0; i < candidates.length; i++) {
            if (candidates[i] == 0 || (candidates[i] == 1 && ordinaryPoolAvailable)
                    || (candidates[i] == 2 && persistentPoolAvailable) || (candidates[i] == 3 && sharedContextAvailable)
                    || (candidates[i] == 4 && hardwareBufferAvailable)) {
                uploadActive = candidates[i]; break;
            }
            DiagLog.log("guFallback v=1 s=" + uploadSession + " c=" + uploadContext + " rev=" + uploadRevision
                    + " method=" + candidates[i] + " next=" + candidates[i + 1]
                    + " reason=probe-failed");
        }
        DiagLog.log("guSwitch v=1 s=" + uploadSession + " c=" + uploadContext + " rev=" + uploadRevision
                + " old=" + previous + " requested=" + uploadRequested + " active=" + uploadActive + " origin=" + selection.getOrigin()
                + " reason=" + (uploadRequested == uploadActive ? "selected" : "fallback"));
        uploadStatus = "GPU upload: " + GpuUploadMethod.NAMES[uploadRequested] + " → " + GpuUploadMethod.NAMES[uploadActive]
                + (uploadRequested == uploadActive ? "" : " (fallback)");
        Consumer<String> listener = uploadStatusListener;
        if (listener != null) listener.accept(uploadStatus);
    }

    private void reportUploadCapabilities(EGLConfig config) {
        // Extension exposure is evidence only; method 1 has a separate isolated core-GLES probe.
        String extensions = " " + android.opengl.GLES30.glGetString(android.opengl.GLES30.GL_EXTENSIONS) + " ";
        DiagLog.log("guCap v=1 s=" + uploadSession + " c=" + uploadContext + " build=" + BuildConfig.DIAGNOSTIC_BUILD_ID
                + " model=" + android.os.Build.MODEL + " sdk=" + android.os.Build.VERSION.SDK_INT + " eligible=0");
        for (int name : new int[]{android.opengl.GLES30.GL_VENDOR, android.opengl.GLES30.GL_RENDERER, android.opengl.GLES30.GL_VERSION})
            DiagLog.log("guCap v=1 s=" + uploadSession + " c=" + uploadContext + " name=" + name
                    + " value=" + android.opengl.GLES30.glGetString(name));
        EGL10 egl = (EGL10) javax.microedition.khronos.egl.EGLContext.getEGL();
        EGLDisplay display = egl.eglGetCurrentDisplay();
        int[] id = new int[1];
        boolean hasId = egl.eglGetConfigAttrib(display, config, EGL10.EGL_CONFIG_ID, id);
        DiagLog.log("guCap v=1 s=" + uploadSession + " c=" + uploadContext + " egl=" + egl.eglQueryString(display, EGL10.EGL_VERSION)
                + " config=" + (hasId ? id[0] : -1) + " storage=" + extensions.contains(" GL_EXT_buffer_storage ")
                + " external=" + extensions.contains(" GL_EXT_external_buffer ") + " functions=per-method probe=separate");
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
        abandon(); failed = false;
        glass.contextLost();
        nav.contextLost();
        try {
            System.loadLibrary("iosmaps_renderer");
            owner = create(() -> { Runnable again = renderAgain; if (again != null) again.run(); });
        }
        catch (RuntimeException | UnsatisfiedLinkError error) { fail(error); }
        uploadContext++; uploadRevision = -1;
        geometryJobs.contextLost(uploadContext);
        ordinaryPoolAvailable = persistentPoolAvailable = sharedContextAvailable = hardwareBufferAvailable = false;
        geometryPressure = false; geometryCapacityDefers = 0;
        geometryPressureBytes = 0;
        if (owner != 0 && !failed) {
            reportUploadCapabilities(config);
            String result = probeGeometry(owner, 1);
            ordinaryPoolAvailable = "ok".equals(result);
            uploadJobLog("guCap v=1 c=" + uploadContext + " method=1 functions=core probe=" + result.replace(' ', '_'));
            result = probeGeometry(owner, 2);
            persistentPoolAvailable = "ok".equals(result);
            uploadJobLog("guCap v=1 c=" + uploadContext + " method=2 flags=write,persistent,coherent fill=array-copy probe=" + result.replace(' ', '_'));
            // Method 3: worker thread with a second EGL context sharing this one (dedicated buffers, fence adopt).
            result = probeGeometry(owner, 3);
            sharedContextAvailable = "ok".equals(result);
            uploadJobLog("guCap v=1 c=" + uploadContext + " method=3 storage=dedicated fill=shared-context-worker probe=" + result.replace(' ', '_'));
            // Method 4: AHardwareBuffer BLOB slabs imported via GL_EXT_external_buffer, persistent map, CPU writer.
            result = probeGeometry(owner, 4);
            hardwareBufferAvailable = "ok".equals(result);
            uploadJobLog("guCap v=1 c=" + uploadContext + " method=4 storage=ahb-blob flags=write,persistent,coherent fill=array-copy probe=" + result.replace(' ', '_'));
        }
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
    // Coherent vector replacements reserve the existing fade layer exclusively, render both cohorts
    // with the live camera, and blend once after incoming detail/buildings. Timeout/Flyover keep tile fades.
    // Visual: parent clips stay while detail loads, with the original Y-up mapping.
    // Verification: host submission/translation tests; device frame timing pending.
    // Frosted glass under the round nav buttons (GlassBlurPass): blurred last, after the road names, on every frame.
    final GlassBlurPass glass = new GlassBlurPass();
    final NavGlLayer nav = new NavGlLayer();
    // Purpose/Invocation: one camera instant for map, navigation and glass, per GL callback.
    // Contract: capture scene once; holdOrSwitch may replace tiles but copies this camera.
    // Visual: map-pinned navigation is composited before the glass backdrop is sampled.
    // Verification: projection JVM test and javac; device presentation not exercised.
    @Override public void onDrawFrame(GL10 gl) {
        long hintStart = System.nanoTime();
        long interval = uploadPreviousStart == 0 ? 0 : hintStart - uploadPreviousStart;
        uploadPreviousStart = hintStart; uploadFrame++;
        geometryBytesFrame = geometryNanosFrame = treeSetupNanosFrame = 0;
        java.util.Arrays.fill(geometryMethodBytes, 0); java.util.Arrays.fill(geometryMethodNanos, 0);
        uploadedThisFrame = 0; deferredThisFrame = 0; freshNanosFrame = residentNanosFrame = freshTilesFrame = 0;
        uploadNanosFrame = stencilNanosFrame = directNanosFrame = 0; uploadPiecesFrame = 0; treeNanosFrame = 0;
        com.iosmaps.rea.flyover.FlyoverRules.UploadSelection selection = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.getUploadSelection();
        Scene callbackScene = scene;
        boolean completed = false;
        try { selectUploadMethod(selection); drawFrameBody(gl, callbackScene); completed = true; }
        finally {
            if (owner != 0 && !failed) {
                long[] memory = finishGeometryFrame(owner);
                if (memory != null) {
                    geometryCapacityDefers = memory[14];
                    // Already-retired bytes are awaiting their fence, not another
                    // reason to evict the cache again while that fence is pending.
                    geometryPressureBytes = Math.max(0, memory[15] - memory[2]);
                    geometryPressure = geometryPressureBytes > 0;
                    if (memory[8] != 0 && renderAgain != null) renderAgain.run();
                    if (hintStart - geometryStatsAt >= 1_000_000_000L) {
                        geometryStatsAt = hintStart;
                        uploadJobLog("guPool v=1 c=" + uploadContext + " committed=" + memory[0] + " live=" + memory[1]
                                + " retired=" + memory[2] + " alloc=" + memory[3] + " updates=" + memory[4]
                                + " maps=" + memory[5] + " unmaps=" + memory[6] + " reuse=" + memory[7]
                                + " pending=" + memory[8] + " error=" + memory[9]
                                + " copied=" + memory[10] + " workerNs=" + memory[11] + " submitted=" + memory[12]
                                + " wakeErrors=" + memory[13] + " capacityDefers=" + memory[14] + " shortfall=" + memory[15]
                                + (memory.length >= 20 ? " sharedSubmitted=" + memory[16] + " sharedAdopted=" + memory[17]
                                        + " sharedFailed=" + memory[18] + " ahbSlabs=" + memory[19] : ""));
                    }
                }
            }
            long wall = System.nanoTime() - hintStart;
            DiagLog.frame(uploadSession, uploadFrame, uploadContext, selection.getRevision(), selection.getMethod(),
                    callbackScene == null ? -1 : callbackScene.mode, (hintStart - uploadSession) / 1000, interval / 1000,
                    wall / 1000, geometryBytesFrame, geometryNanosFrame / 1000, treeSetupNanosFrame / 1000,
                    !completed || failed ? 2 : owner == 0 || width <= 0 || height <= 0 ? 1 : 0,
                    geometryMethodBytes, geometryMethodNanos);
            glHint.report(wall);
        }
    }
    private void drawFrameBody(GL10 gl, Scene s) {
        NavGlLayer.DrawList navigation = nav.snapshot();
        drawMapFrame(gl, s);
        if (failed || owner == 0 || width <= 0 || height <= 0) return;
        try { nav.draw(s, navigation, width, height, labelCamera); }   // same camera that produced this frame's building depth
        catch (RuntimeException error) { DiagLog.log("iosnav gl-layer failed: " + error); fail(error); return; }
        glass.draw(width, height, s == null ? 3f : s.density);
    }

    private void drawMapFrame(GL10 gl, Scene value) {
        if (failed || owner == 0 || width <= 0 || height <= 0) return;
        try {
            long started = System.nanoTime();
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
                if (holdMode != value.mode) { resetSceneHold(); holdMode = value.mode; }
                if (live != null && live.hasGpuTiles()) live.glReleaseAll(liveGl);
                copyCamera(owner, labelCamera);
                if (raster != null) raster.draw(value, labelCamera);
                return;
            }
            double terrainKey = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TERRAIN", 1d);
            terrain = value.mode == NativeMapView.MODE_3D && terrainKey > 0d;
            // 1 = buildings, trees and bridges stand on the flat map (user 2026-12-05: objects floated);
            // 2 = absolute sea-level heights (only right once the ground itself is hilly).
            groundRelative = terrainKey < 1.5d;
            frame++;
            IosRoadStyles styles = IosRoadStyles.loaded();
            float z = (float) (Math.log(16.0 * value.unit / value.density) / Math.log(2));
            // No-flash hand-over (Claude 2026-12-01, user: "noticeable flash when it switches from one tile to the next";
            // build-11 log: 125 tile-frames where a chosen tile was still uploading and drew NOTHING -> bare land).
            // Like Apple's pending scene, keep showing what was on screen there until the new tile is GPU-ready:
            // a tile that can't draw yet is replaced by last frame's drawn tiles, clipped to its area.
            // Tile cross-fade (on by default, live key TESTAPP_TILE_FADE_MS). Pass 1 draws fading tiles opaque
            // into the offscreen layer; pass 2 below shows their predecessors; pass 3 blends the layer over them.
            // Tile fade-in ON by default again (user 2026-12-03 "make tiles fade in"; builds 9-10 user liked it, felt no lag).
            // Live key TESTAPP_TILE_FADE_MS (default 300 ms, 0 = off) via the existing rules reader: no rebuild to tune/disable.
            double fadeMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TILE_FADE_MS", 300d);
            sceneFadeEnabled = Double.isFinite(fadeMs) && fadeMs > 0d;
            fadeNs = sceneFadeEnabled ? Math.max(1L, (long) (Math.min(fadeMs, 5000d) * 1_000_000d)) : FADE_NS;
            // OOM fix (Claude 2026-12-07): leaving 3D frees every tile's 3D GPU buffers (Map/Flyover never draw them), and at
            // critical heap pressure the held/fading old tiles are let go (they kept tile objects alive outside TileStore).
            if (value.mode != NativeMapView.MODE_3D && lastMode3d) release3dAll();
            lastMode3d = value.mode == NativeMapView.MODE_3D;
            if (TileStore.pressureLevel() >= 2 && (complete != null || transitionFrom != null || prevTiles != null || !fades.isEmpty())) {
                resetSceneHold(); perfPressureResets++;
            }
            value = holdOrSwitch(value);
            long now = System.nanoTime(); // sample after holdOrSwitch can commit the shared transition start
            // Flyover photo ground (NativeMapView.flyoverSatelliteGround): the raster replaces the vector ground, so
            // vector tile fades are off (their layer would blend the standard map over the photos).
            boolean satGround = value.mode == NativeMapView.MODE_FLYOVER && live != null && raster != null
                    && value.satelliteTiles != null && value.satelliteTiles.length > 0 && NativeMapView.flyoverSatelliteGround();
            boolean tileFade = !satGround && sceneFadeEnabled && transitionFrom == null && (value.demand == null || holdReleased
                    || value.mode == NativeMapView.MODE_FLYOVER);
            if (!tileFade) fades.clear();
            if (transitionFrom != null) drawOutgoingScene(new Scene(value, transitionFrom), styles, z);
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
            // Empty-frame trace (Claude 2026-12-08, video 07:38 ~0:03: one frame of street labels on bare cream during a
            // zoom-out). Counts frames whose map pass drew no tile at all, split by whether the scene even had tiles,
            // and whether an outgoing fade picture was under it. gl line: emptyFrames / emptyScene / emptyNoFade.
            if (drawn.isEmpty()) {
                if (value.tiles.length == 0) perfEmptyScene++; else perfEmptyFrames++;
                if (transitionFrom == null) perfEmptyNoFade++;
            }
            // Purpose: keep Map flat, draw iOS style-73 raised buildings only in 3D, and keep Flyover separate.
            // Invocation: every GL frame after the flat map tiles, using the button-selected scene mode.
            // Contract: leaving Flyover releases its GPU tiles; the 3D pass ends by restoring depth state.
            // Visual: MAP has no raised buildings; 3D has vector buildings; FLYOVER has photo-3D.
            // Verification: mode source/log and Java parse; updated phone UI remains unbuilt and untested.
            LiveFlyover live = this.live;
            boolean liveAgain = false;
            if (value.mode == NativeMapView.MODE_FLYOVER && live != null) {
                // TILE-HEIGHT REWORK (2026-12-07): satellite photos are a flat raster at z = 0 under Flyover meshes that have real heights,
                // so photo ground and Flyover terrain can visibly step at coverage edges. Drape the raster on terrain.
                if (satGround) {   // opaque photo ground over the vector pass; drawLive restores the native GL state
                    copyCamera(owner, labelCamera);
                    raster.draw(value, labelCamera);
                    android.opengl.GLES30.glEnable(android.opengl.GLES30.GL_BLEND); android.opengl.GLES30.glBlendFunc(android.opengl.GLES30.GL_SRC_ALPHA, android.opengl.GLES30.GL_ONE_MINUS_SRC_ALPHA);
                }
                liveAgain = live.glFrame(new LiveFlyover.Cam(value.x, value.y, value.unit, value.pitch, value.bearing, width, height), liveGl);
            } else {
                if (live != null && live.hasGpuTiles()) live.glReleaseAll(liveGl);
                if (value.mode == NativeMapView.MODE_3D) {
                    drawDetailedPass(value, drawn);
                    drawBuildingPass(value, withKeptBuildings(value, drawn));
                    countPending3d(value);
                }
            }
            boolean animating = transitionFrom != null;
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
            if (transitionFrom != null) {
                float t = Math.min(1f, (now - transitionStart) / (float) fadeNs);
                // The retained layer already contains old ground, detail and buildings. Blend it once,
                // using a screen scissor, so tall buildings crossing tile boundaries are not clipped away.
                setPitch(owner, 0f); setBearing(owner, 0f);
                float extent = Math.max(width, height);
                composite(owner, 1f - FADE_EASE.getInterpolation(t), 0, height, extent,
                        0, 0, width / extent, height / extent);
                setPitch(owner, value.pitch); setBearing(owner, value.bearing);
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
            boolean labelsAgain;
            android.os.Trace.beginSection("map.labels.draw");
            try { labelsAgain = roadLabels.draw(value, drawn, width, height, z, labelCamera, depthVersion); }
            finally {
                android.os.Trace.endSection();
                long labelsSpent = System.nanoTime() - labelsStarted;
                perfLabelNanos += labelsSpent; perfLabelMax = Math.max(perfLabelMax, labelsSpent);
            }
            if (labelsAgain) perfLabelAgain++;
            perf(started, value.tiles.length);
            Runnable again = renderAgain;
            if ((deferredThisFrame > 0 || animating || liveAgain || labelsAgain || buildingRising) && again != null) again.run();
            Iterator<Map.Entry<Long, Cached>> entries = cache.entrySet().iterator();
            // Purpose: make enough space for a pending large job, rather than
            // retiring one empty/small tile per callback indefinitely.
            // Invocation: post-draw pressure sweep; native shortage arrives in finally.
            // Contract: all frame/held/fade consumers remain protected. Retirement
            // stays fence-gated; the native ledger rechecks actual reclaimed space.
            // CPU queue saturation never requests GPU eviction. No larger frame budget.
            // Verification: large-job and small-job fence recovery host cases.
            while ((cache.size() > GPU_TILES || gpuBytes > GPU_BUDGET_BYTES || trimRequested || geometryPressure) && entries.hasNext()) {
                Cached item = entries.next().getValue();
                if (item.frame == frame) continue;
                long releasedBytes = item.bytes;
                evict(item);
                entries.remove(); perfEvicted++;
                geometryPressureBytes = Math.max(0, geometryPressureBytes - releasedBytes);
                geometryPressure = geometryPressureBytes > 0;
            }
            if (trimRequested) { trimRequested = false; DiagLog.log("memTrim v=1 gpu gpuMB=" + (gpuBytes >> 20) + " gpuTiles=" + cache.size()); }
        } catch (RuntimeException error) { fail(error); }
    }
    private void evict(Cached item) {
        geometryJobs.cancelPending(item.gpuId, GpuUploadJobs.PATH);
        item.paths.forEachValue(geometryJobs::retire);
        if (item.buildingsId != 0) geometryJobs.retire(item.buildingsId);
        if (item.terrainBuildingsId != 0) geometryJobs.retire(item.terrainBuildingsId);
        if (item.detailedIds != null) for (long id : item.detailedIds) if (id != 0) geometryJobs.retire(id);
        if (item.treeInstanceIds != null) for (long id : item.treeInstanceIds) if (id != 0) geometryJobs.retire(id);
        if (item.groundId != 0) remove(owner, item.groundId);
        gpuBytes -= item.bytes;
    }
    // Purpose (Claude 2026-12-07, OOM fix): Android onTrimMemory -> next frame drops every GPU tile not drawn in it
    // (MapLibre Renderer::reduceMemoryUse; iOS didReceiveMemoryWarning -> TextureManager::purge). Any thread.
    private volatile boolean trimRequested;
    void trimMemory() { trimRequested = true; Runnable again = renderAgain; if (again != null) again.run(); }
    private boolean lastMode3d;
    private long perfPressureResets, perf3dReleasedMB;
    /** Frees the 3D-only GPU buffers of every resident tile (GL thread, on leaving 3D). Flat buffers stay. */
    private void release3dAll() {
        long freed = 0;
        for (Cached item : cache.values()) {
            geometryJobs.cancelPending(item.gpuId, GpuUploadJobs.BUILDING);
            if (item.buildingsId != 0) { geometryJobs.retire(item.buildingsId); item.buildingsId = 0; }
            if (item.terrainBuildingsId != 0) { geometryJobs.retire(item.terrainBuildingsId); item.terrainBuildingsId = 0; }
            if (item.detailedIds != null) for (long id : item.detailedIds) if (id != 0) geometryJobs.retire(id);
            if (item.treeInstanceIds != null) {
                for (long id : item.treeInstanceIds) if (id != 0) geometryJobs.retire(id);
                item.treeInstanceIds = null; item.bytes -= item.treeBytes; gpuBytes -= item.treeBytes; item.treeBytes = 0;
            }
            if (item.groundId != 0) { remove(owner, item.groundId); item.groundId = 0; }
            item.detailedIds = null; item.token3dFor = null; item.ready3d = false; item.releaseSent = false;
            item.buildingMaterials = null; item.buildingColours = null;
            item.bytes -= item.bytes3d; gpuBytes -= item.bytes3d; freed += item.bytes3d; item.bytes3d = 0;
        }
        perf3dReleasedMB += freed >> 20;
        DiagLog.log("mem3d v=1 released3dMB=" + (freed >> 20) + " gpuMB=" + (gpuBytes >> 20));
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
    private long perfHoldMixed;   // frames the old view was kept whole because the new plan was a per-tile mix
    private long perfCoverFades, perfEmptyFrames, perfEmptyScene, perfEmptyNoFade;
    private long perfHoldWaitTiles, perfHoldDataWaitTiles, perfHoldGpuWaitTiles, perfHoldTargets, perfSceneFades;

    /** Purpose: wait for the desired visible cohort, not a resolved list containing ready fallbacks.
     * Invocation: one pre-pass per vector GL frame; required exact data and prepare's full GPU readiness
     * must both pass before promotion. CPU/name arrivals do not restart a target's monotonic deadline.
     * Contract: TESTAPP_SCENE_HOLD_MS (1500, 0 disables) releases a pending generation once; uploads retain
     * their existing budget. Superseding targets discard pending membership, never freeze the camera.
     * Uncovered pan edges draw incoming fallbacks below the retained cohort. Startup/timeout remains progressive.
     * Visual: zoom replacement has one shared TESTAPP_TILE_FADE_MS (300) clock, including 3D geometry.
     * Verification: source/parser and host invariant checks; phone pixels, timing and memory remain untested. */
    private Tile[] complete;
    private Tile[] transitionFrom;
    private Object holdTarget;
    private long holdSince, transitionStart;
    private int holdMode = -1;
    private boolean holdAppleColors, holdReleased, holdComplete, sceneFadeEnabled;
    private Scene holdOrSwitch(Scene incoming) {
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
    private Tile[] heldTiles(Scene incoming) {
        java.util.ArrayList<Tile> held = new java.util.ArrayList<>(complete.length + 4);
        java.util.List<Tile> completeList = java.util.Arrays.asList(complete);
        for (Tile t : incoming.tiles) if (!coveredBy(t, completeList)) held.add(t);   // ready or not: per-tile no-flash path
        java.util.Collections.addAll(held, complete);
        return held.toArray(new Tile[0]);
    }
    /** Purpose/Invocation: compare presented cohorts before starting a shared transition.
     * Contract: metadata-only copies retain gpuId; names cannot restart identical geometry/clips.
     * Verification: actual publication/caller review and host source checks; UI pending. */
    private static boolean sameTiles(Tile[] a, Tile[] b) {
        if (a == b) return true;
        if (a == null || b == null || a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) {
            Tile x = a[i], y = b[i];
            if (x.geometry.gpuId != y.geometry.gpuId || x.x != y.x || x.y != y.y || x.span != y.span
                    || x.left != y.left || x.top != y.top || x.right != y.right || x.bottom != y.bottom) return false;
        }
        return true;
    }
    /** Purpose: retain the entire outgoing vector scene in the existing depth-backed fade layer.
     * Invocation: shared scene transition before incoming base/detail/building passes on the default target.
     * Contract: reuse retained uploads and native begin/endLayer; no new targets, decoding or IO. Incoming
     * depth stays on the default target for labels; current camera/style are used for both cohorts.
     * Visual: ground, detailed surfaces and raised buildings fade on one clock, with no tile-sized masks.
     * Verification: native layer/depth source contract and Java parsing; GPU/UI presentation untested. */
    private void drawOutgoingScene(Scene outgoing, IosRoadStyles styles, float z) {
        beginLayer(owner, width, height);
        begin(owner, width, height); // opaque ground, with the layer's own depth/stencil attachment
        java.util.ArrayList<Tile> drawn = new java.util.ArrayList<>(outgoing.tiles.length);
        for (Tile t : outgoing.tiles) {
            if (render(t, outgoing, styles, z)) drawn.add(t); else perfFadeUnderMiss++;
        }
        if (outgoing.mode == NativeMapView.MODE_3D) {
            drawDetailedPass(outgoing, drawn); drawBuildingPass(outgoing, drawn);
        }
        endLayer(owner);
        begin(owner, width, height);
    }
    /** Purpose/Invocation: discard presentation references on context loss or mode/palette changes.
     * Contract: no GPU calls; old names cannot seed a new context's fade. Verification: lifecycle source review. */
    private void resetSceneHold() {
        complete = transitionFrom = null; holdTarget = null; holdSince = transitionStart = 0;
        holdReleased = holdComplete = false; holdMode = -1;
        lastDrawn = java.util.Collections.emptyList(); prevTiles = null; prevGeometries.clear(); fades.clear();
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
        NativeMapGeometry g = tile.geometry;
        Cached item = cache.get(g.gpuId);
        boolean fresh = item == null || !item.uploaded;
        if (item == null) { item = new Cached(g.gpuId); cache.put(g.gpuId, item); }
        item.frame = frame;
        // Codex #2 (Claude 2026-12-01): a new tile is sent path by path under a measured 4 ms admission budget across
        // all tiles, and drawn once every path is resident. Before, a whole tile (up to 5.4 MB) went up in one frame.
        if (fresh) {
            if (!uploadSome(item, g)) { deferredThisFrame++; return false; }
            item.uploaded = true;
        }
        // 3D layers only in 3D mode (Claude 2026-12-07): before, every mode uploaded them and a Map tile waited for 3D
        // meshes it never draws (~18 MB GPU/tile, phone log). In 3D the tile still appears together with its buildings.
        if (s.mode == NativeMapView.MODE_3D && !upload3d(item, g)) {
            deferredThisFrame++;
            // Horizon sections (Claude 2026-12-08, user: "it's ok to load new 3D buildings in sections at the horizon ...
            // you shouldn't make the ones in front of you disappear"). A far tile (depthScale below
            // TESTAPP_SECTION_SCALE, default 0.5 = over twice as far as the screen centre) no longer holds the whole view:
            // it draws flat now and its buildings rise in when uploaded (Apple patent US20140071119: newly shown areas'
            // buildings rise and fade in instead of popping). Near tiles still wait so the view appears together.
            if (!(depthScale(s, tile) < com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_SECTION_SCALE", 0.5d))) return false;
            item.lateBuildings = true; perfSectionTiles++;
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
                // Native current keeps immutable rebuild bytes; the footprint disk
                // cache/legacy buildings remain the source after actual eviction.
                boolean adopted = (footprints.fill.vertexCount() == 0 || sourceAdopted(item.paths.get(footprints.fill.gpuId)))
                        && (footprints.outline.vertexCount() == 0 || sourceAdopted(item.paths.get(footprints.outline.gpuId)));
                if (adopted) {
                    item.footprintsUploaded = true;
                    footprints.fill.releasePacked(); footprints.outline.releasePacked();
                }
            }
        }
        item.drawFootprints = footprints != null;
        return true;
    }

    private void drawPrepared(Tile tile, Scene s, IosRoadStyles styles, float z, NativeMapGeometry g, Cached item,
                              BuildingFootprints footprints) {
        float unit = (float) (s.unit * tile.span);
        lodTilePx = unit * depthScale(s, tile);   // on-screen tile width at its real distance: picks path distance copies
        float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
        float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
        if (s.appleColors && styles != null) item.prepareOrder(g, styles, z);
        // 3D ground first, then the flat map's water/landcover/roads/paths over it (see drawDetailedTile).
        // groundUnder (Claude 2026-12-07, user: cemetery beige again in 3D): the ground already carries the land-use and
        // land-cover colours, so their flat fills (e.g. style 2947 #fff6e3 over the cemetery) are skipped on top of it;
        // water, roads and paths still draw over the ground.
        boolean groundUnder = terrain && s.mode == NativeMapView.MODE_3D && styles != null && detailedReady(item, g)
                && drawDetailedTile(s, tile, styles, z, item, 1) > 0;
        // Purpose: replace only the same detailed source records in 3D, never roads
        // beneath a bridge. Contract: MAP/Flyover and older XY-only streams unchanged.
        // Visual: no duplicate flat bridge/paint. Verification: real-tile source checks.
        boolean far = terrain && g.detailed.length > 0 && !nearDetail(s, tile);
        if (far) perfFarFlat++;
        // && detailedReady: a horizon section (prepare) may draw before its 3D layers are up; it then uses the flat layers.
        boolean detailed3d = terrain && g.detailed.length > 0 && !far && detailedReady(item, g);
        // Purpose: draw matched Apple landcover from full feature attrs before higher-order water.
        // Invocation: one resident tile in Apple-colors mode; current-colors mode omits these new fills.
        // Contract: reuse stable PID104 index order; paths and tile geometry remain immutable.
        // Visual: parks, sand and other native polygon colors use conditional PID92.
        // Verification: real-tile/STYL host comparison; Android pixels pending.
        // Flat ground first (Claude 2026-12-07, user: Map mode cemetery beige when zoomed in): the style-58 ground surface
        // (100=3 PINETerrain, style 7263) covers the whole tile and is #e7e1dc from z16; drawn after the land fills it
        // painted over every park/cemetery green (host: s58 14/4828/6161 -> SURF 7263 z14 f9f5ed, z16 e7e1dc). Like 3D,
        // the ground goes under the land fills; the surfaces loop below skips it.
        if (!detailed3d && !groundUnder && styles != null) {
            for (int i = 0; i < g.surfaces.length; i++) {
                NativeMapGeometry.SurfaceGroup surface = g.surfaces[s.appleColors ? item.surfaces[i] : i];
                if (!Integer.valueOf(3).equals(surface.attrs.get(100))) continue;
                int color = s.appleColors ? styles.appleFill(surface.style, surface.variant, z) : styles.fill(surface.style, z);
                if ((color >>> 24) != 0) path(item, surface.path, tile, tx, ty, unit, 0, color, 0, 0, 0, 0);
            }
        }
        // Close-up 3D outlines (Claude 2026-12-07, user: park edges by the sidewalk jagged/wavy when zoomed in). Apple ships
        // the ground raster (~1-2 m squares) only at z14/z15; a closer tile borrows its ancestor's (span > 1), so a straight
        // park edge becomes a magnified staircase (host: s58 14/4828/6161 raster vs our 4-tap blend, /tmp/cem/park-cmp.png).
        // iOS has no raster there and draws exact shapes. So over a borrowed raster, draw the land fills from their real
        // outlines (the Map-mode set, mapVariant) on top of the ground; water, roads and paths still draw after them.
        // Gate on the view zoom, not only span (95ad6d4 phone test still wavy): base style-1 tiles stop at z14 (manifest
        // zoom ranges ... 12, 14), so close up the app draws z14 tiles with their OWN raster (log: every upload cell=1/0/0)
        // magnified 32-64x. iOS stops using the raster from z16 (ch155 only at z14/z15), so switch to outlines there.
        boolean outlinesOverGround = groundUnder && (g.ground.span > 1 || z >= 16f);
        if (s.appleColors && styles != null && g.polygons.length > 0 && (!groundUnder || outlinesOverGround)) {
            for (int index : item.polygons) {
                NativeMapGeometry.PolygonGroup polygon = g.polygons[index];
                // GROUND-RASTER REWORK (user 2026-12-07): mapVariant keeps Kittyhawk parks/cemeteries green in Map mode only
                // by UN-HIDING the fills iOS hides, until Map mode draws the iOS ground raster; then undo the un-hide:
                // go back to polygon.variant here (see PolygonGroup). The close-up 3D outlines use it too.
                boolean unhide = s.mode == NativeMapView.MODE_MAP || outlinesOverGround;
                int color = styles.appleFill(polygon.style, unhide ? polygon.mapVariant : polygon.variant, z);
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
                if (detailed3d || Integer.valueOf(3).equals(surface.attrs.get(100))) continue;   // ground: drawn first above
                int color = s.appleColors ? styles.appleFill(surface.style, surface.variant, z)
                        : styles.fill(surface.style, z);
                if ((color >>> 24) != 0) path(item, surface.path, tile, tx, ty, unit, 0, color, 0, 0, 0, 0);
            }
            double yc = tile.y + tile.span / 2;
            double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * yc / 4096.0)));
            double metres = tile.span * 40075016.686 / 4096.0 * Math.cos(lat);
            for (NativeMapGeometry.LaneGroup lane : g.lanes) {
                if (detailed3d) continue;
                if (styles.widths(lane.style, z, widths)) path(item, lane.path, tile, tx, ty, unit,
                        (float) (widths[0] / (2 * metres)), lane.color, 0, 0, 0, 0);
            }
        }
        for (NativeMapGeometry.Crosswalk crosswalk : g.crosswalks) {
            if (detailed3d) continue;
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
    /** 3D-mode layers for one tile, same per-frame time budget (Claude 2026-12-07: split from uploadSome so Map mode never
     *  uploads them). terrain on: detailed surfaces + float-Z building mesh; terrain off: legacy building mesh. True = ready. */
    private boolean upload3d(Cached item, NativeMapGeometry g) {
        if (!terrain) {
            if (g.buildings.length > 0 && item.buildingsId == 0) {
                if (uploadPiecesFrame > 0 && uploadNanosFrame >= UPLOAD_TIME_BUDGET_NS) return false;
                item.buildingsId = currentBuildings(item, g.buildings, false, g.token3d);
                if (item.buildingsId == 0) return false;
                long bytes = geometryJobs.bytes(item.buildingsId);
                item.bytes += bytes; item.bytes3d += bytes; gpuBytes += bytes;
            }
            return true;
        }
        // A flat-only copy (same gpuId as its 3D copy, e.g. drawn as a held stand-in) must never undo the 3D upload.
        if (!g.has3d) return true;
        if (item.token3dFor != g.token3d) {   // first 3D upload, or this gpuId now carries different 3D content
            geometryJobs.cancelPending(item.gpuId, GpuUploadJobs.BUILDING);
            if (item.detailedIds != null) for (long id : item.detailedIds) if (id != 0) geometryJobs.retire(id);
            if (item.terrainBuildingsId != 0) { geometryJobs.retire(item.terrainBuildingsId); item.terrainBuildingsId = 0; }
            if (item.buildingsId != 0) { geometryJobs.retire(item.buildingsId); item.buildingsId = 0; }
            if (item.groundId != 0) { remove(owner, item.groundId); item.groundId = 0; }
            item.bytes -= item.bytes3d; gpuBytes -= item.bytes3d; item.bytes3d = 0;
            item.detailedIds = null; item.buildingMaterials = null; item.buildingColours = null;
            item.ready3d = false; item.releaseSent = false; item.token3dFor = null;
            // New 3D content may carry a fuller tree set (a Map-mode base lacks finer tree tiles): re-upload trees.
            if (item.treeInstanceIds != null) {
                for (long id : item.treeInstanceIds) if (id != 0) geometryJobs.retire(id);
                item.treeInstanceIds = null; item.bytes -= item.treeBytes; gpuBytes -= item.treeBytes; item.treeBytes = 0;
            }
            if (g.cpu3dReleased) {
                // Step 2: the Java copy was dropped after an earlier upload and the GPU no longer holds it (evicted).
                // Ask TileStore to re-read the 3D layers (disk cache, else network); draw the tile flat meanwhile.
                if (item.reloadAskedFor != g.token3d) {
                    item.reloadAskedFor = g.token3d; perfReload3d++;
                    java.util.function.Consumer<NativeMapGeometry> cb = on3dMissing;
                    if (cb != null) cb.accept(g);
                }
                return true;
            }
            item.detailedIds = new long[g.detailed.length]; item.token3dFor = g.token3d;
        }
        for (int i = 0; i < g.detailed.length; i++) {
            if (item.detailedIds[i] != 0 || (g.cpu3dReleased && g.detailed[i].vertices.length == 0)) continue;
            if (uploadPiecesFrame > 0 && uploadNanosFrame >= UPLOAD_TIME_BUDGET_NS) return false;
            item.detailedIds[i] = currentDetailed(item, g.detailed[i].vertices, i, g.token3d);
            if (item.detailedIds[i] == 0) return false;
            long bytes = geometryJobs.bytes(item.detailedIds[i]); // authoritative expanded native length
            item.bytes += bytes; item.bytes3d += bytes; gpuBytes += bytes;
        }
        // iOS ground raster (main 2026-12-07, one R8 texture per style-58 tile): 3D-only here, uploaded with the tile's other
        // 3D layers and freed with them (release3dAll / 3D content change). Map mode has no detailed surfaces, so no raster.
        if (g.ground.present() && item.groundId == 0 && g.detailed.length > 0) {
            if (uploadPiecesFrame > 0 && uploadNanosFrame >= UPLOAD_TIME_BUDGET_NS) return false;
            long t = System.nanoTime();
            item.groundId = addGround(owner, g.ground.chapter);
            long bytes = (long) g.ground.width * g.ground.height;
            item.bytes += bytes; item.bytes3d += bytes; gpuBytes += bytes; uploadedThisFrame += bytes;
            uploadNanosFrame += System.nanoTime() - t; uploadPiecesFrame++;
        }
        if (g.terrainBuildings.length > 0 && item.terrainBuildingsId == 0) {
            if (uploadPiecesFrame > 0 && uploadNanosFrame >= UPLOAD_TIME_BUDGET_NS) return false;
            item.terrainBuildingsId = currentBuildings(item, g.terrainBuildings, true, g.token3d);
            if (item.terrainBuildingsId == 0) return false;
            item.buildingMaterials = buildingMaterials(owner, item.terrainBuildingsId);
            item.buildingColours = new int[item.buildingMaterials.length];
            // Material prefetch (Claude 2026-12-07, dark-flash fix): queue every material colour at upload, not at the
            // first draw, so it is usually resolved before the tile's buildings are shown. Non-blocking (TreeAssets worker).
            for (long id : item.buildingMaterials) TreeAssets.INSTANCE.materialColour(id, 16f);
            long bytes = geometryJobs.bytes(item.terrainBuildingsId);
            item.bytes += bytes; item.bytes3d += bytes; gpuBytes += bytes;
        }
        item.ready3d = true;
        if (!g.cpu3dReleased && !item.releaseSent) {   // step 2: all 3D layers are on the GPU -> TileStore drops the Java copy
            boolean adopted = true;
            for (long id : item.detailedIds) if (id != 0) adopted &= sourceAdopted(id);
            if (item.terrainBuildingsId != 0) adopted &= sourceAdopted(item.terrainBuildingsId);
            if (adopted) {
                item.releaseSent = true;
                java.util.function.Consumer<NativeMapGeometry> cb = on3dUploaded;
                if (cb != null) cb.accept(g);
            }
        }
        return true;
    }
    /** Purpose: preserve CPU rebuild sources when adoption bookkeeping disagrees.
     * Invocation: footprint and 3D source-release gates, on the GL owner.
     * Contract: log through the existing uploader and keep drawing; no forced release
     * and no render-thread exception. Recheck adoption on the next normal callback.
     * Verification: host job tests cover ready/adopt separation; Java parser checks callers.
     */
    private boolean sourceAdopted(long id) {
        if (geometryJobs.adopted(id)) return true;
        uploadJobLog("guMismatch v=1 c=" + uploadContext + " id=" + id + " action=retain-source");
        return false;
    }
    // Purpose (Claude 2026-12-07, OOM step 2): GL -> UI notices for TileStore (NativeMapView posts them to the UI thread).
    private volatile java.util.function.Consumer<NativeMapGeometry> on3dUploaded, on3dMissing;
    private long perfReload3d;
    void setTile3dCallbacks(java.util.function.Consumer<NativeMapGeometry> uploaded,
                            java.util.function.Consumer<NativeMapGeometry> missing) {
        on3dUploaded = uploaded; on3dMissing = missing;
    }
    // Purpose (Claude 2026-12-07, user: "buildings appear before the camera tilts"): after each 3D frame, how many of the
    // exact on-screen tiles still lack their 3D layers on the GPU. NativeMapView holds the Map->3D tilt until this is 0.
    private volatile int pending3d;
    private volatile long frames3d;
    int pending3d() { return pending3d; }
    long frames3d() { return frames3d; }
    private void countPending3d(Scene s) {
        int pending = 0;
        for (Tile t : s.required) {
            NativeMapGeometry g = t.geometry;
            Cached c = g == null ? null : cache.get(g.gpuId);
            boolean ready = c != null && (terrain
                    ? g.has3d && c.ready3d && c.token3dFor == g.token3d && !materialsLoading(c)
                    : g.buildings.length == 0 || c.buildingsId != 0);
            if (!ready) pending++;
        }
        pending3d = pending; frames3d++;
    }
    /** 3D preload gate: a tile whose building colours are still downloading is not ready (dark-flash fix 2026-12-07). */
    private static boolean materialsLoading(Cached c) {
        if (c.buildingMaterials == null) return false;
        for (long id : c.buildingMaterials) if (TreeAssets.INSTANCE.materialPending(id)) return true;
        return false;
    }
    private int perfMaterialWait;   // gl line matWaitTiles: tile-frames whose buildings waited for material colours

    // Purpose: draw source XYZ/material/mapping, ordered by PID104 and clipped to
    // each visible tile region (including parent/child coverage), before buildings.
    // Invocation: MODE_3D only. Contract: retained buffers, common camera/depth,
    // fractional stylesheet sampling, no IO/geometry rebuilding on the GL thread.
    // Visual: source-shaped pale bridge deck and elevated paint, with bevel shading.
    // Verification: host data/GLES tests; Android click path remains separate.
    /** The GPU holds this geometry's own detailed surfaces (same 3D content token, same record count) - OOM step 2. */
    private static boolean detailedReady(Cached item, NativeMapGeometry g) {
        return item.detailedIds != null && item.token3dFor == g.token3d && item.detailedIds.length == g.detailed.length;
    }
    private void drawDetailedPass(Scene s, java.util.List<Tile> drawn) {
        if (!terrain) return;
        IosRoadStyles styles = IosRoadStyles.loaded();
        if (styles == null) return;
        float z = (float) (Math.log(16.0 * s.unit / s.density) / Math.log(2));
        for (Tile tile : drawn) {
            Cached item = cache.get(tile.geometry.gpuId);
            if (item == null || !detailedReady(item, tile.geometry)) continue;
            // Far tilted tiles keep only the 3D ground; their flat roads/paths/sidewalks drew in drawPrepared (nearDetail).
            if (s.mode == NativeMapView.MODE_3D && !nearDetail(s, tile)) continue;
            // 3D draws the ground (PINETerrain) first, inside drawPrepared; this pass adds everything else on top.
            drawDetailedTile(s, tile, styles, z, item, s.mode == NativeMapView.MODE_3D ? 2 : 0);
        }
    }

    // Purpose (Claude 2026-12-07, user: paths and roads vanished under the new 3D ground green): one tile's detailed
    // surfaces. which = 0 all, 1 only the ground (PINETerrain, 5=19 100=3), 2 all but the ground. iOS draws the ground
    // first and the map's roads/paths/water over it; 3D now does the same (drawPrepared -> 1 before the flat layers,
    // drawDetailedPass -> 2), so paths with no style-58 road bed (cemetery and park paths) stay visible.
    private int drawDetailedTile(Scene s, Tile tile, IosRoadStyles styles, float z, Cached item, int which) {
        int drawnSurfaces = 0;
        com.iosmaps.rea.flyover.FlyoverRules rules = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        float factor = (float) rules.dbl("TESTAPP_SURFACE_STEEPNESS_FACTOR", 0);
        float minimum = (float) rules.dbl("TESTAPP_SURFACE_STEEPNESS_MIN", 0.05);
        float maximum = (float) rules.dbl("TESTAPP_SURFACE_STEEPNESS_MAX", 0.3);
        {
            NativeMapGeometry g = tile.geometry;
            item.prepareOrder(g, styles, z);
            float unit = (float) (s.unit * tile.span);
            float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
            float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
            double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * (tile.y + tile.span / 2) / 4096.0)));
            double metres = tile.span * 40075016.686 / 4096.0 * Math.cos(lat);
            configureDaVinci(s, tile, unit, z);
            for (int i : item.detailed) {
                DetailedSurface d = g.detailed[i];
                if (d.style < 0 || item.detailedIds[i] == 0) continue;
                boolean ground = Integer.valueOf(3).equals(d.attrs.get(100));
                if ((which == 1 && !ground) || (which == 2 && ground)) continue;
                // Purpose: fetched ordinary-day white/zoom alpha, with original
                // source stripe direction retained. Loading/failure keeps old white.
                // Verification: actual DvMt PNG has 960 transparent/960 white pixels;
                // stripe phase is retained pending native UV image comparison.
                boolean crosswalk = Integer.valueOf(11).equals(d.attrs.get(100));
                int nativePaint = crosswalk ? TreeAssets.INSTANCE.materialColour(1225542048598196477L, z) : 0;
                int color = crosswalk ? (nativePaint != 0 ? nativePaint : 0xffffffff)
                        : s.appleColors ? styles.appleFill(d.style, d.variant, z) : styles.fill(d.style, z);
                if ((color >>> 24) == 0) continue;
                float radius = 0;
                if (d.lane) {
                    if (!styles.widths(d.style, d.variant, z, widths)) continue;
                    radius = (float) (widths[0] / (2 * metres));
                }
                // iOS ground colours (Claude 2026-12-07): PINETerrain (5=19, 100=3) takes its albedo per pixel from the
                // tile's ground material raster once every stack material is loaded; until then the flat colour stays.
                boolean terrainGround = item.groundId != 0 && Integer.valueOf(3).equals(d.attrs.get(100));
                float[] groundColours = terrainGround ? groundColours(item, g.ground, (int) Math.floor(z)) : null;
                drawDetailed(owner, item.detailedIds[i], tx, ty, unit,
                        tile.left, 1-tile.bottom, tile.right, 1-tile.top, radius, color,
                        d.stripe[0], d.stripe[1], d.stripe[2], d.stripe[3], factor, minimum, maximum,
                        groundColours != null ? item.groundId : 0, groundColours,
                        g.ground.span, g.ground.col, g.ground.row);
                drawnSurfaces++;
            }
        }
        return drawnSurfaces;
    }

    // 3D buildings pass (Claude 2026-12-01). Runs once per frame after every tile's 2D layers, so a tall building's
    // walls/roof are drawn over neighbouring tiles' roads instead of under them; depth test sorts the buildings.
    // Each tile geometry draws once (held/clipped duplicates of the same tile are skipped) and is NOT clipped:
    // Apple stores a border building whole in every tile it touches. Camera: perspective at pitch 0 about the screen
    // centre, distance = (height / 2) / tan(BUILDING_FOV_DEG / 2). BUILDING_FOV_DEG is OUR value - VectorKit's camera
    // field of view has not been read yet. lift = screen px per ground metre / distance (TileGpuRenderer::drawBuildings).
    static final double BUILDING_FOV_DEG = NavProjection.FOV_DEG;

    // Distance detail (Claude 2026-12-08, user: "far tiles at tilt should be treated as if they were even farther away ...
    // not change what tile we use but how detailed it is drawn"). MapLibre tile_cover.cpp (TileLodMode::Distance) compares
    // camera-to-tile with camera-to-centre distance; here depthScale = screen size of the tile's NEAREST corner relative to
    // the screen centre (camera as TileLod.project: D = (h/2)/tan(fov/2), den = D + sin(pitch) * forward offset).
    // 1 straight down, < 1 toward the horizon, > 1 below the centre. Effective zoom = style zoom + log2(depthScale).
    double depthScale(Scene s, Tile tile) {
        if (s.pitch <= 0f) return 1;
        double d = (height / 2.0) / Math.tan(Math.toRadians(BUILDING_FOV_DEG) / 2);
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
    private long perfFarFlat, perfFarTreeSkip, perfTallTiles, perfTinyTiles, perfSectionTiles;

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
    private java.util.ArrayList<Tile> keptBuildings = new java.util.ArrayList<>();
    private final java.util.IdentityHashMap<NativeMapGeometry, Long> buildingMissingSince = new java.util.IdentityHashMap<>();
    private long perfKeptBuildingDraws;
    private java.util.List<Tile> withKeptBuildings(Scene s, java.util.List<Tile> drawn) {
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
    private long perfTriFull, perfTriDrawn, perfLodPaths, perfLodUploads;   // flat-layer triangles: full vs drawn (distance copies)
    private double lodTilePx = Double.MAX_VALUE;
    private boolean buildingRising;   // a horizon section's buildings are still rising: keep drawing frames
    private void drawBuildingPass(Scene s, java.util.List<Tile> drawn) {
        java.util.IdentityHashMap<NativeMapGeometry, Boolean> done = new java.util.IdentityHashMap<>();
        double distance = (height / 2.0) / Math.tan(Math.toRadians(BUILDING_FOV_DEG) / 2);
        boolean trees = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREES", 1d) > 0d;
        // Buildings only from zoom 15 in (Claude 2026-12-08, user: "you should be on 15 or more for buildings"). Same style
        // zoom as the 3D logic (Google's scale; Google shows 3D buildings from 17). Trees and the 3D ground still draw.
        // Live hook TESTAPP_BUILDINGS_MIN_Z (default 15; 0 = always).
        boolean buildingsOn = Math.log(16.0 * s.unit / s.density) / Math.log(2)
                >= com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDINGS_MIN_Z", 15d);
        // Tall buildings earlier, invisible ones never (Claude 2026-12-08, user: "if the Empire State Building is quite
        // tall you should be able to zoom out a bit more"; "that includes geometry and the number of triangles").
        // Cesium 3D Tiles picks detail by projected screen-space size, not a fixed zoom. Per tile: tallPx = tallest
        // building (m) * screen px per metre * depthScale. Below zoom 15 a tile's buildings still draw when tallPx >=
        // TESTAPP_BUILDING_TALL_PX (32); at any zoom a tile whose tallest building is under TESTAPP_BUILDING_MIN_PX
        // (2) on screen is skipped (its triangles cannot be seen). Per tile, not per building: the mesh has no
        // building ids. gl line: tallTiles, tinyTiles, sectionTiles.
        double tallPxMin = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDING_TALL_PX", 32d);
        double tinyPx = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDING_MIN_PX", 2d);
        double riseMs = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_BUILDING_RISE_MS", 1000d);
        long nowNs = System.nanoTime();
        buildingRising = false;
        for (Tile tile : drawn) {
            NativeMapGeometry g = tile.geometry;
            boolean hasTrees = trees && g.trees.groupAsset.length > 0;
            if (g.trees.count() > 0 || !g.trees.error.isEmpty()) noteTreeTile(g);
            if (((terrain ? !g.hasTerrainMesh() : g.buildings.length == 0) && !hasTrees) || done.put(g, Boolean.TRUE) != null) continue;
            Cached item = cache.get(g.gpuId);
            if (item == null) continue;
            if (hasTrees) {   // instances and shared meshes use the same measured admission gate as other geometry
                float unit = (float) (s.unit * tile.span);
                float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
                float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
                long treeStart = System.nanoTime();   // treeMaxMs in the gl line: trees+landmarks incl. first texture uploads
                drawTileTrees(item, g.trees, g.token3d, tx, ty, unit, distance, depthScale(s, tile));
                treeNanosFrame += System.nanoTime() - treeStart;
            }
            long buildingId = terrain ? item.terrainBuildingsId : item.buildingsId;
            if (buildingId == 0 || (terrain && item.token3dFor != g.token3d)) continue;
            float unit = (float) (s.unit * tile.span);
            float tx = (float) ((tile.x - s.x) * s.unit + width / 2.0);
            float ty = (float) ((tile.y + tile.span - s.y) * s.unit + height / 2.0);
            double yc = tile.y + tile.span / 2;
            double lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * yc / 4096.0)));
            double metres = tile.span * 40075016.686 / 4096.0 * Math.cos(lat);   // ground metres across this tile
            float tallest = g.tallestBuildingMetres();
            double tallPx = Float.isNaN(tallest) ? Double.NaN : tallest * unit / metres * depthScale(s, tile);
            if (tallPx < tinyPx) { perfTinyTiles++; continue; }   // NaN (height unknown) compares false: old rule
            if (!buildingsOn) {
                if (Double.isNaN(tallPx)) continue;
                if (tallPx < tallPxMin) continue;
                perfTallTiles++;
            }
            float rise = 1f;
            if (item.lateBuildings && riseMs > 0) {
                if (item.riseStart == 0) item.riseStart = nowNs;
                double t = Math.min(1, (nowNs - item.riseStart) / (riseMs * 1e6));
                rise = (float) (1 - Math.pow(1 - t, 3));   // ease-out: rises fast, settles
                if (t < 1) buildingRising = true;
            }
            configureDaVinci(s, tile, unit, (float) (Math.log(16.0 * s.unit / s.density) / Math.log(2)));
            // Purpose: live native albedo per material, 3D only; fetch/cache work stays
            // on TreeAssets' worker. Zero retains old RGB while loading/failed.
            // Verification: host material fixtures; phone presentation is separate.
            if (terrain && item.buildingMaterials != null) {
                float zoom = (float) (Math.log(16.0 * s.unit / s.density) / Math.log(2));
                boolean materialsLoading = false;
                for (int m = 0; m < item.buildingMaterials.length; m++) {
                    item.buildingColours[m] = TreeAssets.INSTANCE.materialColour(item.buildingMaterials[m], zoom);
                    if (item.buildingColours[m] == 0 && TreeAssets.INSTANCE.materialPending(item.buildingMaterials[m])) materialsLoading = true;
                }
                // Dark-flash fix (Claude 2026-12-07): hold this tile's buildings until their colours exist (iOS draws a
                // render item only once its resources are ready); TreeAssets re-renders when a colour resolves.
                if (materialsLoading) { perfMaterialWait++; continue; }
            }
            drawBuildings(owner, buildingId, tx, ty, unit, (float) (unit / metres / distance) * rise,
                    terrain ? item.buildingColours : null);
        }
        endBuildings(owner);
        treeDiag();
    }

    private final float[] daVinciUniforms = new float[16];
    // Purpose: live scene lighting shared by detailed ground and building materials.
    // Invocation: 3D only, once per source tile draw. Contract: camera/geometry never
    // rebuild for tuning; all defaults follow the supplied native scene. The native
    // AO U is native 2^tileZoom/40075017; the Q/C camera mapping remains incomplete.
    // -1 selects tile units/metre, map zoom and camera distance in Mercator metres;
    // nonnegative
    // overrides allow exact native values without another build. This boundary is
    // reported rather than describing these equivalents as native parity.
    // Verification: host native/GLES and real DvMt fixtures; device UI separate.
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
        if (c < 0) c = (height / 2.0) / Math.tan(Math.toRadians(BUILDING_FOV_DEG) / 2) * tileMetres / unit;
        daVinciUniforms[8] = (float) Math.max(0, r.dbl("TESTAPP_AO_RADIUS", 0.07) * u
                * Math.max(0, 0.125*q-0.875) * Math.max(250, 0.5*c));
        daVinciUniforms[9] = (float) Math.max(0, Math.min(1, r.dbl("TESTAPP_AO_INTENSITY", 0.5)));
        daVinciUniforms[10] = r.dbl("TESTAPP_LIGHTING", 1) > 0 ? 1 : 0;
        daVinciUniforms[11] = r.dbl("TESTAPP_AO", 1) > 0 ? 1 : 0;
        // Plain buildings: iPhone-measured look (roofs ~0.92 of their colour, shaded walls ~0.745, never white).
        // Live keys: TESTAPP_BUILDING_LOOK (1 on, 0 = previous formula), TESTAPP_BUILDING_AMBIENT, TESTAPP_BUILDING_SUN.
        daVinciUniforms[12] = r.dbl("TESTAPP_BUILDING_LOOK", 1) > 0 ? 1 : 0;
        daVinciUniforms[13] = (float) r.dbl("TESTAPP_BUILDING_AMBIENT", 0.745);
        daVinciUniforms[14] = (float) r.dbl("TESTAPP_BUILDING_SUN", 0.186);
        daVinciUniforms[15] = groundRelative ? 1 : 0;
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
    // Purpose: iOS ground stack colours for one tile at an integer zoom ("3D ground colours", Claude 2026-12-07).
    // What: port of md::MaterialRaster::updateStyleTextureIfNecessary 0x1b64d36bc (no climate tint): for each raster
    // stack, sort its materials ascending by DvMt zIndex (introsort 0x1b6844b04 compares entry+0x20), then
    // colour = colour * (1 - alpha) + albedoFactorRGB * alpha from the start colour (0.094, 0.663, 0.949).
    // Invocation: GL thread, 3D detailed pass; cached per tile until the zoom changes. Contract: null while any
    // material is loading/failed (caller keeps the flat terrain colour); returns r, g, b, 1 per stack.
    // Observability: one "ground" DiagLog line per tile when colours first resolve (or stay pending).
    // Verification: same rules as /tmp/cem/blend.py, host-rendered green cemetery; device UNVERIFIED.
    private static float[] groundColours(Cached item, GroundRaster raster, int zoom) {
        int z = Math.max(0, Math.min(26, zoom));
        if (item.groundColours != null && item.groundZoom == z) return item.groundColours;
        if (raster.stacks.length > 64) {   // native uniform table size (tile_gpu_renderer kGroundColours); real tiles <= 40
            if (!item.groundLogged) { item.groundLogged = true; DiagLog.log("ground skipped stacks=" + raster.stacks.length + " > 64"); }
            return null;
        }
        TreeAssets assets = TreeAssets.INSTANCE;
        TreeAssets.GroundMaterial[] materials = new TreeAssets.GroundMaterial[raster.materialIds.length];
        int pending = 0;
        for (int i = 0; i < materials.length; i++) if ((materials[i] = assets.groundMaterial(raster.materialIds[i])) == null) pending++;
        if (pending > 0) {
            if (!item.groundLogged) { item.groundLogged = true; DiagLog.log("ground pending materials=" + pending + "/" + materials.length + " stacks=" + raster.stacks.length); }
            return null;
        }
        float[] out = new float[raster.stacks.length * 4];
        for (int s = 0; s < raster.stacks.length; s++) {
            short[] stack = raster.stacks[s].clone();
            // stable insertion sort, ascending zIndex (iOS sorts the same indices; ties keep source order here)
            for (int a = 1; a < stack.length; a++) {
                short v = stack[a]; int b = a - 1;
                while (b >= 0 && materials[stack[b]].z[z] > materials[v].z[z]) { stack[b + 1] = stack[b]; b--; }
                stack[b + 1] = v;
            }
            float r = 0.094f, gr = 0.663f, bl = 0.949f;
            for (short k : stack) {
                int rgb = materials[k].rgb[z]; float alpha = Math.max(0f, Math.min(1f, materials[k].alpha[z]));
                r = r * (1 - alpha) + ((rgb >> 16) & 255) / 255f * alpha;
                gr = gr * (1 - alpha) + ((rgb >> 8) & 255) / 255f * alpha;
                bl = bl * (1 - alpha) + (rgb & 255) / 255f * alpha;
            }
            out[s * 4] = r; out[s * 4 + 1] = gr; out[s * 4 + 2] = bl; out[s * 4 + 3] = 1f;
        }
        if (item.groundColours == null)
            DiagLog.log("ground ready stacks=" + raster.stacks.length + " materials=" + materials.length + " zoom=" + z
                    + " stack0=" + Integer.toHexString(packRgb(out, 0)));
        item.groundColours = out; item.groundZoom = z;
        return out;
    }
    private static int packRgb(float[] c, int s) {
        return Math.round(c[s * 4] * 255) << 16 | Math.round(c[s * 4 + 1] * 255) << 8 | Math.round(c[s * 4 + 2] * 255);
    }

    private void noteTreeTile(NativeMapGeometry g) {
        if (!treeTilesNoted.add(g)) return;
        treeTilesSeen++;
        if (!g.trees.error.isEmpty()) { treeTileErrors++; if (treeFirstError.isEmpty()) treeFirstError = g.trees.error; }
    }
    // Purpose: admit tree instances/models without bypassing the geometry owner.
    // Invocation: 3D building pass, including retained stand-in tiles.
    // Contract: a changed content token retires the old instance allocation set;
    // only its small token survives in Cached, never the CPU arrays. Pending groups
    // remain absent until adopted and the frame deferral requests another callback.
    // Verification: shared job-owner tests and full Java syntax/typecheck delta.
    private void drawTileTrees(Cached item, NativeMapGeometry.TreeInstances t, Object content, float tx, float ty, float unit, double distance,
                               double depth) {
        if (item.treeContent != content) {
            geometryJobs.cancelPending(item.gpuId, GpuUploadJobs.TREE_INSTANCES);
            if (item.treeInstanceIds != null) for (long id : item.treeInstanceIds) if (id != 0) geometryJobs.retire(id);
            item.treeInstanceIds = null; item.bytes -= item.treeBytes; gpuBytes -= item.treeBytes; item.treeBytes = 0;
            item.treeContent = content;
        }
        if (item.treeInstanceIds == null) item.treeInstanceIds = new long[t.groupBytes.length];
        for (int i = 0; i < item.treeInstanceIds.length; i++) if (item.treeInstanceIds[i] == 0) {
            long id = currentTreeInstances(item, t.groupBytes[i], i);
            if (id == 0) break;
            item.treeInstanceIds[i] = id;
            long bytes = geometryJobs.bytes(item.treeInstanceIds[i]);
            item.bytes += bytes; gpuBytes += bytes; item.treeBytes += bytes;
        }
        int variant = TreeAssets.variant(), zoom = TreeAssets.colourZoom();
        double lod0 = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_LOD0_PX", 60d);
        double lod1 = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_LOD1_PX", 20d);
        boolean textured = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_TEXTURES", 1d) >= 0.5;   // DvMt textures on/off
        double minPx = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_TREE_MIN_PX", 1.5d);
        for (int i = 0; i < t.groupBytes.length; i++) {
            if (item.treeInstanceIds[i] == 0) { treeGroupsPending++; continue; }
            // Height on screen at this tile's real distance (depthScale: far tilted tiles < 1), not the straight-down size.
            double px = t.groupMeanHeight[i] * unit * depth;
            if (px < minPx) { perfFarTreeSkip++; continue; }   // under ~1.5 px a tree is not visible
            int lod = px >= lod0 ? 0 : px >= lod1 ? 1 : 2;
            String key = TreeAssets.key(t.groupAsset[i], t.groupMap[i], variant, zoom);
            String meshKey = key + "/" + lod;
            Long mesh = treeMeshes.get(meshKey);
            if (mesh == null) {
                byte[] bytes = TreeAssets.INSTANCE.mesh(key, t.groupAsset[i], t.groupMap[i], variant, zoom, lod);
                if (bytes == null) { treeGroupsPending++; continue; }
                mesh = currentTreeMesh(meshKey, bytes, TreeAssets.INSTANCE.atlas(key));
                if (mesh == 0) { treeGroupsPending++; continue; }
                treeMeshes.put(meshKey, mesh);
            }
            // Landmarks (unique DVas models, e.g. One WTC) are lit brighter than trees: iPhone One WTC measured ~1.34x
            // our old tree light (median rgb 156,176,197 vs 116,132,147, 2026-12-05). Generic tree models are 0x11080000xxxxxxxx.
            boolean landmark = (t.groupAsset[i] >>> 32) != 0x11080000L;
            com.iosmaps.rea.flyover.FlyoverRules rules = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
            float ambient = (float) rules.dbl(landmark ? "TESTAPP_LANDMARK_AMBIENT" : "TESTAPP_TREE_AMBIENT", landmark ? 0.83 : 0.62);
            float sun = (float) rules.dbl(landmark ? "TESTAPP_LANDMARK_SUN" : "TESTAPP_TREE_SUN", landmark ? 0.51 : 0.38);
            drawTrees(owner, mesh, item.treeInstanceIds[i], tx, ty, unit, (float) (unit / distance), textured, terrain, ambient, sun);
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
        long id = currentPath(item, path);
        if (id == 0) return false;
        item.paths.put(path.gpuId, id);
        long bytes = geometryJobs.bytes(id);
        item.bytes += bytes; gpuBytes += bytes;
        return true;
    }
    private long freshNanosFrame, residentNanosFrame, freshTilesFrame;
    private long perfFreshMaxNanos, perfFreshTiles, perfResidentMaxNanos;
    private long uploadNanosFrame, stencilNanosFrame, directNanosFrame, treeNanosFrame, perfTreeMax;
    private static final long UPLOAD_TIME_BUDGET_NS = 4_000_000L;   // of an 11.1 ms (90 Hz) frame
    private int uploadPiecesFrame; private long perfPiecesMax, perfUploadBytesMax;
    private long perfUploadMax, perfStencilMax, perfDirectMax, perfLate, perfEvicted;

    /** Purpose: route all five geometry families through one admission/adoption authority.
     * Invocation: normal/footprint/late/LOD paths, both building layouts, detailed and tree uploads.
     * Contract: successful bytes are final GPU geometry lengths (detailed normals expand 24→36);
     * finally records foreground wall time even on errors. Tree mesh setup also copies atlas
     * source bytes in JNI, so its mixed time is separate; actual atlas GL transfer remains in
     * drawTrees. Ground raster, labels, Flyover and satellite are independent owners.
     * IDs publish only after native vertex/index success and structural descriptor validation;
     * estimate mismatches log and adopt native lengths for residency/frame accounting.
     * Pool capacity retains the pending native ID and trims enough nonvisible LRU bytes, preserving all current
     * frame coverage. A recoverable ordinary API error retries immutable bytes under
     * Current; retirement completion wakes WHEN_DIRTY through the existing callback.
     * deferral preserves sources and asks WHEN_DIRTY for another callback. Selection
     * revisions are job metadata, never grounds to reupload a resident allocation.
     * Per-method counters use the adopted allocation, including Current fallbacks;
     * job foreground time includes any preceding failed attempt, not isolated API time.
     * Verification: production job owner JVM tests, native descriptor/readback tests.
     */
    private long geometry(GpuUploadJobs.Key key, long bytes, boolean treeMesh, java.util.function.LongSupplier fill) {
        if (uploadPiecesFrame > 0 && uploadNanosFrame >= UPLOAD_TIME_BUDGET_NS) {
            deferredThisFrame++; return 0;
        }
        long start = System.nanoTime();
        int adoptedBackend = -1;
        try {
            long id = geometryJobs.uploadAsync(key, uploadRevision, uploadRequested, bytes, () -> {
                setGeometryMethod(owner, uploadActive);
                geometryJobs.submitting(key, uploadActive);
                long nativeId;
                try { nativeId = fill.getAsLong(); }
                catch (RuntimeException error) {
                    if (uploadActive == 0 || "geometry-capacity-defer".equals(error.getMessage())) throw error;
                    uploadJobLog("guFallback v=1 c=" + uploadContext + " method=" + uploadActive + " next=0 operation=upload reason=" + error.getMessage());
                    setGeometryMethod(owner, 0); geometryJobs.submitting(key, 0); nativeId = fill.getAsLong();
                }
                return nativeId;
            }, nativeId -> {
                long[] descriptor = describeAllocation(owner, nativeId);
                if (descriptor == null) return null;
                try { return new GpuUploadJobs.Allocation(descriptor, bytes); }
                catch (RuntimeException error) { remove(owner, nativeId); throw error; }
            });
            if (id != 0) {
                long actual = geometryJobs.bytes(id);
                adoptedBackend = geometryJobs.backend(id); geometryMethodBytes[adoptedBackend] += actual;
                geometryBytesFrame += actual; uploadedThisFrame += actual; uploadPiecesFrame++;
            }
            else { deferredThisFrame++; adoptedBackend = geometryJobs.backendFor(key); }
            return id;
        } catch (RuntimeException error) {
            if (!"geometry-capacity-defer".equals(error.getMessage())) throw error;
            geometryPressure = true; deferredThisFrame++;
            uploadJobLog("guJob v=1 c=" + uploadContext + " kind=" + key.kind + " bytes=" + bytes + " states=defer reason=capacity");
            return 0;
        } finally {
            long spent = System.nanoTime() - start;
            if (adoptedBackend >= 0) geometryMethodNanos[adoptedBackend] += spent;
            uploadNanosFrame += spent;
            if (treeMesh) treeSetupNanosFrame += spent; else geometryNanosFrame += spent;
        }
    }
    private long currentPath(Cached item, TilePath path) {
        return geometry(new GpuUploadJobs.Key(item.gpuId, GpuUploadJobs.PATH, path.gpuId, null), path.byteSize(), false,
                () -> add(owner, path.vertexBytes(), path.indexBytes(), path.wideIndices(), path.isStroke()));
    }
    private long currentBuildings(Cached item, byte[] bytes, boolean terrain, Object content) {
        return geometry(new GpuUploadJobs.Key(item.gpuId, terrain ? GpuUploadJobs.TERRAIN : GpuUploadJobs.BUILDING, 0, content),
                bytes.length, false, () -> addBuildings(owner, bytes, terrain));
    }
    private long currentDetailed(Cached item, byte[] bytes, int index, Object content) {
        return geometry(new GpuUploadJobs.Key(item.gpuId, GpuUploadJobs.DETAILED, index, content),
                bytes.length / 24L * 36L, false, () -> addDetailed(owner, bytes));
    }
    private long currentTreeMesh(String key, byte[] bytes, byte[] atlas) {
        return geometry(new GpuUploadJobs.Key(0, GpuUploadJobs.TREE_MESH, key, null),
                bytes.length, true, () -> addTreeMesh(owner, bytes, atlas));
    }
    private long currentTreeInstances(Cached item, byte[] bytes, int group) {
        return geometry(new GpuUploadJobs.Key(item.gpuId, GpuUploadJobs.TREE_INSTANCES, group, item.treeContent),
                bytes.length, false, () -> addTreeInstances(owner, bytes));
    }

    // Purpose: register one immutable path on first use; subsequent draws send uniforms.
    // Invocation: render's ordered layer passes, including reuse for road casing/fill.
    // Contract: only prepared worker output may cross JNI; empty geometry draws nothing.
    // Verification: native buffer/upload tests; Android JNI execution pending.
    private void path(Cached item, TilePath path, Tile tile, float tx, float ty, float unit,
                      float radius, int color, float a, float b, float c, float stripe) {
        if (path.vertexCount() == 0) return;
        // Distance copy (TilePath.lodFor, 2026-12-08): a tile shown small on screen (far at tilt, or a small stand-in)
        // draws its trimmed outlines; error budget TESTAPP_LOD_PX device px (default 1; 0 = always full detail).
        TilePath full = path;
        double lodPx = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_LOD_PX", 1d);
        if (lodPx > 0) path = path.lodFor(lodTilePx, lodPx);
        perfTriFull += full.triangleCount(); perfTriDrawn += path.triangleCount();
        if (path != full) perfLodPaths++;
        long id = item.paths.get(path.gpuId);
        if (id == LongLongMap.MISSING) {
            if (path.vertexBytes() == null) return;   // released footprint whose GPU copy is gone: rebuilt via its tile   // should not happen any more: uploadSome sends every path first (counted as "late")
            id = currentPath(item, path);
            if (id == 0) {
                // A missing trimmed copy keeps its resident full path while admission waits.
                id = item.paths.get(full.gpuId);
                if (id == LongLongMap.MISSING) return;
                path = full;
            } else {
                if (path == full) perfLate++; else perfLodUploads++;
                long bytes = geometryJobs.bytes(id);
                item.bytes += bytes; gpuBytes += bytes;
                item.paths.put(path.gpuId, id);
            }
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
    // holdWaitTiles is missing tile-frames (data + GPU); holdTargets/switches/timeouts/fades count events.
    // Keep hold counters first: DiagLog retains only the first 600 characters of ordinary lines.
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
                    "gl frames=%d holdFrames=%d holdSwitches=%d holdTimeouts=%d holdNoCover=%d"
                    + " holdWaitTiles=%d holdDataWaitTiles=%d holdGpuWaitTiles=%d holdTargets=%d sceneFades=%d"
                    + " avgMs=%.2f maxMs=%.2f tiles/f=%.1f direct/f=%.0f stencil/f=%.0f gpuCache=%d gpuMB=%d javaHeapMB=%d deferred=%d"
                    + " freshTiles=%d freshMaxMs=%.2f residentMaxMs=%.2f uploadMaxMs=%.2f stencilMaxMs=%.2f directMaxMs=%.2f"
                    + " late=%d evicted=%d piecesMax=%d uploadKBMax=%d held=%d fadeUnderMiss=%d treeMaxMs=%.2f matWaitTiles=%d holdMixed=%d"
                    + " coverFades=%d emptyFrames=%d emptyScene=%d emptyNoFade=%d",
                    perfFrames, perfHoldFrames, perfHoldSwitches, perfHoldTimeouts, perfHoldNoCover,
                    perfHoldWaitTiles, perfHoldDataWaitTiles, perfHoldGpuWaitTiles, perfHoldTargets, perfSceneFades,
                    perfNanos / 1e6 / perfFrames, perfMax / 1e6, (double) perfTiles / perfFrames,
                    (double) perfDirect / perfFrames, (double) perfStencil / perfFrames, cache.size(), gpuBytes >> 20, javaHeapMB, perfDeferred,
                    perfFreshTiles, perfFreshMaxNanos / 1e6, perfResidentMaxNanos / 1e6, perfUploadMax / 1e6,
                    perfStencilMax / 1e6, perfDirectMax / 1e6, perfLate, perfEvicted, perfPiecesMax, perfUploadBytesMax >> 10, perfHeld, perfFadeUnderMiss, perfTreeMax / 1e6, perfMaterialWait, perfHoldMixed,
                    perfCoverFades, perfEmptyFrames, perfEmptyScene, perfEmptyNoFade));
            // Separate line (the gl line above is cut at DiagLog MAX_LINE 600 characters).
            DiagLog.log(String.format(java.util.Locale.US,
                    "gl3d farFlat=%d farTreeSkip=%d tallTiles=%d tinyTiles=%d sectionTiles=%d keptBuildingDraws=%d keptBuildingTiles=%d"
                    + " triFull/f=%d triDrawn/f=%d lodPaths/f=%d lodUploads=%d lodBuiltKB=%d",
                    perfFarFlat, perfFarTreeSkip, perfTallTiles, perfTinyTiles, perfSectionTiles, perfKeptBuildingDraws, keptBuildings.size(),
                    perfTriFull / perfFrames, perfTriDrawn / perfFrames, perfLodPaths / perfFrames, perfLodUploads, TilePath.LOD_BYTES.get() >> 10));
            perfKeptBuildingDraws = 0;
            perfFarFlat = perfFarTreeSkip = perfTallTiles = perfTinyTiles = perfSectionTiles = 0;
            perfTriFull = perfTriDrawn = perfLodPaths = perfLodUploads = 0;
            perfMaterialWait = 0; perfHoldMixed = 0; perfCoverFades = perfEmptyFrames = perfEmptyScene = perfEmptyNoFade = 0;
            perfHeld = 0; perfFadeUnderMiss = 0; perfHoldFrames = perfHoldSwitches = perfHoldTimeouts = perfHoldNoCover = 0;
            perfHoldWaitTiles = perfHoldDataWaitTiles = perfHoldGpuWaitTiles = perfHoldTargets = perfSceneFades = 0;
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
        resetSceneHold();
        if (owner != 0) { destroy(owner, false); owner = 0; }
        roadLabels.abandon(); // old context destroyed, or GL thread already joined: no GL calls
        SatelliteTiles raster = satellite;
        if (raster != null) raster.release(false);
        LiveFlyover live = this.live;
        if (live != null) live.glContextLost();   // its GL names died with the context; tiles reload from disk
        cache.clear(); gpuBytes = 0;
        geometryJobs.contextLost(uploadContext + 1);
        treeMeshes.clear();   // GL names died with the context; rebuilt from TreeAssets' retained bytes
    }

    /** Purpose: stop CPU mapped writers before GLSurfaceView destroys their storage.
     * Invocation: context factory registered before setRenderer; called on GL owner.
     * Contract: AOSP may already have unbound/destroyed the surface, so this path
     * makes no GL calls. The worker never waits for UI/GL and joins outside its lock.
     * Context loss later uses abandon(false) and rebuilds the existing CPU sources.
     * Verification: host mid-fill teardown and Android declaration/type delta checks.
     */
    GLSurfaceView.EGLContextFactory geometryContextFactory() {
        return new GLSurfaceView.EGLContextFactory() {
            @Override public javax.microedition.khronos.egl.EGLContext createContext(EGL10 egl, EGLDisplay display, EGLConfig config) {
                return egl.eglCreateContext(display, config, EGL10.EGL_NO_CONTEXT, new int[]{0x3098, 3, EGL10.EGL_NONE});
            }
            @Override public void destroyContext(EGL10 egl, EGLDisplay display, javax.microedition.khronos.egl.EGLContext context) {
                if (owner != 0) stopGeometryWriters(owner);
                if (!egl.eglDestroyContext(display, context))
                    DiagLog.log("guContext v=1 destroyError=" + egl.eglGetError());
            }
        };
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

    private static native long create(Runnable wake);
    private static native void destroy(long owner, boolean current);
    private static native long add(long owner, byte[] vertices, byte[] indices, boolean wideIndices, boolean stroke);
    private static native void remove(long owner, long item);
    private static native long[] describeAllocation(long owner, long item);
    private static native String probeGeometry(long owner, int method);
    private static native void stopGeometryWriters(long owner);
    private static native void setGeometryMethod(long owner, int method);
    private static native long[] finishGeometryFrame(long owner);
    private static native void begin(long owner, int width, int height);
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
    private static native long addDetailed(long owner, byte[] vertices);
    private static native void drawDetailed(long owner, long item, float tx, float ty, float unit,
            float left, float bottom, float right, float top, float radius, int color,
            float a, float b, float c, float stripe, float factor, float minimum, float maximum,
            long ground, float[] groundColours, float groundSpan, float groundCol, float groundRow);
    private static native long addGround(long owner, byte[] chapter);
    private static native long[] buildingMaterials(long owner, long item);
    private static native void setDaVinciLighting(long owner, float[] values);
    private static native void drawBuildings(long owner, long item, float tx, float ty, float unit, float lift, int[] colours);
    private static native void endBuildings(long owner);
    private static native long addTreeMesh(long owner, byte[] vertices, byte[] atlas);
    private static native long addTreeInstances(long owner, byte[] instances);
    private static native void drawTrees(long owner, long mesh, long instances, float tx, float ty, float unit, float lift, boolean textured, boolean terrain, float ambient, float sun);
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
