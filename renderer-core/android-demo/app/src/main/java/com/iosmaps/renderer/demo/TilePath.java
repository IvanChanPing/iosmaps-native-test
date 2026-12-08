package com.iosmaps.renderer.demo;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicLong;

/** Purpose: retain the decoder's exact linear contours as reusable GPU triangles.
 * Invocation: NativeMapGeometry uses the same moveTo/lineTo/close calls as before;
 * prepare runs on TileStore's worker after complete tile composition.
 * Contract: no curve inference or coordinate resampling. Fill fans use signed
 * stencil winding; round strokes use segment rectangles plus analytic disks.
 * Width is a draw uniform, so zoom/pan never rebuild these vertices. Published
 * arrays are immutable; building after preparation is rejected.
 * Verification: pure-Java fixture export and host GLES rendering checks; Android
 * integration still requires its authorized APK/UI acceptance.
 */
final class TilePath {
    // Purpose: keep a GPU path lookup stable without making the GPU cache own packed Java arrays.
    // Invocation: NativeGpuRenderer uploads/draws paths in Map and 3D scenes.
    // Contract: identity is unique across worker-created paths and survives repeated draws only for this path.
    // Verification: source lookup/eviction review and Java parse; on-device memory result remains untested.
    private static final AtomicLong NEXT_GPU_ID = new AtomicLong();
    final long gpuId = NEXT_GPU_ID.getAndIncrement();
    private ArrayList<float[]> contours = new ArrayList<>();
    private float[] current = new float[16];
    private int used;
    private float[] vertices;
    private boolean stroke;
    private boolean triangles;
    // Compact GPU form (Claude 2026-12-01, MapLibre-style): 12-byte vertices + optional index buffer, built on the
    // tile worker by pack(); the 20-byte float form is dropped afterwards to halve heap use.
    private boolean prepared, wideIndices;
    private byte[] packedVertices, packedIndices;
    private int vertexCount;
    static boolean keepLegacyForTest;   // host test only: keep the old float form to compare against
    // Fill triangulation counters (worker threads), logged by MapRoadLabels' roadLabelDiag line.
    static final AtomicLong FILL_RINGS = new AtomicLong(), FILL_FALLBACK_PATHS = new AtomicLong();
    private static final int[] ONE_TRIANGLE = {0, 1, 2};

    void moveTo(float x, float y) { seal(); lineTo(x, y); }
    void lineTo(float x, float y) {
        if (prepared) throw new IllegalStateException("Prepared tile path is immutable");
        if (!Float.isFinite(x) || !Float.isFinite(y)) throw new IllegalArgumentException("Non-finite tile coordinate");
        if (used == current.length) current = Arrays.copyOf(current, Math.multiplyExact(used, 2));
        current[used++] = x; current[used++] = y;
    }
    void close() {
        if (used >= 2 && (current[used - 2] != current[0] || current[used - 1] != current[1])) {
            lineTo(current[0], current[1]);
        }
    }
    private void seal() {
        if (prepared) throw new IllegalStateException("Prepared tile path is immutable");
        if (used != 0) { contours.add(Arrays.copyOf(current, used)); used = 0; }
    }

