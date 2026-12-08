package com.iosmaps.renderer.demo;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Map;
import java.util.TreeMap;

/** Purpose: material-bound road glyphs, independent of transparent STYL fallback rows.
 * Invocation: NXYP/14 tile worker, then retained detailed-surface GPU upload.
 * Contract: source XYZUV is projected natively onto referenced road triangles; worker
 * rebases Z with the same ground grid as lanes. Material fetch/PNG decoding never runs
 * on GL. Pose and both references remain available for host comparisons/cache reopen.
 * Visual: actual Apple arrow/text/bike PNG alpha, coloured by its DvMt diffuse factor.
 * Verification: z17 wire/count/placement/cache/PNG host test; Android UI separately. */
final class GroundPaint {
    static final GroundPaint[] EMPTY = new GroundPaint[0];
    final long material;
    final Map<Integer, Integer> attrs;
    final float[] pose;
    final int mesh, triangle;
    final byte[] vertices; // six native floats: XYZ, UV, -1 (surface shader paint flag)
    GroundPaint(long material, Map<Integer, Integer> attrs, float[] pose, int mesh, int triangle, byte[] vertices) {
        this.material = material; this.attrs = attrs; this.pose = pose;
        this.mesh = mesh; this.triangle = triangle; this.vertices = vertices;
    }
    static GroundPaint[] readWire(DataInputStream in, float scale, float offX, float offY,
                                   float[] ground, boolean flat) throws IOException {
        GroundPaint[] out = new GroundPaint[count(in, 65535)];
        for (int i = 0; i < out.length; i++) {
            long id = in.readLong(); Map<Integer, Integer> attrs = new TreeMap<>();
            for (int n = count(in, 32); n > 0; n--) attrs.put(in.readInt(), in.readInt());
            float[] pose = floats(in, 9); int mesh = count(in, 65535), triangle = count(in, 65535);
            int n = count(in, 1 << 22);
            if (n % 15 != 0) throw new IOException("Paint XYZUV triangles");
            float[] data = floats(in, n), xyz = new float[n / 5 * 3];
            for (int k = 0; k < n / 5; k++) System.arraycopy(data, k * 5, xyz, k * 3, 3);
            DetailedSurface.onGround(xyz, ground);
            ByteBuffer b = ByteBuffer.allocate(n / 5 * 24).order(ByteOrder.nativeOrder());
            for (int k = 0; k < n / 5; k++) {
                b.putFloat(xyz[k * 3] * scale + offX).putFloat(xyz[k * 3 + 1] * scale + offY)
                        .putFloat(flat ? 0 : xyz[k * 3 + 2] * scale);
                b.putFloat(data[k * 5 + 3]).putFloat(data[k * 5 + 4]).putFloat(-1);
            }
            pose[0] = pose[0] * scale + offX; pose[1] = pose[1] * scale + offY;
            pose[2] *= scale; pose[7] *= scale; pose[8] *= scale;
            out[i] = new GroundPaint(id, attrs, pose, mesh, triangle, b.array());
        }
        return out;
    }
    static void writeCache(DataOutputStream out, GroundPaint[] records) throws IOException {
        out.writeInt(records.length);
        for (GroundPaint p : records) {
            out.writeLong(p.material); out.writeInt(p.attrs.size());
            for (Map.Entry<Integer, Integer> a : p.attrs.entrySet()) { out.writeInt(a.getKey()); out.writeInt(a.getValue()); }
            for (float f : p.pose) out.writeFloat(f);
            out.writeInt(p.mesh); out.writeInt(p.triangle); out.writeInt(p.vertices.length); out.write(p.vertices);
        }
    }
    static GroundPaint[] readCache(DataInputStream in) throws IOException {
        GroundPaint[] out = new GroundPaint[count(in, 65535)];
        for (int i = 0; i < out.length; i++) {
            long id = in.readLong(); Map<Integer, Integer> attrs = new TreeMap<>();
            for (int n = count(in, 32); n > 0; n--) attrs.put(in.readInt(), in.readInt());
            float[] pose = floats(in, 9); int mesh = count(in, 65535), tri = count(in, 65535);
            int n = count(in, 32 << 20);
            if (n % 72 != 0) throw new IOException("Cached paint triangle bytes");
            byte[] b = new byte[n]; in.readFully(b);
            out[i] = new GroundPaint(id, attrs, pose, mesh, tri, b);
        }
        return out;
    }
    private static int count(DataInputStream in, int max) throws IOException {
        int n = in.readInt(); if (n < 0 || n > max) throw new IOException("Paint count"); return n;
    }
    private static float[] floats(DataInputStream in, int n) throws IOException {
        float[] f = new float[n];
        for (int i = 0; i < n; i++) { f[i] = in.readFloat(); if (!Float.isFinite(f[i])) throw new IOException("Paint nonfinite"); }
        return f;
    }
}
