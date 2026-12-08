package com.iosmaps.renderer.demo;

import java.util.ArrayList;
import java.util.List;

/**
 * Lane dashes (Claude 2026-12-08, user: "lanes not being dashed"). iOS draws every style-58 lane strip as a DaVinci
 * ground ribbon textured with the lane's DvMt material (lane_marking texture): U runs across the line (U=0 on the +normal
 * side), V is ONE running distance over all strips of the material in the tile, and the texture repeats every
 * W x imageHeight / imageWidth metres, W = the material's key-10 width at the current zoom (8781e79 davinci_ribbon.hpp,
 * VectorKit 0x1b68c9a58 / layoutRibbons 0x1b6aaeeb0). The red channel is the paint mask.
 * We do not texture on the GPU: the mask is turned into stripes (lit column runs) and, per stripe, the lit row runs of its
 * centre column; the polyline is cut into the lit pieces and moved sideways to the stripe centre. Verified real masks
 * (host probe /tmp/lanedash, 2026-12-08): 0x1102000000000298 6x180 = 2 m gap + 1 m dash; 0x1102000000000294 18x60 =
 * two 0.1 m solid stripes 0.1 m apart; 0x110200000000025e 14x196 = two 0.65 m dashes per 1.82 m. No texture = solid.
 */
final class LaneDash {
    private LaneDash() {}

    /** Tile being decoded: integer zoom (picks the material's per-zoom width) and metres per tile unit (tile coords 0..1). */
    static final class Context {
        final int zoom; final double metresPerUnit;
        Context(int zoom, double metresPerUnit) { this.zoom = zoom; this.metresPerUnit = metresPerUnit; }
        static Context of(TileKey key) {
            double n = Math.pow(2, key.z), lat = Math.atan(Math.sinh(Math.PI * (1 - 2 * (key.y + 0.5) / n)));
            return new Context(key.z, 40075016.686 * Math.cos(lat) / n);
        }
    }

    /** One lane material at one zoom. widthM = full ribbon width in metres; repeatM 0 = no texture (solid). */
    static final class Pattern {
        final float widthM, repeatM;
        final float[] centre, width;   // per stripe, fractions of widthM (U)
        final float[][] on;            // per stripe: lit [start, end) fractions of the repeat; null = always lit
        Pattern(float widthM, float repeatM, float[] centre, float[] width, float[][] on) {
            this.widthM = widthM; this.repeatM = repeatM; this.centre = centre; this.width = width; this.on = on;
        }
        int stripes() { return centre.length; }
        @Override public String toString() {
            StringBuilder b = new StringBuilder("w=").append(widthM).append(" repeat=").append(repeatM).append(" stripes=");
            for (int s = 0; s < centre.length; s++) {
                b.append('[').append(centre[s]).append('/').append(width[s]).append(" on=");
                if (on[s] == null) b.append("all"); else for (float f : on[s]) b.append(f).append(',');
                b.append(']');
            }
            return b.toString();
        }
    }

    static Pattern solid(float widthM) {
        return new Pattern(widthM, 0, new float[]{0.5f}, new float[]{1}, new float[][]{null});
    }

    /** mask = row-major w x h, true where the red channel is lit (> 127). */
    static Pattern fromMask(float widthM, int w, int h, boolean[] mask) {
        if (w <= 0 || h <= 0 || mask.length < w * h) return solid(widthM);
        int bestRow = -1, best = 0;
        for (int y = 0; y < h; y++) {
            int lit = 0;
            for (int x = 0; x < w; x++) if (mask[y * w + x]) lit++;
            if (lit > best) { best = lit; bestRow = y; }
        }
        if (bestRow < 0) return solid(widthM);
        ArrayList<int[]> cols = new ArrayList<>();
        for (int x = 0; x < w; ) {
            if (!mask[bestRow * w + x]) { x++; continue; }
            int x0 = x;
            while (x < w && mask[bestRow * w + x]) x++;
            cols.add(new int[]{x0, x});
        }
        int n = cols.size();
        float[] centre = new float[n], width = new float[n];
        float[][] on = new float[n][];
        for (int s = 0; s < n; s++) {
            int x0 = cols.get(s)[0], x1 = cols.get(s)[1], cx = (x0 + x1 - 1) / 2;
            centre[s] = (x0 + x1) * 0.5f / w; width[s] = (x1 - x0) / (float) w;
            ArrayList<Float> runs = new ArrayList<>();
            boolean all = true;
            for (int y = 0; y < h; ) {
                if (!mask[y * w + cx]) { all = false; y++; continue; }
                int y0 = y;
                while (y < h && mask[y * w + cx]) y++;
                runs.add(y0 / (float) h); runs.add(y / (float) h);
            }
            if (all) on[s] = null;
            else { on[s] = new float[runs.size()]; for (int i = 0; i < runs.size(); i++) on[s][i] = runs.get(i); }
        }
        return new Pattern(widthM, widthM * h / (float) w, centre, width, on);
    }

