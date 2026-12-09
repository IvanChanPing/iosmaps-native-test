package com.iosmaps.renderer.demo;

import android.content.Context;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import java.util.function.Consumer;

/** Purpose: explicit developer clear/fill/stroke surface, leaving normal Auto gated to GLES.
 * Invocation: NativeMapView's diagnostic test after API29/probe acceptance.
 * Contract: VulkanSurfaceOwner serializes JNI, lifecycle and acknowledgement. Retire completion
 * is asynchronous; unsolicited destruction waits for actual retirement. The existing bounded
 * DiagLog uploads one wait-duration/present-in-flight-at-entry record per destruction. The
 * existing GlPerfHint follows this render worker and closes on native session retirement. Latest map inputs
 * stay in NativeMapView for GLES replay; this milestone claims no geometry readiness.
 * Visual: dark blue clear, or one blue polygon/road on pale land, beneath sibling controls.
 * Verification: host owner and native WSI tests; visible Android clear/lifecycle deferred to CI.
 */
final class VulkanMapSurface extends SurfaceView implements MapGpuBackend, SurfaceHolder.Callback2 {
    private final VulkanSurfaceOwner<Surface> owner;
    private final long generation;
    private volatile VulkanClearSession active;
    private volatile VulkanMapPlanner activePlanner;
    private final android.os.Handler ui = new android.os.Handler(android.os.Looper.getMainLooper());
    private final GlPerfHint hint;
    private volatile MapScene.Scene scene;
    // Step 9 Satellite mode (2026-12-10): NativeMapView's raster loader, and a pending "leaving Satellite mode" release that
    // the render worker performs (Vulkan textures are only touched on that thread).
    private volatile SatelliteTiles satellite;
    private final java.util.concurrent.atomic.AtomicReference<SatelliteTiles> satelliteRelease =
            new java.util.concurrent.atomic.AtomicReference<>();

