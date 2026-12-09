package com.iosmaps.renderer.demo;

import android.view.Surface;

/** Purpose: serial Java/JNI lifetime for one diagnostic Vulkan surface generation.
 * Invocation: VulkanMapSurface's render owner after API29 and development-gate checks.
 * Contract: create/initialize/draw/drain/close stay on that thread; pending close retains
 * its handle/window and must finish before child replacement. The sole UI query reads an
 * atomic present-in-flight flag under a short pointer-lifetime monitor; it performs no GPU
 * wait. Retirement runs outside that monitor, final release inside it. No loader runs at class init.
 * Native records are bounded, contain no coordinates, and reuse DiagLog's background uploader.
 * Verification: host JNI/Java syntax and WSI injected matrix; Android presentation via CI.
 */
final class VulkanClearSession {
    static final int PRESENTED = 0, DEFERRED = 1, RECREATE = 2, SURFACE_LOST = 3, FATAL = 4;
    private long handle;
    private final long generation;

    VulkanClearSession(Surface surface, boolean validation, long generation) {
        this.generation = generation;
        VulkanProbe.load();
        handle = create(surface, validation);
        if (handle == 0) throw new IllegalStateException("Vulkan native owner unavailable");
    }
    int start(int width, int height, boolean forceFailure) {
        int action = initialize(handle, width, height, forceFailure); drain(); return action;
    }
    int render(int width, int height) {
        int action = draw(handle, width, height); drain(); return action;
    }
    /** Purpose: reuse prepared compact map bytes with camera-only frame updates.
     * Invocation: adopted surface-owner start/draw. Contract: geometry once before native
     * initialize, then numeric camera only. Handle remains owned even if configuration throws.
     * Verification: native real-data payload/guard and viewport tests, JNI syntax checks. */
    void geometry(VulkanFlatScene scene) {
        long start = System.nanoTime();
        flatGeometry(handle,scene.vertices,scene.indices,scene.wide,scene.stroke);
        DiagLog.log("vk.input geometry=" + scene.identity + " jni_prepare_us=" + ((System.nanoTime()-start)/1000) +
                " jni_copied_bytes=" + ((long)scene.vertices.length+(scene.indices == null ? 0 : scene.indices.length)));
    }
    void camera(float pitch, float bearing, double x, double y, float unit, float[] clip, float radius, int colour) {
        flatCamera(handle,pitch,bearing,x,y,unit,clip,radius,colour);
    }
    boolean close() {
        if (handle == 0) return true;
        drain();
        int action = destroy(handle);
        if (action == PRESENTED) {
            // Read native retirement/fence records before final handle deletion.
            drain();
            // Retirement may wait for the driver; final deletion cannot. Keep observation
            // independent of GPU waits while pinning the pointer against its short deletion.
            synchronized (this) { release(handle); handle = 0; }
            DiagLog.log("vk.lifecycle generation=" + generation + " op=destroy result=0");
            return true;
        }
        drain(); return false;
    }
    /** Purpose: report actual executing presentation without waiting for its dispatch lock.
     * Invocation: surfaceDestroyed diagnostic. Contract: this monitor pins the native handle
     * against deletion; draw never holds it. Verification: native stalled-present matrix. */
    synchronized boolean presentInFlight() { return handle != 0 && presenting(handle); }
    private void drain() {
        String text = records(handle);
        if (text == null) return;
        for (String line : text.split("\n")) if (!line.isEmpty()) DiagLog.log(line + " generation=" + generation);
    }
    private static native long create(Surface surface, boolean validation);
    private static native int initialize(long handle, int width, int height, boolean forceFailure);
    private static native int draw(long handle, int width, int height);
    private static native String records(long handle);
    private static native int destroy(long handle);
    private static native void release(long handle);
    private static native boolean presenting(long handle);
    private static native void flatGeometry(long handle, byte[] vertices, byte[] indices, boolean wide, boolean stroke);
    private static native void flatCamera(long handle, float pitch, float bearing, double x, double y, float unit, float[] clip, float radius, int colour);
}
