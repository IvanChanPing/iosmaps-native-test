package com.iosmaps.renderer.demo;

/**
 * Purpose: decide WHERE along a joined street its name is offered, and how often it repeats, the iOS way.
 * Invocation: MapRoadLabels, once per joined street line per frame, before layout/collision.
 * Contract: pure Java, no allocation. Lengths are screen pixels; fractions are of the line's own length.
 * Source rules (VectorKit 24B156, REA evidence claude-repeat-doupdatepositions / -roadmetricsforz / -spacing):
 *  - LineLabelPlacer::doUpdatePositions: n = (int)(lineLength / unit), k = largest power of two <= n
 *    (0 when n == 0). k < 3 -> one candidate at the middle. Otherwise candidates at i/k for i = 1..k-1,
 *    priority by bit level (1/2 first, then 1/4 and 3/4, then the odd eighths ...).
 *  - unit = repeat distance + label extent (extent term: our text width, UNVERIFIED vs iOS); LineLabelFeature::roadMetricsForZ sets the repeat distance to
 *    min(max(style value, default 300 pt, at least 10 pt), max(0.375 * (view width + height) pt, 10 pt)).
 *    Per-style overrides of the 300 pt default are not ported (UNVERIFIED which roads set one).
 *  - Not ported: the start/end-justified extra candidates (edge offset, style+0x2c) and dedupePlacements.
 * Visual: a street shows its name once, or a few times evenly spaced along long streets, instead of one
 * copy per map block.
 * Verification: RoadLabelRepeatsHostTest; phone look unverified.
 */
final class RoadLabelRepeats {
    private RoadLabelRepeats() {}

    /** Fills {@code out} with candidate fractions in priority order; returns how many. */
    static int fractions(float lineLength, float unit, float[] out) {
        if (!(lineLength > 0) || !(unit > 0)) return 0;
        int n = (int) (lineLength / unit);
        int k = n <= 0 ? 0 : Integer.highestOneBit(n);
        if (k < 3) { out[0] = 0.5f; return 1; }
        int count = 0;
        for (int step = k / 2; step >= 1 && count < out.length; step /= 2)
            for (int i = step; i < k && count < out.length; i += 2 * step) out[count++] = (float) i / k;
        return count;
    }

    /** Point at {@code fraction} of the polyline's length: out = {x, y, segment}. False for empty paths. */
    static boolean pointAt(float[] path, float fraction, float[] out) {
        int n = path.length / 2;
        if (n < 2) return false;
        double total = 0;
        for (int i = 1; i < n; i++) total += Math.hypot(path[2 * i] - path[2 * i - 2], path[2 * i + 1] - path[2 * i - 1]);
        if (!(total > 0)) return false;
        double target = total * Math.max(0, Math.min(1, fraction)), walked = 0;
        for (int i = 1; i < n; i++) {
            double len = Math.hypot(path[2 * i] - path[2 * i - 2], path[2 * i + 1] - path[2 * i - 1]);
            if (len == 0) continue;
            if (walked + len >= target || i == n - 1) {
                double f = Math.max(0, Math.min(1, (target - walked) / len));
                out[0] = (float) (path[2 * i - 2] + (path[2 * i] - path[2 * i - 2]) * f);
                out[1] = (float) (path[2 * i - 1] + (path[2 * i + 1] - path[2 * i - 1]) * f);
                out[2] = i - 1;
                return true;
            }
            walked += len;
        }
        return false;
    }
}