    VulkanMapSurface(Context context, long generation, boolean validation, boolean forceFailure, VulkanFlatScene flat,
                     Consumer<String> failure, Consumer<NativeMapGeometry> uploaded3d, Consumer<NativeMapGeometry> missing3d) {
        super(context);
        this.generation = generation;
        hint = new GlPerfHint(context);
        // "Vulkan map" (Build 2 Step 6a): live key TESTAPP_VK_MAP (default 1 since 2026-12-10 so a phone build shows the map;
        // 0 = the old clear-only test) turns the Debug Vulkan clear test into the full
        // ordered flat map planned by VulkanMapPlanner (same policy/layers and tile/zoom fades as GLES). Native limits are
        // live keys too: TESTAPP_VK_GPU_MB (per-heap VMA limit, 256), TESTAPP_VK_LOGICAL_MB (queue admission, 192),
        // TESTAPP_VK_ENTRIES (queue ids, 65536), and the NATIVE tile cache (since 2026-12-09) TESTAPP_VK_CACHE_MB (160, kept
        // below LOGICAL_MB) and TESTAPP_VK_MAX_PATHS (40000, kept below ENTRIES). All are read once per session creation.
        com.iosmaps.rea.flyover.FlyoverRules rules = com.iosmaps.rea.flyover.FlyoverRules.INSTANCE;
        boolean mapMode = flat == null && rules.dbl("TESTAPP_VK_MAP", 1d) > 0d;
        int gpuMb = (int) Math.max(8, Math.min(512, rules.dbl("TESTAPP_VK_GPU_MB", 256d)));
        int logicalMb = (int) Math.max(16, Math.min(1024, rules.dbl("TESTAPP_VK_LOGICAL_MB", 192d)));
        int entries = (int) Math.max(64, Math.min(65536, rules.dbl("TESTAPP_VK_ENTRIES", 65536d)));
        int cacheMb = (int) Math.max(1, Math.min(logicalMb - 1, rules.dbl("TESTAPP_VK_CACHE_MB", 160d)));
        int maxPaths = (int) Math.max(1, Math.min(entries - 1, rules.dbl("TESTAPP_VK_MAX_PATHS", 40000d)));
        Runnable again = this::requestRender;
        owner = new VulkanSurfaceOwner<>((surface, epoch) -> {
            VulkanClearSession session = new VulkanClearSession(surface, validation, generation);
            active = session;
            VulkanMapPlanner planner = mapMode ? new VulkanMapPlanner(again, new VulkanSatelliteGpu(session), uploaded3d, missing3d) : null;
            activePlanner = planner;
            return new VulkanSurfaceOwner.Session() {
                @Override public int start(int w, int h) {
                    if (flat != null) { session.geometry(flat); flat.camera(session,scene); }
                    if (planner != null) session.mapCreate(generation, gpuMb, logicalMb, entries, cacheMb, maxPaths);
                    return session.start(w,h,forceFailure);
                }
                @Override public int draw(int w, int h) {
                    long started = System.nanoTime();
                    try {
                        if (flat != null) flat.camera(session,scene);
                        if (planner != null) {
                            SatelliteTiles leaving = satelliteRelease.getAndSet(null);
                            if (leaving != null) planner.releaseSatellite(leaving);
                            planner.plan(session, scene, w, h, satellite);
                        }
                        int action = session.render(w, h);
                        // Publication happens in the native draw (pump): read it now, and keep frames coming while
                        // native uploads are pending, something was just published, or a tile deferred (requests coalesce).
                        if (planner != null && planner.afterRender(session)) again.run();
                        return action;
                    }
                    finally { hint.report(System.nanoTime() - started); }
                }
                @Override public boolean close() {
                    if (!session.close()) return false;
                    hint.close(); active = null; activePlanner = null; return true;
                }
            };
        }, message -> ui.post(() -> failure.accept(message)), () ->
                DiagLog.log("backend.first active=vulkan generation=" + generation + " phase=present_request milestone=" +
                        (flat == null ? (mapMode ? "map" : "clear") : flat.stroke ? "stroke" : "fill")));
        setClickable(false); setFocusable(false);
        setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        getHolder().addCallback(this);
    }
    @Override public void surfaceCreated(SurfaceHolder holder) { owner.surface(holder.getSurface()); }
    @Override public void surfaceChanged(SurfaceHolder holder, int format, int w, int h) { owner.size(w, h); }
    @Override public void surfaceRedrawNeeded(SurfaceHolder holder) { owner.request(); }
    @Override public void surfaceRedrawNeededAsync(SurfaceHolder holder, Runnable finished) { owner.redraw(finished); }
    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        long started = System.nanoTime();
        VulkanClearSession session = active;
        boolean present = session != null && session.presentInFlight();
        owner.surfaceDestroyed();
        DiagLog.log("vk.lifecycle generation=" + generation + " op=surface_destroyed wait_us=" +
                ((System.nanoTime() - started) / 1000) + " present_in_flight=" + (present ? 1 : 0));
    }
    void retire(Runnable completion) { owner.retire(() -> ui.post(completion)); }
    @Override protected void onDetachedFromWindow() { owner.retire(() -> {}); super.onDetachedFromWindow(); }
    @Override public View view() { return this; }
    @Override public void requestRender() { owner.request(); }
    @Override public void onPause() { owner.pause(true); }
    @Override public void onResume() { owner.pause(false); }
    @Override public void submit(MapScene.Scene scene) { this.scene = scene; owner.request(); }
    @Override public void submitNavigation(NavGlLayer.DrawList list) {}
    @Override public void setGlassRegions(float[] regions) {}
    @Override public void setSatellite(SatelliteTiles satellite) { this.satellite = satellite; }
    // As GlesMapSurface (deactivate now, free the textures on the render thread), via the worker's next frame.
    @Override public void releaseSatellite(SatelliteTiles satellite) {
        satellite.deactivate(); satelliteRelease.set(satellite); owner.request();
    }
    @Override public void setLive(LiveFlyover live) {}
    @Override public void trimMemory() {
        VulkanMapPlanner planner = activePlanner;
        if (planner != null) { planner.trimMemory(); owner.request(); }
    }
    // Step 7b: the planner's 3D preload counters (GLES countPending3d); without a map planner nothing is ever 3D-ready.
    @Override public int pending3d() { VulkanMapPlanner p = activePlanner; return p == null ? 1 : p.pending3d(); }
    @Override public long frames3d() { VulkanMapPlanner p = activePlanner; return p == null ? 0 : p.frames3d(); }
}