    // Purpose: compile immutable contour topology once, away from both frame threads.
    // Invocation: NativeMapGeometry.prepareGpu after style/layer composition finishes.
    // Contract: stride is five float32 values: XY, expansion XY, disk flag. Repeated
    // preparation with the same mode is free; a conflicting mode is an explicit error.
    // Verification: host compiles this exact Java owner and renders its real-data output.
    void prepare(boolean asStroke) {
        if (prepared) {
            if (stroke != asStroke) throw new IllegalStateException("Tile path mode changed");
            return;
        }
        seal(); stroke = asStroke;
        // Fills (2026-12-04, iOS geo::Triangulator::earclipPolygon): every ring is ear-clipped here on the worker so
        // the GL thread can draw plain triangles instead of the stencil-winding pass. Apple rings are simple and
        // hole-free (see EarClip header), so the union of the rings' triangles equals the old nonzero stencil fill.
        // If any ring's triangles do not cover exactly its area, the whole path keeps the old fan + stencil fill.
        int[][] ears = null;
        if (!asStroke) {
            ears = new int[contours.size()][];
            for (int k = 0; ears != null && k < ears.length; k++) {
                float[] c = contours.get(k);
                int n = fillPoints(c);
                // A 3-point ring is already its triangle: emitted unchanged (same bytes as before for surface,
                // crosswalk and roof meshes, incl. zero-area ones); only larger rings are ear-clipped.
                int[] t = n == 3 ? ONE_TRIANGLE : EarClip.triangulate(c, n);
                if (t == null) ears = null; else ears[k] = t;
            }
            FILL_RINGS.addAndGet(contours.size());
            if (ears == null) FILL_FALLBACK_PATHS.incrementAndGet();
        }
        triangles = ears != null;
        long count = 0;
        for (int k = 0; k < contours.size(); k++) {
            float[] c = contours.get(k);
            int n = c.length / 2;
            if (!asStroke) n = fillPoints(c);
            count += asStroke ? 6L * n + 6L * Math.max(0, n - 1) : ears != null ? ears[k].length : 3L * Math.max(0, n - 2);
        }
        vertices = new float[Math.toIntExact(Math.multiplyExact(count, 5L))];
        int at = 0;
        for (int k = 0; k < contours.size(); k++) {
            float[] c = contours.get(k);
            int n = c.length / 2;
            if (ears != null) {
                for (int index : ears[k]) at = put(at, c[2 * index], c[2 * index + 1], 0, 0, 0);
            } else if (!asStroke) {
                n = fillPoints(c);
                for (int i = 1; i + 1 < n; i++) {
                    at = put(at, c[0], c[1], 0, 0, 0);
                    at = put(at, c[i * 2], c[i * 2 + 1], 0, 0, 0);
                    at = put(at, c[i * 2 + 2], c[i * 2 + 3], 0, 0, 0);
                }
            } else {
                for (int i = 0; i < n; i++) {
                    float x = c[2 * i], y = c[2 * i + 1];
                    at = put(at, x, y, -1, -1, 1); at = put(at, x, y, 1, -1, 1);
                    at = put(at, x, y, -1, 1, 1); at = put(at, x, y, -1, 1, 1);
                    at = put(at, x, y, 1, -1, 1); at = put(at, x, y, 1, 1, 1);
                    if (i + 1 == n) continue;
                    float bx = c[2 * i + 2], by = c[2 * i + 3];
                    double length = Math.hypot(bx - x, by - y);
                    float nx = length == 0 ? 0 : (float) ((y - by) / length);
                    float ny = length == 0 ? 0 : (float) ((bx - x) / length);
                    at = put(at, x, y, nx, ny, 0); at = put(at, x, y, -nx, -ny, 0);
                    at = put(at, bx, by, nx, ny, 0); at = put(at, bx, by, nx, ny, 0);
                    at = put(at, x, y, -nx, -ny, 0); at = put(at, bx, by, -nx, -ny, 0);
                }
            }
        }
        if (at != vertices.length) throw new IllegalStateException("Incomplete tile vertex packing");
        ArrayList<float[]> source = contours;
        contours = null; current = null;
        pack();
        prepared = true;
        if (!keepLegacyForTest) vertices = null;
        if (wantLods) buildLods(source, asStroke);
    }

