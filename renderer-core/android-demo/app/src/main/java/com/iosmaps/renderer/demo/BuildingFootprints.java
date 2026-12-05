package com.iosmaps.renderer.demo;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Purpose: reuse decoded building roofs and exterior wall edges as flat map footprints.
 * Invocation: NativeMapGeometry construction on a tile worker, including decoded-cache restore.
 * Contract: the original 12-byte building mesh remains unchanged for 3D. Roof triangles
 * become a triangle-list fill; each projected wall edge appears once in a round-capped stroke.
 * Output bytes are IDENTICAL to the former TilePath moveTo/lineTo/prepare route (host check
 * renderer-core/BuildingFootprintsHostTest.java), but are written straight into the packed GPU
 * arrays: the old route made one float[] per roof triangle and per edge, a 5-float legacy
 * vertex array and a HashSet<Long> of boxed edge keys for every tile, which drove the phone's
 * 256 MB heap into OutOfMemoryError (imelog 2026-12-03 22:29, TilePath.seal in fromMesh).
 * Paths are packed before publication, shared by metadata-only copies, and included in
 * the existing heap/GPU LRU budgets. No work occurs on the UI or GL threads.
 * Visual: regular Map mode gains pale building fills and thin iOS-coloured outlines.
 * Diagnostics: build time/bytes feed roadLabelDiag (footprintTiles/footprintMsMax/footprintKB).
 */
final class BuildingFootprints {
    final TilePath fill = new TilePath();
    final TilePath outline = new TilePath();
    static volatile int diagTiles; static volatile long diagNanosMax, diagBytes;

    private BuildingFootprints() {}
    /** Empty pair for FootprintDiskCache to read saved packed arrays into. */
    static BuildingFootprints empty() { return new BuildingFootprints(); }

    static BuildingFootprints fromMesh(byte[] mesh) {
        if (mesh.length % 36 != 0) throw new IllegalArgumentException("Building mesh is not triangles");
        long started = System.nanoTime();
        BuildingFootprints result = new BuildingFootprints();
        ByteBuffer in = ByteBuffer.wrap(mesh).order(ByteOrder.LITTLE_ENDIAN);
        int triangles = mesh.length / 36, roofs = 0;
        EdgeSet edges = new EdgeSet(triangles);
        for (int at = 0; at < mesh.length; at += 36) {
            int a = point(in, at), b = point(in, at + 12), c = point(in, at + 24);
            if ((mesh[at + 6] & 255) == 0) {
                if (a != b && b != c && c != a) roofs++;
            } else {
                // A vertical wall triangle projects to two XY positions; ignore its vertical edge.
                int other = b != a ? b : c;
                if (other == a) continue;
                int low = Integer.compareUnsigned(a, other) < 0 ? a : other;
                int high = low == a ? other : a;
                edges.add(((long) low << 32) | (high & 0xffffffffL));
            }
        }
        ByteOrder order = ByteOrder.nativeOrder();
        // Fill: plain triangle list, 12-byte vertices (x, y float32 + zero offset/disk bytes).
        ByteBuffer fill = ByteBuffer.allocate(Math.multiplyExact(roofs, 36)).order(order);
        for (int at = 0; at < mesh.length; at += 36) {
            if ((mesh[at + 6] & 255) != 0) continue;
            int a = point(in, at), b = point(in, at + 12), c = point(in, at + 24);
            if (a == b || b == c || c == a) continue;
            putFlat(fill, a); putFlat(fill, b); putFlat(fill, c);
        }
        result.fill.adoptPacked(false, true, false, roofs * 3, fill.array(), null);
        // Outline: per edge one segment quad (4 corners + 6 indices). The round cap disks the generic stroke adds at
        // both ends were dropped 2026-12-03: phone log showed 145-290 ms per tile and tiles waiting on it; caps were
        // 2/3 of the vertices and are sub-pixel at this ~1 px outline width. Same bytes as the stroke's segment group.
        int count = edges.size(), vertexCount = Math.multiplyExact(count, 4);
        boolean wide = vertexCount > 65536;
        ByteBuffer v = ByteBuffer.allocate(Math.multiplyExact(vertexCount, 12)).order(order);
        ByteBuffer ix = ByteBuffer.allocate(Math.multiplyExact(count * 6, wide ? 4 : 2)).order(order);
        for (int i = 0; i < count; i++) {
            long key = edges.at(i);
            float x = x((int) (key >>> 32)), y = y((int) (key >>> 32)), bx = x((int) key), by = y((int) key);
            double length = Math.hypot(bx - x, by - y);
            float nx = length == 0 ? 0 : (float) ((y - by) / length);
            float ny = length == 0 ? 0 : (float) ((bx - x) / length);
            put(v, x, y, nx, ny, 0); put(v, x, y, -nx, -ny, 0); put(v, bx, by, nx, ny, 0); put(v, bx, by, -nx, -ny, 0);
            int base = i * 4;
            int[] tri = {base, base + 1, base + 2, base + 2, base + 1, base + 3};
            for (int t : tri) { if (wide) ix.putInt(t); else ix.putShort((short) t); }
        }
        result.outline.adoptPacked(true, false, wide, vertexCount, v.array(), ix.array());
        long nanos = System.nanoTime() - started;
        diagTiles++; diagBytes += result.byteSize(); if (nanos > diagNanosMax) diagNanosMax = nanos;
        return result;
    }