    /**
     * Cuts one polyline (stride 2 = x,y or 3 = x,y,z, tile units) into the lit pieces of every stripe.
     * acc[0] carries the running distance in metres for this material across the tile's strips (native: one V per group).
     * out.get(s) receives stripe s's pieces (same stride), already moved sideways by (0.5 - centre) x W.
     */
    static void split(float[] p, int stride, double metresPerUnit, Pattern pat, double[] acc, List<List<float[]>> out) {
        int n = p.length / stride;
        if (n < 2 || !(metresPerUnit > 0)) return;
        double[] seg = new double[n - 1];
        for (int i = 0; i + 1 < n; i++) {
            double dx = p[(i + 1) * stride] - p[i * stride], dy = p[(i + 1) * stride + 1] - p[i * stride + 1];
            double dz = stride == 3 ? p[(i + 1) * stride + 2] - p[i * stride + 2] : 0;
            seg[i] = Math.sqrt(dx * dx + dy * dy + dz * dz) * metresPerUnit;
        }
        double start = acc[0];
        for (int s = 0; s < pat.stripes(); s++) {
            double offsetUnits = (0.5 - pat.centre[s]) * pat.widthM / metresPerUnit;
            if (pat.on[s] == null || !(pat.repeatM > 0)) {
                out.get(s).add(offset(p, stride, 0, n - 1, 0, 1, offsetUnits));
                continue;
            }
            double d = start;
            ArrayList<Float> cur = null;
            for (int i = 0; i + 1 < n; i++) {
                double len = seg[i];
                if (len <= 0) continue;
                double t = 0;
                while (t < len) {
                    double phase = frac((d + t) / pat.repeatM);
                    float[] runs = pat.on[s];
                    boolean lit = false; double next = 1;
                    for (int r = 0; r < runs.length; r += 2) {
                        if (phase >= runs[r] && phase < runs[r + 1]) { lit = true; next = runs[r + 1]; break; }
                        if (runs[r] > phase && runs[r] < next) next = runs[r];
                    }
                    double step = Math.max(1e-9, (next - phase) * pat.repeatM);
                    double t1 = Math.min(len, t + step);
                    if (lit) {
                        if (cur == null) { cur = new ArrayList<>(); addPoint(cur, p, stride, i, t / len, offsetUnits); }
                        addPoint(cur, p, stride, i, t1 / len, offsetUnits);
                    } else if (cur != null) { flush(cur, out.get(s)); cur = null; }
                    t = t1;
                }
                d += len;
            }
            if (cur != null) flush(cur, out.get(s));
        }
        for (double len : seg) acc[0] += len;
    }

    private static double frac(double v) { return v - Math.floor(v); }

    /** Point at fraction f of segment i, moved by off units along the segment's +normal (-ty, tx). */
    private static void addPoint(ArrayList<Float> cur, float[] p, int stride, int i, double f, double off) {
        int a = i * stride, b = (i + 1) * stride;
        double tx = p[b] - p[a], ty = p[b + 1] - p[a + 1], l = Math.hypot(tx, ty);
        double nx = l > 0 ? -ty / l : 0, ny = l > 0 ? tx / l : 0;
        cur.add((float) (p[a] + tx * f + nx * off));
        cur.add((float) (p[a + 1] + ty * f + ny * off));
        if (stride == 3) cur.add((float) (p[a + 2] + (p[b + 2] - p[a + 2]) * f));
    }

    private static void flush(ArrayList<Float> cur, List<float[]> sink) {
        float[] a = new float[cur.size()];
        for (int i = 0; i < a.length; i++) a[i] = cur.get(i);
        sink.add(a);
    }

    /** Whole polyline moved sideways; vertex normals averaged over the two neighbouring segments. */
    private static float[] offset(float[] p, int stride, int from, int to, double f0, double f1, double off) {
        if (off == 0) return p.clone();
        int n = p.length / stride;
        float[] o = p.clone();
        for (int i = 0; i < n; i++) {
            double nx = 0, ny = 0;
            for (int k = Math.max(0, i - 1); k <= Math.min(n - 2, i); k++) {
                double tx = p[(k + 1) * stride] - p[k * stride], ty = p[(k + 1) * stride + 1] - p[k * stride + 1];
                double l = Math.hypot(tx, ty);
                if (l > 0) { nx += -ty / l; ny += tx / l; }
            }
            double l = Math.hypot(nx, ny);
            if (l > 0) { o[i * stride] += (float) (nx / l * off); o[i * stride + 1] += (float) (ny / l * off); }
        }
        return o;
    }
}
