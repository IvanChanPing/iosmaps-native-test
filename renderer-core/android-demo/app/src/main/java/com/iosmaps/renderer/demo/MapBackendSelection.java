package com.iosmaps.renderer.demo;

/** Purpose: pure selection/generation policy shared by the UI controller and host tests.
 * Invocation: numeric TESTAPP_RENDER_BACKEND updates and asynchronous probe completion.
 * Contract: exact 0/1 only; each actual change or attachment starts a new generation.
 * One probe per generation; reattachment never clears a rejected attempt. Only an
 * explicit Force GLES to Auto change retries it. Old results never publish. A successful preliminary probe
 * still leaves GLES active behind the development gate. No Android or native loading here.
 * Verification: VerifyMapBackendSelection covers invalid values, retries and stale results.
 */
final class MapBackendSelection {
    static final int AUTO = 0, FORCE_GLES = 1;
    private int requested = AUTO;
    private long generation, attempted = -1, inFlight = -1;
    private boolean attached, rejected, probeOk;
    private String reason = "development_gate";

    static boolean valid(double value) { return value == AUTO || value == FORCE_GLES; }
    int requested() { return requested; }
    long generation() { return generation; }
    String reason() { return reason; }
    boolean probeReady() { return attached && requested == AUTO && probeOk && !rejected; }
    boolean request(double value) {
        return request(value, true);
    }
    // Rules can change a first-use default, but are never an explicit retry action.
    boolean ruleDefault(double value) { return request(value, false); }
    private boolean request(double value, boolean explicit) {
        if (!valid(value)) return false;
        int next = (int) value;
        if (next != requested) {
            requested = next; generation++; probeOk = false;
            if (next == AUTO && explicit) rejected = false;
            reason = requested == FORCE_GLES ? "force_gles" : rejected ? "probe_rejected" : "development_gate";
        }
        return true;
    }
    void attach() { if (!attached) { attached = true; generation++; probeOk = false; } }
    void detach() { attached = false; generation++; probeOk = false; }
    long beginProbe(int sdk) {
        if (!attached || requested != AUTO || rejected || attempted == generation || inFlight >= 0) return -1;
        if (sdk < 29) { reason = "api_below_29"; return -1; }
        attempted = generation;
        inFlight = generation;
        return generation;
    }
    boolean complete(long token, boolean preliminaryOk) {
        // Completion always releases its own busy slot, even after detach/switch.
        // Stale publication is rejected separately; never remove this cleanup callback.
        if (token != inFlight) return false;
        inFlight = -1;
        if (!attached || requested != AUTO || token != generation) return false;
        rejected = !preliminaryOk;
        probeOk = preliminaryOk;
        reason = preliminaryOk ? "development_gate" : "probe_rejected";
        return true;
    }
}