    /** Purpose: how much room each building number has inside its building (user 2026-12-05: numbers must not
     * appear until they fit). For each label: 0 if its point is on no roof, else the distance (tile units) from
     * the point to the nearest building wall edge, capped at one grid cell (1/64 tile).
     * Invocation: NativeMapGeometry.withExtraPlaces on the place worker, before the tile is published.
     * Contract: same mesh reading as fromMesh (roof = flag byte 0, wall = triangle with two XY positions); labels
     * use the same XY-up tile units. Roofs and wall edges are bucketed in a 64x64 grid, so a tile with thousands
     * of numbers costs one pass over the mesh plus a 3x3-cell look per label. Empty mesh: every room is 0. */
    static void assignNumberRoom(byte[] mesh, NativeMapGeometry.PlaceLabel[] labels) {
        final int n = 64; final float cell = 1f / n;
        if (mesh == null || mesh.length < 36 || mesh.length % 36 != 0) { for (NativeMapGeometry.PlaceLabel p : labels) p.room = 0f; return; }
        ByteBuffer in = ByteBuffer.wrap(mesh).order(ByteOrder.LITTLE_ENDIAN);
        java.util.ArrayList<java.util.ArrayList<float[]>> roofs = new java.util.ArrayList<>(n * n), walls = new java.util.ArrayList<>(n * n);
        for (int i = 0; i < n * n; i++) { roofs.add(null); walls.add(null); }
        for (int at = 0; at < mesh.length; at += 36) {
            int a = point(in, at), b = point(in, at + 12), c = point(in, at + 24);
            float[] shape;
            java.util.ArrayList<java.util.ArrayList<float[]>> grid;
            if ((mesh[at + 6] & 255) == 0) {
                if (a == b || b == c || c == a) continue;
                shape = new float[] {x(a), y(a), x(b), y(b), x(c), y(c)}; grid = roofs;
            } else {
                int other = b != a ? b : c;
                if (other == a) continue;
                shape = new float[] {x(a), y(a), x(other), y(other)}; grid = walls;
            }
            float minX = shape[0], maxX = shape[0], minY = shape[1], maxY = shape[1];
            for (int k = 2; k < shape.length; k += 2) {
                minX = Math.min(minX, shape[k]); maxX = Math.max(maxX, shape[k]);
                minY = Math.min(minY, shape[k + 1]); maxY = Math.max(maxY, shape[k + 1]);
            }
            int x0 = cellOf(minX, n), x1 = cellOf(maxX, n), y0 = cellOf(minY, n), y1 = cellOf(maxY, n);
            for (int gy = y0; gy <= y1; gy++) for (int gx = x0; gx <= x1; gx++) {
                java.util.ArrayList<float[]> list = grid.get(gy * n + gx);
                if (list == null) { list = new java.util.ArrayList<>(4); grid.set(gy * n + gx, list); }
                list.add(shape);
            }
        }
        for (NativeMapGeometry.PlaceLabel p : labels) {
            int cx = cellOf(p.x, n), cy = cellOf(p.y, n);
            boolean onRoof = false;
            java.util.ArrayList<float[]> here = roofs.get(cy * n + cx);
            if (here != null) for (float[] t : here) if (inside(p.x, p.y, t)) { onRoof = true; break; }
            if (!onRoof) { p.room = 0f; continue; }
            float best = cell;
            for (int gy = Math.max(0, cy - 1); gy <= Math.min(n - 1, cy + 1); gy++)
                for (int gx = Math.max(0, cx - 1); gx <= Math.min(n - 1, cx + 1); gx++) {
                    java.util.ArrayList<float[]> list = walls.get(gy * n + gx);
                    if (list != null) for (float[] e : list) best = Math.min(best, segmentDistance(p.x, p.y, e));
                }
            p.room = best;
        }
    }
    private static int cellOf(float v, int n) { return Math.max(0, Math.min(n - 1, (int) Math.floor(v * n))); }
    private static boolean inside(float px, float py, float[] t) {
        float d1 = (px - t[2]) * (t[1] - t[3]) - (t[0] - t[2]) * (py - t[3]);
        float d2 = (px - t[4]) * (t[3] - t[5]) - (t[2] - t[4]) * (py - t[5]);
        float d3 = (px - t[0]) * (t[5] - t[1]) - (t[4] - t[0]) * (py - t[1]);
        boolean neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0;
        return !(neg && pos);
    }
    private static float segmentDistance(float px, float py, float[] e) {
        float dx = e[2] - e[0], dy = e[3] - e[1], len = dx * dx + dy * dy;
        float t = len == 0 ? 0 : Math.max(0f, Math.min(1f, ((px - e[0]) * dx + (py - e[1]) * dy) / len));
        return (float) Math.hypot(px - (e[0] + t * dx), py - (e[1] + t * dy));
    }

