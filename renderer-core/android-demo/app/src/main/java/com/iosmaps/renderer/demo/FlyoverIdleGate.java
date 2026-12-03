package com.iosmaps.renderer.demo;

/** Purpose: admit speculative Flyover work only after the visible map settles.
 * Invocation: NativeMapView reports interaction/lifecycle/store demand; the GL owner
 * reports completed foreground frames; Flyover workers query before each stage.
 * Contract: synchronized numeric metadata only, monotonic caller clock, no Android,
 * IO, callbacks or locks acquired from this owner. An admitted native operation is
 * not preemptible. A stale/slow frame closes admission until fresh evidence arrives.
 * Verification: host policy checks and source parsing; device latency unmeasured.
 */
public final class FlyoverIdleGate {
    private boolean enabled, visible, foreground, busy = true, frameReady;
    private long activityAt, frameAt = -1;
    private long quietMs = 1000, freshMs = 1500, budgetNs = 4_000_000;

    /** Purpose: apply live test policy without changing foreground Flyover quality.
     * Invocation: UI idle callback. Contract: settings clamp to nonnegative bounds.
     * Verification: host tests cover quiet-window and frame-evidence boundaries. */
    public synchronized void configure(boolean on, long quiet, long fresh, long budget) {
        enabled = on;
        quietMs = Math.max(0, quiet);
        freshMs = Math.max(1, fresh);
        budgetNs = Math.max(1, budget);
    }

    /** Purpose: revoke speculative admission on camera/input/lifecycle changes.
     * Invocation: UI before scheduling visible work. Contract: no delayed revocation.
     * Verification: host checks hold a stationary finger and simulate resume. */
    public synchronized void activity(long now) {
        activityAt = now;
        frameReady = false;
    }

    public synchronized void update(long now, boolean flyoverVisible, boolean active, boolean work) {
        if (visible != flyoverVisible || foreground != active || work) activity(now);
        visible = flyoverVisible;
        foreground = active;
        busy = work;
    }

    /** Purpose: distinguish a quiet UI queue from an actually caught-up GL frame.
     * Invocation: GL after map/labels, then again after any speculative upload.
     * Contract: duration is CPU submission time, not a GPU fence or zero-jank proof.
     * Verification: host checks reject pending labels/uploads and overruns. */
    public synchronized void frame(long now, long durationNs, boolean pending) {
        frameAt = now;
        frameReady = !pending && durationNs >= 0 && durationNs <= budgetNs;
        if (!frameReady) activityAt = now;
    }

    public synchronized boolean quiet(long now) {
        return enabled && foreground && !visible && !busy && now - activityAt >= quietMs;
    }

    public synchronized boolean allows(long now) {
        return quiet(now) && frameReady && frameAt >= 0 && now - frameAt <= freshMs;
    }

    public synchronized boolean isWarming() { return !visible; }
    public synchronized boolean isEnabled() { return enabled; }
}
