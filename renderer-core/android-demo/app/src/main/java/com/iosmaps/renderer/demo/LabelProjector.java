package com.iosmaps.renderer.demo;

/**
 * LabelProjector — projects label anchors / road polylines to screen pixels and runs the iOS curved-road layout.
 * Moved unchanged out of MapRoadLabels (2026-12-04) so the background label stager (LabelStager) and the GL
 * display pass each own one instance: all fields are per-thread scratch, nothing is shared.
 * Contract: begin() once per frame/staging with the immutable Scene and viewport; outputs are screen XY (Y down);
 * the existing perspective/depth clipping is unchanged. place() leaves `anchor` projected and `layout` filled.
 * Verification: same algebra as before the move (source diff review); host layout checks via RoadLabelPath.
 */
final class LabelProjector {
    final RoadLabelPath layout = new RoadLabelPath();
    final float[] anchor = new float[2], tangent = new float[2];
    private final float[] vertex = new float[2];
    private float[] pathX = new float[64], pathY = new float[64];
    private NativeGpuRenderer.Scene scene;
    private int width, height;
    private double distance, cb, sb, cp, sp;

    void begin(NativeGpuRenderer.Scene scene, int width, int height) {
        this.scene = scene; this.width = width; this.height = height;
        distance = height * 0.5 / Math.tan(Math.toRadians(NativeGpuRenderer.BUILDING_FOV_DEG) / 2);
        cb = Math.cos(scene.bearing); sb = Math.sin(scene.bearing);
        cp = Math.cos(scene.pitch); sp = Math.sin(scene.pitch);
    }

    double cosBearing() { return cb; }
    double sinBearing() { return sb; }

    boolean project(NativeGpuRenderer.Tile tile, float x, float y, float[] out) {
        return projectWorld(tile.x + x * tile.span, tile.y + tile.span - y * tile.span, out);
    }

    // Project a Y-down world point through the current map camera. Returns false behind the camera.
    boolean projectWorld(double x, double y, float[] out) {
        double flatX = (x - scene.x) * scene.unit;
        double flatY = -(y - scene.y) * scene.unit;
        double rx = cb * flatX - sb * flatY, ry = sb * flatX + cb * flatY;
        double depth = distance + ry * sp;
        if (depth <= 1e-3) return false;
        out[0] = (float) (width * 0.5 + rx * distance / depth);
        out[1] = (float) (height * 0.5 - ry * cp * distance / depth);
        return Float.isFinite(out[0]) && Float.isFinite(out[1]);
    }

    // Project one label's road polyline and anchor, then run the iOS layout on it. Vertices behind the camera
    // (pitched view) cut the road; only the contiguous projected run around the anchor segment is walked.
    int place(double tileX, double tileY, double span, NativeMapGeometry.RoadLabel label, float[] cut, float scale,
              boolean reverse, float bendShort, float bendLong) {
        int n = label.path.length / 2;
        if (pathX.length < n) { pathX = new float[Math.max(n, pathX.length * 2)]; pathY = new float[pathX.length]; }
        for (int i = 0; i < n; i++) {
            boolean seen = projectWorld(tileX + label.path[2 * i] * span, tileY + span - label.path[2 * i + 1] * span, vertex);
            pathX[i] = seen ? vertex[0] : Float.NaN; pathY[i] = vertex[1];
        }
        int seg = label.seg;
        if (Float.isNaN(pathX[seg]) || Float.isNaN(pathX[seg + 1])) return RoadLabelPath.OFF_PATH;
        int lo = seg, hi = seg + 1;
        while (lo > 0 && !Float.isNaN(pathX[lo - 1])) lo--;
        while (hi < n - 1 && !Float.isNaN(pathX[hi + 1])) hi++;
        if (lo > 0) {
            System.arraycopy(pathX, lo, pathX, 0, hi - lo + 1); System.arraycopy(pathY, lo, pathY, 0, hi - lo + 1);
        }
        if (!projectWorld(tileX + label.x * span, tileY + span - label.y * span, anchor)) return RoadLabelPath.OFF_PATH;
        float along = layout.arcAt(pathX, pathY, seg - lo, anchor[0], anchor[1]);
        return layout.layout(pathX, pathY, hi - lo + 1, along, cut, cut.length - 1, scale, reverse, bendShort, bendLong);
    }
}
