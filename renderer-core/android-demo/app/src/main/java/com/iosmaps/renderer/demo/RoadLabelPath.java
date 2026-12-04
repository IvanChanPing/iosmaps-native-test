package com.iosmaps.renderer.demo;

/**
 * Purpose: lay a street name out letter-by-letter along its projected road, the way iOS does, and say
 * whether iOS would show it at all.
 * Invocation: MapRoadLabels, once per road-label candidate per frame, with the road polyline already
 * projected to screen pixels; also for outgoing (fading) labels with the bend check disabled.
 * Contract: pure Java, GL-thread only, no allocation after the scratch arrays have grown. Inputs are
 * screen pixels (Y down). Returns OK, OFF_PATH or BENT; glyph centres/tangents are valid only on OK.
 * Source rules (VectorKit 24B156, REA/Ghidra evidence in agent-work/.../rea-session/evidence):
 *  - CurvedTextLabelPart::findLineLayoutDirection 0x1b677390c: the reading direction is
 *    normalize(tangent(start) + tangent(middle) + tangent(end) + 3 * unit(end - start)) over the text's
 *    own width, centred on the anchor. If the road cannot be walked that far the label fails.
 *  - CurvedTextLabelPart::placeGlyphsOnRoadPath 0x1b68e8b94: each glyph record stores its path tangent
 *    (+0x14); the label is rejected (code 0x12) when the smallest dot product of neighbouring glyph
 *    tangents, clamped to [0,1], is below 0.8 for up to 3 glyphs or 0.6 for 4 or more. md::Label's
 *    constructor enables this check (+0x59c = 1) for every label except one feature class.
 *  - Walking off the end of the road fails the hiker (code 9): the label is not shown.
 * Visual: names bend with gentle curves, straight words stay straight, names over sharp bends or longer
 * than their road disappear instead of tilting across it.
 * Verification: host checks (RoadLabelPathHostTest); on-phone appearance not yet observed.
 */
final class RoadLabelPath {
    static final int OK = 0, OFF_PATH = 9, BENT = 0x12;

    float[] gx = new float[16], gy = new float[16], tx = new float[16], ty = new float[16];
    int glyphs;
    float dirX, dirY;
    private float[] cum = new float[64];

    /**
     * xs/ys: n projected road vertices. anchorS: screen arc length of the label anchor along them.
     * cuts: glyphs+1 increasing raster offsets (cuts[0] = 0, cuts[glyphs] = full advance).
     * scale: raster px -> screen px. reverse: lay glyphs from the far end (reading direction flipped).
     * bendShort/bendLong: iOS thresholds (0.8 / 0.6); a value <= 0 disables that bend check.
     */
    int layout(float[] xs, float[] ys, int n, float anchorS, float[] cuts, int count, float scale,
               boolean reverse, float bendShort, float bendLong) {
        glyphs = 0;
        if (n < 2 || count < 1) return OFF_PATH;
        if (cum.length < n) cum = new float[Math.max(n, cum.length * 2)];
        cum[0] = 0;
        // sqrt, not Math.hypot (slow strict fdlibm on ART); screen-pixel values cannot overflow.
        for (int i = 1; i < n; i++) { float dx = xs[i] - xs[i - 1], dy = ys[i] - ys[i - 1]; cum[i] = cum[i - 1] + (float) Math.sqrt(dx * dx + dy * dy); }
        float width = cuts[count] * scale, start = anchorS - width / 2, end = anchorS + width / 2;
        if (!(width > 0) || start < 0 || end > cum[n - 1]) return OFF_PATH;
        // findLineLayoutDirection: three tangents plus the chord weighted 3 (3 / |chord|).
        float sx = at(xs, n, start), sy = at(ys, n, start), ex = at(xs, n, end), ey = at(ys, n, end);
        float cx = ex - sx, cy = ey - sy, chord = (float) Math.sqrt(cx * cx + cy * cy);
        if (chord == 0) return OFF_PATH;
        float ax = cx * 3 / chord, ay = cy * 3 / chord;
        for (int sample = 0; sample < 3; sample++) {
            int k = segment(n, sample == 0 ? start : sample == 1 ? anchorS : end);
            float len = cum[k + 1] - cum[k];
            ax += (xs[k + 1] - xs[k]) / len; ay += (ys[k + 1] - ys[k]) / len;
        }
        float norm = (float) Math.sqrt(ax * ax + ay * ay);
        if (norm == 0) return OFF_PATH;
        dirX = ax / norm; dirY = ay / norm;
        if (gx.length < count) { int c = Math.max(count, gx.length * 2); gx = new float[c]; gy = new float[c]; tx = new float[c]; ty = new float[c]; }
        float minDot = 1;
        for (int i = 0; i < count; i++) {
            float centre = (cuts[i] + cuts[i + 1]) * 0.5f * scale;
            float s = reverse ? end - centre : start + centre;
            int k = segment(n, s);
            float len = cum[k + 1] - cum[k];
            float f = (s - cum[k]) / len;
            gx[i] = xs[k] + (xs[k + 1] - xs[k]) * f; gy[i] = ys[k] + (ys[k + 1] - ys[k]) * f;
            float sign = reverse ? -1 : 1;
            tx[i] = sign * (xs[k + 1] - xs[k]) / len; ty[i] = sign * (ys[k + 1] - ys[k]) / len;
            if (i > 0) minDot = Math.min(minDot, tx[i] * tx[i - 1] + ty[i] * ty[i - 1]);
        }
        glyphs = count;
        minDot = Math.max(0, Math.min(1, minDot));
        float limit = count > 3 ? bendLong : bendShort;
        return limit > 0 && minDot < limit ? BENT : OK;
    }

    // Segment index containing arc length s; zero-length segments are skipped so len > 0.
    private int segment(int n, float s) {
        int k = 0;
        while (k < n - 2 && (cum[k + 1] <= s || cum[k + 1] == cum[k])) k++;
        while (k > 0 && cum[k + 1] == cum[k]) k--;
        return k;
    }

    private float at(float[] v, int n, float s) {
        int k = segment(n, s);
        float len = cum[k + 1] - cum[k];
        return len == 0 ? v[k] : v[k] + (v[k + 1] - v[k]) * (s - cum[k]) / len;
    }

    /** Screen arc length of a point lying on segment seg at fraction t (perspective keeps it on the segment). */
    float arcAt(float[] xs, float[] ys, int seg, float px, float py) {
        float d = 0;
        for (int i = 1; i <= seg; i++) { float dx = xs[i] - xs[i - 1], dy = ys[i] - ys[i - 1]; d += (float) Math.sqrt(dx * dx + dy * dy); }
        float dx = px - xs[seg], dy = py - ys[seg];
        return d + (float) Math.sqrt(dx * dx + dy * dy);
    }
}
