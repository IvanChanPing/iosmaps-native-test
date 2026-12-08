package com.iosmaps.renderer.demo;

/** Purpose: keep optional Vulkan native linkage out of the decoder/GLES startup path.
 * Invocation: MapBackendController's worker for Auto on API29+. Contract: no static
 * initializer loads JNI; missing library/symbol errors are handled by that controller.
 * Verification: host ELF and selector tests; actual Android loader is deferred to CI.
 */
final class VulkanProbe {
    private static boolean loaded;
    private VulkanProbe() {}
    static synchronized String inspect() {
        if (!loaded) { System.loadLibrary("iosmaps_vulkan"); loaded = true; }
        return probe();
    }
    private static native String probe();
}