    private static void putFlat(ByteBuffer out, int point) { put(out, x(point), y(point), 0, 0, 0); }
    // Same byte layout as TilePath.putPacked: XY float32, offsets as signed normalized bytes, disk flag, pad.
    private static void put(ByteBuffer out, float x, float y, float dx, float dy, float disk) {
        out.putFloat(x); out.putFloat(y);
        out.put((byte) Math.round(Math.max(-1f, Math.min(1f, dx)) * 127f));
        out.put((byte) Math.round(Math.max(-1f, Math.min(1f, dy)) * 127f));
        out.put((byte) (disk > 0.5f ? 1 : 0));
        out.put((byte) 0);
    }
    private static int point(ByteBuffer in, int at) {
        return ((in.getShort(at) & 65535) << 16) | (in.getShort(at + 2) & 65535);
    }
    private static float x(int point) { return (short) (point >>> 16) / 16384f; }
    private static float y(int point) { return (short) point / 16384f; }
    long byteSize() { return fill.byteSize() + outline.byteSize(); }

    /** Insertion-ordered set of primitive long edge keys (open addressing; no boxing). */
    static final class EdgeSet {
        private long[] order; private long[] table; private boolean[] used; private int size, mask;
        EdgeSet(int expected) {
            int cap = Integer.highestOneBit(Math.max(16, expected * 2 + 1)) << 1;
            table = new long[cap]; used = new boolean[cap]; mask = cap - 1; order = new long[Math.max(16, expected)];
        }
        boolean add(long key) {
            int i = (int) ((key * 0x9E3779B97F4A7C15L) >>> 40) & mask;
            while (used[i]) { if (table[i] == key) return false; i = (i + 1) & mask; }
            used[i] = true; table[i] = key;
            if (size == order.length) order = java.util.Arrays.copyOf(order, size * 2);
            order[size++] = key;
            if (size * 2 > table.length) rehash();
            return true;
        }
        private void rehash() {
            int cap = table.length * 2; table = new long[cap]; used = new boolean[cap]; mask = cap - 1;
            for (int k = 0; k < size; k++) {
                long key = order[k]; int i = (int) ((key * 0x9E3779B97F4A7C15L) >>> 40) & mask;
                while (used[i]) i = (i + 1) & mask;
                used[i] = true; table[i] = key;
            }
        }
        int size() { return size; }
        long at(int index) { return order[index]; }
    }
}
