package com.iosmaps.renderer.demo;

import java.util.HashMap;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;

/**
 * Purpose: retain reversible fade clocks and small world-space placements independently of word textures.
 * Invocation: MapRoadLabels begins a GL frame, samples accepted labels, then finishes that frame.
 * Contract: GL-thread only; names plus exact world anchors identify placements across cache/composition
 * rebuilds. Camera coordinates and glyph texture IDs never identify an animation. Only accepted labels
 * with ready textures start a clock. Absent placements remain until their fade reaches zero; visibility
 * is settled for the complete frame before starting an exit. Road placements keep a reference to their
 * immutable RoadLabel (name + its own road polyline) and tile origin, so an exiting name keeps bending
 * along its road; no tile or GL object is retained.
 * Duration is captured per transition; reversing samples current opacity without resetting to an endpoint.
 * Visual: new names ease in, departing names ease out, continuously drawn names do not restart.
 * Verification: host timing/state checks with actual decoded street labels; phone presentation unverified.
 */
final class RoadLabelFade {
    // Shared placement identity for fade clocks and asynchronous depth-query ownership.
    static final class Key {
        final String text;
        final long x, y;
        Key(String text, double x, double y) {
            this.text = text;
            this.x = Double.doubleToLongBits(x == 0 ? 0 : x);
            this.y = Double.doubleToLongBits(y == 0 ? 0 : y);
        }
        @Override public int hashCode() { return 31 * (31 * text.hashCode() + Long.hashCode(x)) + Long.hashCode(y); }
        @Override public boolean equals(Object other) {
            if (!(other instanceof Key)) return false;
            Key key = (Key) other;
            return x == key.x && y == key.y && text.equals(key.text);
        }
    }

    static final class Placement {
        final String text;
        final double x, y;
        double dx, dy;
        long start, duration, frame;
        float from, target = 1f, opacity;
        int direction;
        NativeMapGeometry.RoadLabel shape;
        double tileX, tileY, span;
        Placement(String text, double x, double y, long start, long duration) {
            this.text = text; this.x = x; this.y = y; this.start = start; this.duration = duration;
        }
    }

    private final Map<Key, Placement> shown = new HashMap<>();
    private final ArrayList<Placement> outgoing = new ArrayList<>();
    private long frame, now, duration;

    void beginFrame(long now, long duration) {
        frame++; this.now = now; this.duration = Math.max(0, duration);
    }

    // Purpose: sample/reverse a time-based quadratic tween after actual layout/texture acceptance.
    // Invocation: once per accepted placement in MapRoadLabels.draw, including alpha-zero first frames.
    // Contract: a fixed-duration tween; zero duration immediately returns one. No frame-rate-dependent
    // increments, physics, timers, geometry retention or GL calls. The caller requests another frame below one.
    // Visual: text and its halo share one opacity; the current road anchor still controls every frame.
    // Verification: start/mid/end, redraw, independent placements, delayed admission and reset host checks.
    float opacity(String text, double x, double y, double dx, double dy) {
        Key key = new Key(text, x, y);
        Placement state = shown.get(key);
        if (state == null) { state = new Placement(text, x, y, now, duration); shown.put(key, state); }
        else if (state.target == 0f) retarget(state, 1f);
        state.frame = frame;
        state.dx = dx; state.dy = dy;
        return sample(state);
    }

    // Purpose: remember the road a shown name sits on so its exit fade keeps the curved letter layout.
    // Invocation: right after opacity() for an accepted road label. Contract: references only, no copies.
    void shape(String text, double x, double y, NativeMapGeometry.RoadLabel label, double tileX, double tileY, double span) {
        Placement state = shown.get(new Key(text, x, y));
        if (state == null) return;
        state.shape = label; state.tileX = tileX; state.tileY = tileY; state.span = span;
    }

    // Purpose: preserve native road reading direction through its signed camera-right deadband.
    // Invocation: after opacity admission, or on a retained outgoing placement; no camera/GL ownership.
    // Contract: VectorKit updateTextLayoutOptions uses +/-0.01 by default. Normalize only to +/-180;
    // forcing +/-90 again would erase the deadband. Both entering and exiting labels share this state.
    // Visual: avoids repeated 180-degree reversal near a vertical road. Verification: real-label host checks.
    float angle(String text, double x, double y, float projected, double right, double deadband) {
        return angle(shown.get(new Key(text, x, y)), projected, right, deadband);
    }
    static float angle(Placement state, float projected, double right, double deadband) {
        if (state.direction == 0) state.direction = right < 0 ? -1 : 1;
        else if (right < -deadband) state.direction = -1;
        else if (right > deadband) state.direction = 1;
        // One float operation avoids rounding at +180 before subtracting 360; zero retains +180.
        return state.direction < 0 ? (projected > 0f ? projected - 180f : projected + 180f) : projected;
    }

    // Purpose: fade rejected/removed placements after the complete current layout has confirmed absence.
    // Invocation: MapRoadLabels after submitting every accepted label, then draws these retained world anchors.
    // Contract: one central completion gate removes only zero-opacity exits; incoming matches are processed
    // first so rapid zoom reversal preserves opacity. A zero-duration transition explicitly disables fading.
    // Visual: outgoing text follows the current camera throughout its fade, including when source tiles leave.
    // Verification: outgoing retention/completion/reversal and empty-scene host checks; phone UI unverified.
    List<Placement> endFrame() {
        outgoing.clear();
        var entries = shown.values().iterator();
        while (entries.hasNext()) {
            Placement state = entries.next();
            if (state.frame == frame) continue;
            if (state.target != 0f) retarget(state, 0f);
            if (sample(state) <= 0f) entries.remove();
            else outgoing.add(state);
        }
        return outgoing;
    }

    private void retarget(Placement state, float target) {
        state.from = sample(state); state.target = target; state.start = now;
        state.duration = (long) (duration * Math.abs(target - state.from));
    }

    private float sample(Placement state) {
        float progress = state.duration == 0 ? 1f : Math.min(1f, Math.max(0f, (float) (now - state.start) / state.duration));
        float eased = state.target > state.from ? progress * (2f - progress) : progress * progress;
        state.opacity = state.from + (state.target - state.from) * eased;
        return state.opacity;
    }

    boolean isEmpty() { return shown.isEmpty(); }
    void clear() { shown.clear(); outgoing.clear(); }
}
