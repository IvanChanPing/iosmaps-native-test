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
    // Contract: stride is five float32 values: XY, expansion XY, along-path distance (strokes; 0 for fills,
    // 2026-12-04 iOS dashes; the round-cap disk flag is now implied by both offsets being +-1). Repeated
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
                // along = distance from the contour start in tile units (dash phase; continuous across vertices).
                double along = 0;
                for (int i = 0; i < n; i++) {
                    float x = c[2 * i], y = c[2 * i + 1];
                    float d0 = (float) along;
                    at = put(at, x, y, -1, -1, d0); at = put(at, x, y, 1, -1, d0);
                    at = put(at, x, y, -1, 1, d0); at = put(at, x, y, -1, 1, d0);
                    at = put(at, x, y, 1, -1, d0); at = put(at, x, y, 1, 1, d0);
                    if (i + 1 == n) continue;
                    float bx = c[2 * i + 2], by = c[2 * i + 3];
                    double length = Math.hypot(bx - x, by - y);
                    float nx = length == 0 ? 0 : (float) ((y - by) / length);
                    float ny = length == 0 ? 0 : (float) ((bx - x) / length);
                    float d1 = (float) (along + length);
                    at = put(at, x, y, nx, ny, d0); at = put(at, x, y, -nx, -ny, d0);
                    at = put(at, bx, by, nx, ny, d1); at = put(at, bx, by, nx, ny, d1);
                    at = put(at, x, y, -nx, -ny, d0); at = put(at, bx, by, -nx, -ny, d1);
                    along += length;
                }
            }
        }
        if (at != vertices.length) throw new IllegalStateException("Incomplete tile vertex packing");
        contours = null; current = null;
        pack();
        prepared = true;
        if (!keepLegacyForTest) vertices = null;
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
        // Bytes 10-11 (2026-12-04): uint16 along-path distance in tile units * DIST_SCALE, wrapping every 8 tiles
        // (the shader's dash phase restarts there). Was: uint8 disk flag + pad; the shader now derives the disk.
        out.putShort((short) (Math.round(Math.max(0f, vertices[f + 4]) * DIST_SCALE) & 0xffff));
    }
    /** Packed along-path distance units per tile unit; must equal the native shader's divisor (8192). */
    static final float DIST_SCALE = 8192f;
    // A closed contour ends with a copy of its first point; that point only adds a zero-area fan triangle.
    private static int fillPoints(float[] c) {
        int n = c.length / 2;
        return n > 3 && c[0] == c[2 * n - 2] && c[1] == c[2 * n - 1] ? n - 1 : n;
    }
    private int put(int at, float x, float y, float dx, float dy, float along) {
        vertices[at++] = x; vertices[at++] = y; vertices[at++] = dx;
        vertices[at++] = dy; vertices[at++] = along; return at;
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