    // Distance copies (Claude 2026-12-08, user: "make one or two trimmed copies of its street and area outlines, each
    // for a step further away; draw the copy that matches how far away the tile really is; drop shapes smaller than a
    // pixel; record the triangle counts"). Sources: Leaflet Polyline smoothFactor and OpenLayers SIMPLIFY_TOLERANCE
    // (Douglas-Peucker to ~0.5 px), tippecanoe per-zoom simplification + tiny-polygon reduction. Coordinates here are
    // tile-normalized (0..1), so LOD_TOLERANCE[i] is the error in tile widths: copy i is exact to 1 px while the tile
    // is at most 1/LOD_TOLERANCE[i] px wide on screen (256 px and 64 px). Fill rings smaller than the tolerance are
    // dropped (they would be sub-pixel); road lines are never dropped (tile-edge stubs join neighbours). A copy is kept
    // only when it saves at least a quarter of the vertices. Built on the tile worker; never on the GL thread.
    static final float[] LOD_TOLERANCE = {1f / 256f, 1f / 64f};
    static final AtomicLong LOD_PATHS = new AtomicLong(), LOD_BYTES = new AtomicLong();
    private boolean wantLods;
    private TilePath[] lods;   // null or LOD_TOLERANCE.length entries, each null (no saving) or a prepared copy
    void prepareWithLods(boolean asStroke) { if (!prepared) wantLods = true; prepare(asStroke); }
    private void buildLods(ArrayList<float[]> source, boolean asStroke) {
        if (source == null || vertexCount < 64) return;
        TilePath[] out = new TilePath[LOD_TOLERANCE.length];
        boolean any = false;
        for (int l = 0; l < out.length; l++) {
            float tol = LOD_TOLERANCE[l];
            TilePath copy = new TilePath();
            int kept = 0;
            for (float[] c : source) {
                float[] r = simplify(c, tol);
                if (asStroke) { if (r.length < 4) continue; }
                else {
                    if (r.length < 8) continue;   // fewer than 3 distinct points + closing point: sub-pixel sliver
                    float minX = Float.MAX_VALUE, maxX = -Float.MAX_VALUE, minY = Float.MAX_VALUE, maxY = -Float.MAX_VALUE;
                    for (int i = 0; i < c.length; i += 2) {
                        minX = Math.min(minX, c[i]); maxX = Math.max(maxX, c[i]);
                        minY = Math.min(minY, c[i + 1]); maxY = Math.max(maxY, c[i + 1]);
                    }
                    if (Math.max(maxX - minX, maxY - minY) < tol) continue;   // shape smaller than a pixel
                }
                copy.moveTo(r[0], r[1]);
                for (int i = 2; i < r.length; i += 2) copy.lineTo(r[i], r[i + 1]);
                kept++;
            }
            if (kept == 0) continue;
            copy.prepare(asStroke);
            if (copy.vertexCount > vertexCount * 3 / 4) continue;
            out[l] = copy; any = true;
            LOD_PATHS.incrementAndGet(); LOD_BYTES.addAndGet(copy.byteSize());
        }
        if (any) lods = out;
    }
    /** Douglas-Peucker on an x,y array (iterative); keeps both end points (a closed ring keeps its closing point). */
    static float[] simplify(float[] c, float tol) {
        int n = c.length / 2;
        if (n <= 2) return c;
        boolean[] keep = new boolean[n];
        keep[0] = true; keep[n - 1] = true;
        int[] stack = new int[2 * n]; int sp = 0;
        stack[sp++] = 0; stack[sp++] = n - 1;
        double tol2 = (double) tol * tol;
        while (sp > 0) {
            int b = stack[--sp], a = stack[--sp];
            if (b - a < 2) continue;
            double ax = c[2 * a], ay = c[2 * a + 1], dx = c[2 * b] - ax, dy = c[2 * b + 1] - ay, len2 = dx * dx + dy * dy;
            double best = -1; int at = -1;
            for (int i = a + 1; i < b; i++) {
                double px = c[2 * i] - ax, py = c[2 * i + 1] - ay, d2;
                if (len2 == 0) d2 = px * px + py * py;
                else { double t = Math.max(0, Math.min(1, (px * dx + py * dy) / len2)); double ex = px - t * dx, ey = py - t * dy; d2 = ex * ex + ey * ey; }
                if (d2 > best) { best = d2; at = i; }
            }
            if (best > tol2) { keep[at] = true; stack[sp++] = a; stack[sp++] = at; stack[sp++] = at; stack[sp++] = b; }
        }
        int m = 0; for (boolean k : keep) if (k) m++;
        float[] r = new float[2 * m]; int j = 0;
        for (int i = 0; i < n; i++) if (keep[i]) { r[j++] = c[2 * i]; r[j++] = c[2 * i + 1]; }
        return r;
    }
    /** The copy to draw for a tile shown tilePx screen pixels wide (1 px error budget * pxBudget); this when none fits. */
    TilePath lodFor(double tilePx, double pxBudget) {
        if (lods == null) return this;
        for (int l = lods.length - 1; l >= 0; l--)
            if (lods[l] != null && tilePx * LOD_TOLERANCE[l] <= pxBudget) return lods[l];
        return this;
    }
    /** Java heap held by this path and its distance copies (the LRU counts it; GPU bytes stay byteSize()). */
    long heapSize() {
        long t = byteSize();
        if (lods != null) for (TilePath l : lods) if (l != null) t += l.byteSize();
        return t;
    }
    /** Triangles this path draws (strokes: 2 per 4-vertex quad; fills: plain triangle list or fan). */
    long triangleCount() { return stroke ? vertexCount / 2 : vertexCount / 3; }
    // Decoded-tile cache for the distance copies (cache format 22); only the map layers that carry copies use these.
    void writeLods(java.io.DataOutputStream out) throws java.io.IOException {
        out.writeByte(lods == null ? 0 : lods.length);
        if (lods != null) for (TilePath l : lods) { out.writeBoolean(l != null); if (l != null) l.writePacked(out); }
    }
    void readLods(java.io.DataInputStream in) throws java.io.IOException {
        int n = in.readByte();
        if (n < 0 || n > LOD_TOLERANCE.length) throw new java.io.IOException("Bad cached LOD count");
        if (n == 0) return;
        TilePath[] r = new TilePath[LOD_TOLERANCE.length];
        for (int l = 0; l < n; l++) if (in.readBoolean()) { r[l] = new TilePath(); r[l].readPacked(in); }
        lods = r;
    }

