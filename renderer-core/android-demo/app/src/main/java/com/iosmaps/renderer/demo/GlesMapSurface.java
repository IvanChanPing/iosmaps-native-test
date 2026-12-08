package com.iosmaps.renderer.demo;

import android.content.Context;
import android.opengl.GLSurfaceView;
import android.view.View;
import java.util.function.Consumer;

/** Purpose: retain the existing GLES renderer behind the replaceable-surface contract.
 * Invocation: NativeMapView creates its single full-size rendering child; Vulkan stays gated off.
 * Contract: identical EGL3 chooser, context-loss policy, dirty rendering and JNI owner. Android
 * joins this child's GL thread before abandon; parent detach can then close tile loaders safely.
 * Input/accessibility belong to the stable parent. No surface sharing or API switching occurs here.
 * Visual: fills the map bounds with the existing map, labels, navigation and glass, without controls.
 * Verification: javac baseline comparison and native host checks; real Android lifecycle deferred.
 */
final class GlesMapSurface extends GLSurfaceView implements MapGpuBackend {
    private final NativeGpuRenderer renderer;

    GlesMapSurface(Context context, Consumer<String> failure,
                   Consumer<NativeMapGeometry> uploaded, Consumer<NativeMapGeometry> missing) {
        super(context);
        renderer = new NativeGpuRenderer(context, failure);
        setEGLContextClientVersion(3);
        setEGLConfigChooser(NativeGpuRenderer::choose);
        setPreserveEGLContextOnPause(false);
        setRenderer(renderer);
        renderer.setRenderAgain(this::requestRender);
        renderer.setTile3dCallbacks(uploaded, missing);
        setRenderMode(RENDERMODE_WHEN_DIRTY);
        setClickable(false);
        setFocusable(false);
        setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        // Selection diagnostics belong to MapBackendController; this owner only knows the active API.
        DiagLog.log("backend.surface active=gles reason=development_gate");
    }

    @Override public View view() { return this; }
    @Override public void submit(MapScene.Scene scene) { renderer.submit(scene); }
    @Override public void submitNavigation(NavGlLayer.DrawList list) { renderer.nav.submit(list); }
    @Override public void setGlassRegions(float[] regions) { renderer.glass.setRegions(regions); }
    @Override public void setSatellite(SatelliteTiles satellite) { renderer.setSatellite(satellite); }
    @Override public void setLive(LiveFlyover live) { renderer.setLive(live); }
    @Override public void trimMemory() { renderer.trimMemory(); }
    @Override public int pending3d() { return renderer.pending3d(); }
    @Override public long frames3d() { return renderer.frames3d(); }

    /** Purpose: preserve the old raster mode-exit release on the owning GL thread.
     * Invocation: host leaves both photo modes. Contract: deactivate before queueing, as before;
     * the raster owner retains its existing epoch checks. Verification: original call-chain review.
     */
    @Override public void releaseSatellite(SatelliteTiles satellite) {
        satellite.deactivate();
        queueEvent(() -> satellite.release(true));
    }

    /** Purpose: forward Activity lifecycle to the one platform-managed GL thread.
     * Invocation: stable host onPause/onResume. Contract: use Android's original waits/context
     * recreation; camera and tile state stay in the host. Verification: AOSP API/source review.
     */
    @Override public void onPause() {
        super.onPause();
        DiagLog.log("backend.lifecycle active=gles event=pause");
    }
    @Override public void onResume() {
        super.onResume();
        DiagLog.log("backend.lifecycle active=gles event=resume");
    }

    /** Purpose: release lost-context CPU ownership only after Android joins this GL thread.
     * Invocation: child detach, before ViewGroup dispatches parent detach. Contract: abandon
     * makes no GL calls and must never run from the host while this child can render. Reattach
     * uses GLSurfaceView's original thread restart. Verification: Android 15 AOSP detach source.
     */
    @Override protected void onDetachedFromWindow() {
        super.onDetachedFromWindow();
        renderer.abandon();
        DiagLog.log("backend.lifecycle active=gles event=detach");
    }
}
