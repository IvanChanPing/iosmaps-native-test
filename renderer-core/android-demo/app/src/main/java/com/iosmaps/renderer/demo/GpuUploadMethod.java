package com.iosmaps.renderer.demo;

/** Purpose: stable upload preference names and the Build 1 acyclic candidate order.
 * Invocation: Map's five-choice GPU upload button and GL frame selection.
 * Contract: only Current is built in step 1; preference changes never migrate residents.
 * Verification: host JVM checks all five permutations, rejection and fallback order.
 */
final class GpuUploadMethod {
    static final String[] NAMES = {"Current", "Pooled ordinary", "Pooled persistent", "Shared context", "AHB"};
    private static final int[] FALLBACK = {2, 3, 1, 4, 0};
    private GpuUploadMethod() { }
    static int[] candidates(int preferred) {
        if (preferred < 0 || preferred >= NAMES.length) throw new IllegalArgumentException("Upload method must be 0..4");
        int[] result = new int[NAMES.length];
        result[0] = preferred;
        int at = 1;
        for (int candidate : FALLBACK) if (candidate != preferred) result[at++] = candidate;
        return result;
    }
}
