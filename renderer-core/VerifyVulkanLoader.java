package com.iosmaps.renderer.demo;

/** Purpose: run the real lazy JNI boundary on the host without an Android build.
 * Invocation: host JVM with optional java.library.path and argument missing/present.
 * Contract: class initialization never loads JNI; missing library raises a catchable
 * LinkageError only on inspect. Present host JNI reports an actual preliminary query.
 * Verification: run in separate JVMs so native library state cannot leak across cases.
 */
public final class VerifyVulkanLoader {
    public static void main(String[] args) throws Exception {
        Class.forName("com.iosmaps.renderer.demo.VulkanProbe");
        if (args[0].equals("missing")) {
            try { VulkanProbe.inspect(); throw new AssertionError("Missing JNI unexpectedly loaded"); }
            catch (UnsatisfiedLinkError expected) { System.out.println("LAZY_JNI_PASS class_init=unlinked missing=catchable"); }
        } else {
            String result = VulkanProbe.inspect();
            if (result == null || !result.startsWith("ok=") || !result.contains(" stage=") || !result.contains(" result="))
                throw new AssertionError("Invalid real JNI result: " + result);
            System.out.println("HOST_JNI_PROBE " + result);
        }
    }
}
