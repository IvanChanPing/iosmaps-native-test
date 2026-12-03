package com.iosmaps.renderer.demo;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;
import java.util.HashSet;
import java.util.Random;

/** Host check (Claude 2026-12-03): BuildingFootprints direct packing == the former TilePath route, byte for byte,
 *  plus LongLongMap behaviour. Run: javac -d out android-demo/.../{TilePath,BuildingFootprints,LongLongMap}.java
 *  BuildingFootprintsHostTest.java && java -cp out com.iosmaps.renderer.demo.BuildingFootprintsHostTest */
public final class BuildingFootprintsHostTest {
    public static void main(String[] args) {
        Random r = new Random(7);
        for (int trial = 0; trial < 40; trial++) {
            int tris = trial == 0 ? 0 : trial < 30 ? 1 + r.nextInt(3000) : 40000 + r.nextInt(20000); // big ones -> wide indices
            byte[] mesh = mesh(r, tris);
            BuildingFootprints now = BuildingFootprints.fromMesh(mesh);
            TilePath[] old = legacy(mesh);
            same("fill", old[0], now.fill);
            capless(old[1], now.outline);
        }
        LongLongMap m = new LongLongMap();
        java.util.HashMap<Long, Long> ref = new java.util.HashMap<>();
        for (int i = 0; i < 200000; i++) {
            long k = r.nextInt(50000) * 7919L - 1000, v = r.nextLong() & Long.MAX_VALUE;
            m.put(k, v); ref.put(k, v);
            long q = r.nextInt(60000) * 7919L - 1000;
            long got = m.get(q); Long want = ref.get(q);
            if (want == null ? got != LongLongMap.MISSING : got != want) throw new AssertionError("map " + q);
        }
        long[] sum = {0}; m.forEachValue(v -> sum[0] += v);
        long refSum = 0; for (long v : ref.values()) refSum += v;
        if (m.size() != ref.size() || sum[0] != refSum) throw new AssertionError("map size/values");
        System.out.println("PASS footprints 40 meshes: fill byte-identical, outline = legacy segment quads (caps dropped); LongLongMap 200k ops");
    }
    static byte[] mesh(Random r, int tris) {
        ByteBuffer b = ByteBuffer.allocate(tris * 36).order(ByteOrder.LITTLE_ENDIAN);
        short[] px = new short[64], py = new short[64];
        for (int i = 0; i < 64; i++) { px[i] = (short) (r.nextInt(40000) - 20000); py[i] = (short) (r.nextInt(40000) - 20000); }
        for (int t = 0; t < tris; t++) {
            int face = r.nextInt(3) == 0 ? 0 : 1 + r.nextInt(4);
            for (int v = 0; v < 3; v++) {
                int at = t * 36 + v * 12;
                int p = r.nextInt(64);
                b.putShort(at, px[p]); b.putShort(at + 2, py[p]); b.putShort(at + 4, (short) r.nextInt(500));
                b.put(at + 6, (byte) (v == 0 ? face : r.nextInt(256)));
            }
            if (face != 0 && r.nextBoolean()) { // typical wall: two vertices share XY
                b.putShort(t * 36 + 24, b.getShort(t * 36)); b.putShort(t * 36 + 26, b.getShort(t * 36 + 2));
            }
        }
        return b.array();
    }
    // Verbatim former algorithm (BuildingFootprints before 2026-12-03 22:50).
    static TilePath[] legacy(byte[] mesh) {
        TilePath fill = new TilePath(), outline = new TilePath();
        ByteBuffer in = ByteBuffer.wrap(mesh).order(ByteOrder.LITTLE_ENDIAN);
        HashSet<Long> edges = new HashSet<>();
        for (int at = 0; at < mesh.length; at += 36) {
            int a = point(in, at), b = point(in, at + 12), c = point(in, at + 24);
            int face = mesh[at + 6] & 255;
            if (face == 0) {
                if (a == b || b == c || c == a) continue;
                fill.moveTo(x(a), y(a)); fill.lineTo(x(b), y(b)); fill.lineTo(x(c), y(c)); fill.close();
            } else {
                int other = b != a ? b : c;
                if (other == a) continue;
                int low = Integer.compareUnsigned(a, other) < 0 ? a : other;
                int high = low == a ? other : a;
                long key = ((long) low << 32) | (high & 0xffffffffL);
                if (edges.add(key)) { outline.moveTo(x(low), y(low)); outline.lineTo(x(high), y(high)); }
            }
        }
        fill.prepare(false); outline.prepare(true);
        return new TilePath[] {fill, outline};
    }
    static int point(ByteBuffer in, int at) { return ((in.getShort(at) & 65535) << 16) | (in.getShort(at + 2) & 65535); }
    static float x(int p) { return (short) (p >>> 16) / 16384f; }
    static float y(int p) { return (short) p / 16384f; }
    // Outline is now the legacy stroke's middle (segment) group per edge, without the two cap-disk groups.
    static void capless(TilePath legacy, TilePath now) {
        int edges = legacy.vertexCount() / 12;
        if (now.vertexCount() != edges * 4 || now.isStroke() != true || now.wideIndices() != (edges * 4 > 65536))
            throw new AssertionError("outline counts " + legacy.vertexCount() + "/" + now.vertexCount());
        byte[] lv = legacy.vertexBytes(), nv = now.vertexBytes();
        for (int e = 0; e < edges; e++)
            if (!Arrays.equals(Arrays.copyOfRange(lv, (e * 12 + 4) * 12, (e * 12 + 8) * 12), Arrays.copyOfRange(nv, e * 48, e * 48 + 48)))
                throw new AssertionError("outline edge " + e + " differs");
        java.nio.ByteBuffer ix = java.nio.ByteBuffer.wrap(now.indexBytes()).order(java.nio.ByteOrder.nativeOrder());
        for (int e = 0; e < edges; e++) {
            int b = e * 4; int[] want = {b, b + 1, b + 2, b + 2, b + 1, b + 3};
            for (int w : want) { int got = now.wideIndices() ? ix.getInt() : (ix.getShort() & 0xffff); if (got != w) throw new AssertionError("index " + e); }
        }
    }
    static void same(String what, TilePath a, TilePath b) {
        if (a.isStroke() != b.isStroke() || a.isTriangles() != b.isTriangles() || a.wideIndices() != b.wideIndices()
                || a.vertexCount() != b.vertexCount() || !Arrays.equals(a.vertexBytes(), b.vertexBytes())
                || !Arrays.equals(a.indexBytes(), b.indexBytes()) || a.byteSize() != b.byteSize())
            throw new AssertionError(what + " differs: vc " + a.vertexCount() + "/" + b.vertexCount()
                    + " wide " + a.wideIndices() + "/" + b.wideIndices());
    }
}
