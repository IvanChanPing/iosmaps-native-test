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
    /** N2 (debug builds only): live key TESTAPP_VK_ALLOW_CPU=1 lets the probe and the diagnostic session accept a CPU
     *  (software) Vulkan device, e.g. the emulator's lavapipe, so the developer Vulkan-vs-GLES comparison can run there.
     *  Release builds always reject CPU devices; Auto never selects Vulkan either way. */
    static boolean allowCpu() {
        return BuildConfig.DEBUG && com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_VK_ALLOW_CPU", 0d) > 0d;
    }
    static synchronized String inspect() {
        load();
        return probe(allowCpu());
    }
    private static native String probe(boolean allowCpu);
}
