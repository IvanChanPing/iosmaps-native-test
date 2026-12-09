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
    private final android.os.Handler ui = new android.os.Handler(android.os.Looper.getMainLooper());
    private final GlPerfHint hint;
    private volatile MapScene.Scene scene;

    VulkanMapSurface(Context context, long generation, boolean validation, boolean forceFailure, VulkanFlatScene flat,
                     Consumer<String> failure) {
        super(context);
        this.generation = generation;
        hint = new GlPerfHint(context);
        owner = new VulkanSurfaceOwner<>((surface, epoch) -> {
            VulkanClearSession session = new VulkanClearSession(surface, validation, generation);
            active = session;
            return new VulkanSurfaceOwner.Session() {
                @Override public int start(int w, int h) {
                    if (flat != null) { session.geometry(flat); flat.camera(session,scene); }
                    return session.start(w,h,forceFailure);
                }
                @Override public int draw(int w, int h) {
                    long started = System.nanoTime();
                    try { if (flat != null) flat.camera(session,scene); return session.render(w, h); }
                    finally { hint.report(System.nanoTime() - started); }
                }
                @Override public boolean close() {
                    if (!session.close()) return false;
                    hint.close(); active = null; return true;
                }
            };
        }, message -> ui.post(() -> failure.accept(message)), () ->
                DiagLog.log("backend.first active=vulkan generation=" + generation + " phase=present_request milestone=" +
                        (flat == null ? "clear" : flat.stroke ? "stroke" : "fill")));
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
    @Override public void setSatellite(SatelliteTiles satellite) {}
    @Override public void releaseSatellite(SatelliteTiles satellite) { satellite.deactivate(); }
    @Override public void setLive(LiveFlyover live) {}
    @Override public void trimMemory() {}
    @Override public int pending3d() { return 1; }
    @Override public long frames3d() { return 0; }
}
