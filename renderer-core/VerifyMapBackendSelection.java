package com.iosmaps.renderer.demo;

/** Purpose: exercise the actual selector policy without Android stubs or a device.
 * Invocation: host javac/java with MapBackendSelection.java. Contract: invalid values,
 * API floor, busy cleanup, repeated reads and old-generation completions are asserted.
 * Verification: fails immediately on a policy regression; no UI behavior is asserted.
 */
public final class VerifyMapBackendSelection {
    private static void require(boolean value, String message) {
        if (!value) throw new AssertionError(message);
    }
    public static void main(String[] args) {
        MapBackendSelection selection = new MapBackendSelection();
        for (double invalid : new double[]{-1, 2, 0.1, 1.1, Double.NaN, Double.POSITIVE_INFINITY})
            require(!selection.request(invalid), "Accepted invalid selector " + invalid);
        require(selection.requested() == 0 && selection.generation() == 0, "Invalid request mutated state");
        require(selection.beginProbe(35) == -1, "Detached probe");
        selection.attach();
        require(selection.beginProbe(28) == -1 && selection.reason().equals("api_below_29"), "API floor");
        require(selection.request(1), "Force GLES rejected");
        require(selection.beginProbe(35) == -1 && selection.reason().equals("force_gles"), "Force probed");
        require(selection.request(0), "Auto rejected");
        long first = selection.beginProbe(29);
        require(first >= 0 && selection.beginProbe(35) == -1, "Duplicate probe");
        require(selection.complete(first, false) && selection.reason().equals("probe_rejected"), "Rejection lost");
        require(selection.request(0) && selection.reason().equals("probe_rejected"), "Repeated default cleared rejection");
        require(selection.beginProbe(35) == -1, "Repeated read retried rejection");
        selection.detach(); selection.attach();
        require(selection.beginProbe(35) == -1 && selection.reason().equals("probe_rejected"), "Reattach cleared rejection");
        selection.ruleDefault(1); selection.ruleDefault(0);
        require(selection.beginProbe(35) == -1 && selection.reason().equals("probe_rejected"), "Rules cleared rejection");
        selection.request(1); selection.request(0);
        long second = selection.beginProbe(35);
        require(second > first, "Explicit retry did not advance");
        selection.request(1); selection.request(0);
        require(selection.beginProbe(35) == -1, "Tap storm queued a second probe");
        require(!selection.complete(second, true), "Old generation adopted");
        long third = selection.beginProbe(35);
        require(third > second, "Coalesced latest request lost");
        selection.detach(); selection.attach();
        require(selection.beginProbe(35) == -1, "Reattach overlapped old probe");
        require(!selection.complete(third, false), "Detached result adopted");
        long fourth = selection.beginProbe(35);
        require(fourth > third, "Completion cleanup stranded busy state");
        require(selection.complete(fourth, true) && selection.reason().equals("development_gate"), "Preliminary probe bypassed gate");
        require(selection.probeReady(), "Current accepted probe unavailable to explicit Debug test");
        require(!selection.complete(fourth, false), "Duplicate completion accepted");
        selection.request(1);
        require(!selection.probeReady(), "Force GLES retained diagnostic permission");
        require(selection.reason().equals("force_gles"), "Wrong Force reason");
        System.out.println("BACKEND_SELECTION_PASS invalid=6 apiFloor forceGles singleFlight coalescing stale detach quarantine retry gate");
    }
}
