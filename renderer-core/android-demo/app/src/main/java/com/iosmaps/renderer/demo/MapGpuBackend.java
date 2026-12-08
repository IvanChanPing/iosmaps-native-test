package com.iosmaps.renderer.demo;

import android.view.View;

/** Purpose: keep the map host independent of a rendering surface's API and thread.
 * Invocation: NativeMapView forwards scene, overlays, readiness and Activity lifecycle.
 * Contract: UI submissions retain the existing immutable/latest-only publication; requestRender
 * may run on workers. Implementations own surface teardown and all GPU calls. Scene remains in
 * NativeGpuRenderer until the separate shared-scene step; no native handles cross this boundary.
 * Verification: host javac comparison and existing native checks; phone lifecycle via CI later.
 */
interface MapGpuBackend {
    View view();
    void requestRender();
    void onPause();
    void onResume();
    void submit(NativeGpuRenderer.Scene scene);
    void submitNavigation(NavGlLayer.DrawList list);
    void setGlassRegions(float[] regions);
    void setSatellite(SatelliteTiles satellite);
    void releaseSatellite(SatelliteTiles satellite);
    void setLive(LiveFlyover live);
    void trimMemory();
    int pending3d();
    long frames3d();
}