    // Stroke vertices above come in groups of 6 = two triangles A,B,C + C,B,D (round-cap disk quad, then segment
    // quad). Keep the 4 distinct corners (group vertices 0,1,2,5) and index them 0,1,2,2,1,3: the same triangles
    // with 4 vertices instead of 6. Offsets become signed normalized bytes (±1 exact, normals within 1/127).
    // Fills stay a plain triangle list. Bytes are in native order for direct GL upload.
    private void pack() {
        int legacy = vertices.length / 5;
        java.nio.ByteOrder order = java.nio.ByteOrder.nativeOrder();
        if (stroke) {
            if (legacy % 6 != 0) throw new IllegalStateException("Stroke vertices not in quads");
            int groups = legacy / 6;
            vertexCount = Math.multiplyExact(groups, 4);
            wideIndices = vertexCount > 65536;
            java.nio.ByteBuffer v = java.nio.ByteBuffer.allocate(Math.multiplyExact(vertexCount, 12)).order(order);
            java.nio.ByteBuffer ix = java.nio.ByteBuffer.allocate(Math.multiplyExact(groups * 6, wideIndices ? 4 : 2)).order(order);
            int[] corners = {0, 1, 2, 5};
            for (int g = 0; g < groups; g++) {
                for (int k : corners) putPacked(v, g * 6 + k);
                int base = g * 4;
                int[] tri = {base, base + 1, base + 2, base + 2, base + 1, base + 3};
                for (int t : tri) { if (wideIndices) ix.putInt(t); else ix.putShort((short) t); }
            }
            packedVertices = v.array(); packedIndices = ix.array();
        } else {
            vertexCount = legacy;
            java.nio.ByteBuffer v = java.nio.ByteBuffer.allocate(Math.multiplyExact(vertexCount, 12)).order(order);
            for (int i = 0; i < legacy; i++) putPacked(v, i);
            packedVertices = v.array(); packedIndices = null;
        }
    }
    private void putPacked(java.nio.ByteBuffer out, int vertex) {
        int f = vertex * 5;
        out.putFloat(vertices[f]); out.putFloat(vertices[f + 1]);
        out.put((byte) Math.round(Math.max(-1f, Math.min(1f, vertices[f + 2])) * 127f));
        out.put((byte) Math.round(Math.max(-1f, Math.min(1f, vertices[f + 3])) * 127f));
        out.put((byte) (vertices[f + 4] > 0.5f ? 1 : 0));
        out.put((byte) 0);
    }
    // A closed contour ends with a copy of its first point; that point only adds a zero-area fan triangle.
    private static int fillPoints(float[] c) {
        int n = c.length / 2;
        return n > 3 && c[0] == c[2 * n - 2] && c[1] == c[2 * n - 1] ? n - 1 : n;
    }
    private int put(int at, float x, float y, float dx, float dy, float disk) {
        vertices[at++] = x; vertices[at++] = y; vertices[at++] = dx;
        vertices[at++] = dy; vertices[at++] = disk; return at;
    }
    float[] vertices() {   // host test only (keepLegacyForTest)
        if (vertices == null) throw new IllegalStateException("Legacy vertices not kept");
        return vertices;
    }
    byte[] vertexBytes() {
        if (!prepared) throw new IllegalStateException("Tile was not prepared on its worker");
        return packedVertices;
    }
    byte[] indexBytes() { return packedIndices; }
    boolean wideIndices() { return wideIndices; }
    int vertexCount() { return vertexCount; }

