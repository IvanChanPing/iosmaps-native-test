package com.iosmaps.renderer.demo;

/** Purpose: keep optional Vulkan native linkage out of the decoder/GLES startup path.
 * Invocation: MapBackendController's worker for Auto on API29+. Contract: no static
 * initializer loads JNI; missing library/symbol errors are handled by that controller.
 * Verification: host ELF and selector tests; actual Android loader is deferred to CI.
 */
final class VulkanProbe {
    private static boolean loaded;
    private VulkanProbe() {}
    /** Purpose: share lazy library resolution with the diagnostic WSI render owner.
     * Invocation: probe worker or VulkanClearSession constructor. Contract: never called
     * by Force GLES/below-floor paths; synchronized linkage only, no driver/surface work.
     * Verification: lazy linkage host test and Java differential checks. */
    static synchronized void load() {
        if (!loaded) { System.loadLibrary("iosmaps_vulkan"); loaded = true; }
    }
    static synchronized String inspect() {
        load();
        return probe();
    }
    private static native String probe();
}