    // Decoded-tile disk cache (Claude 2026-12-01): the prepared GPU form, so a reopened app skips decoding.
    void writePacked(java.io.DataOutputStream out) throws java.io.IOException {
        if (!prepared) throw new IllegalStateException("Only prepared paths are cached");
        out.writeBoolean(stroke); out.writeBoolean(triangles); out.writeBoolean(wideIndices); out.writeInt(vertexCount);
        out.writeInt(packedVertices.length); out.write(packedVertices);
        out.writeInt(packedIndices == null ? -1 : packedIndices.length);
        if (packedIndices != null) out.write(packedIndices);
    }
    void copyPackedFrom(TilePath other) {
        if (prepared || !other.prepared) throw new IllegalStateException("Bad packed copy");
        stroke = other.stroke; triangles = other.triangles; wideIndices = other.wideIndices; vertexCount = other.vertexCount;
        packedVertices = other.packedVertices; packedIndices = other.packedIndices;
        contours = null; current = null; prepared = true;
    }
    // Purpose: accept arrays already in the packed GPU form (BuildingFootprints writes them directly).
    // Contract: same invariants as readPacked; the caller hands over ownership of both arrays.
    void adoptPacked(boolean asStroke, boolean onlyTriangles, boolean wide, int count, byte[] vertexBytes, byte[] indexBytes) {
        if (prepared || used != 0 || !contours.isEmpty()) throw new IllegalStateException("Adopted path must be empty");
        if (vertexBytes.length != Math.multiplyExact(count, 12)) throw new IllegalArgumentException("Bad packed vertices");
        stroke = asStroke; triangles = onlyTriangles; wideIndices = wide; vertexCount = count;
        packedVertices = vertexBytes; packedIndices = indexBytes;
        contours = null; current = null; prepared = true;
    }
    void readPacked(java.io.DataInputStream in) throws java.io.IOException {
        if (prepared || used != 0 || !contours.isEmpty()) throw new IllegalStateException("Cached path must be empty");
        stroke = in.readBoolean(); triangles = in.readBoolean(); wideIndices = in.readBoolean(); vertexCount = in.readInt();
        int n = in.readInt();
        if (n < 0 || n > (256 << 20) || n != vertexCount * 12) throw new java.io.IOException("Bad cached vertices");
        packedVertices = new byte[n]; in.readFully(packedVertices);
        int m = in.readInt();
        if (m < -1 || m > (256 << 20)) throw new java.io.IOException("Bad cached indices");
        if (m >= 0) { packedIndices = new byte[m]; in.readFully(packedIndices); }
        contours = null; current = null; prepared = true;
    }
    // Purpose: drop the Java copy once this path lives on the GPU (BuildingFootprints only).
    // Contract: counts/flags stay valid for drawing; vertexBytes() becomes null, so it can never be re-uploaded.
    private long releasedBytes = -1;
    void releasePacked() {
        if (!prepared || releasedBytes >= 0) return;
        releasedBytes = byteSize(); packedVertices = null; packedIndices = null;
    }
    boolean isStroke() { return stroke; }
    /** True when this fill is only separate triangles, so an opaque colour draws directly without the stencil
     *  winding pass. Since 2026-12-04 every fill whose rings ear-clip exactly (EarClip) is true; only a path with a
     *  ring that failed the exact-area check stays a stencil fan. */
    boolean isTriangles() { return triangles; }
    /** GPU/heap bytes of the packed vertices (5 floats each); 0 before prepare. */
    long byteSize() {
        if (releasedBytes >= 0) return releasedBytes;
        return prepared ? packedVertices.length + (packedIndices == null ? 0 : packedIndices.length) : 0;
    }
}
