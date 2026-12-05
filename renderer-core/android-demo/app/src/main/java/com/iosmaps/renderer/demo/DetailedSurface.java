package com.iosmaps.renderer.demo;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Map;
import java.util.TreeMap;

/** Purpose: retain every supplied detailed-ground material and lane XYZ.
 * Invocation: NXYP/12 trailer on the tile worker; NativeGpuRenderer's 3D pass.
 * Contract: MAP keeps its original paths. GPU input is six native float32 values
 * per vertex: XYZ, width-expansion XY, analytic-disk flag. Native upload adds one
 * face normal per triangle and carries separate native UVs. No height rounding,
 * datum subtraction or slab extrusion. Lanes retain grouped source XYZ for native RibbonMesh.
 * Visual: source-shaped pale decks, bevels, undersides and elevated mapped paint.
 * Verification: real style-58 host decoder/wire/cache/GLES tests; device UI separate.
 */
final class DetailedSurface {
    static final DetailedSurface[] EMPTY = new DetailedSurface[0];
    final Map<Integer, Integer> attrs;
    final int style;
    final IosRoadStyles.Variant variant;
    final boolean lane;
    final float[] stripe;
    final byte[] vertices;
    final long materialId;
    final float[] uv;
    final int vertexCount;

    private DetailedSurface(Map<Integer, Integer> attrs, boolean lane, float[] stripe,
                            byte[] vertices, IosRoadStyles styles, long materialId, float[] uv) throws IOException {
        this.attrs = new TreeMap<>(attrs);
        for (int[] client : IosRoadStyles.CLIENT) this.attrs.put(client[0], client[1]);
        this.style = styles.match(this.attrs);
        this.variant = style < 0 ? null : styles.variant(style, this.attrs);
        this.lane = lane; this.stripe = stripe; this.vertices = vertices;
        this.materialId = materialId; this.uv = uv;
        this.vertexCount = lane ? ribbonVertexCount(vertices) : vertices.length / 24;
    }

    static boolean selected(Map<Integer, Integer> attrs) {
        return Integer.valueOf(19).equals(attrs.get(5));
    }

    // Purpose: consume the append-only wire trailer, preserving each source record.
    // Contract: counts bounded before allocation, finite floats; native material IDs
    // are independent of STYL matching. Full source feature attributes are retained.
    static DetailedSurface[] readWire(DataInputStream in, IosRoadStyles styles) throws IOException {
        return readWire(in, styles, false);
    }
    // Purpose: retain the native material binding and exact directional/explicit UVs.
    // Invocation: NXYP/12 worker read. Contract: absent mapping stays absent, source
    // UV repeat scale is unchanged. Verification: real crosswalk wire/cache checks.
    static DetailedSurface[] readWire(DataInputStream in, IosRoadStyles styles, boolean materials) throws IOException {
        ArrayList<DetailedSurface> out = new ArrayList<>();
        int records = count(in, 1 << 16);
        for (int r = 0; r < records; r++) {
            long materialId = materials ? in.readLong() : 0;
            float[] uv = materials ? floats(in, count(in, 1 << 22)) : new float[0];
            Map<Integer, Integer> attrs = attrs(in);
            boolean mapped = in.readInt() == 1;
            float[] mapping = floats(in, 4);
            float len = mapping[2] * mapping[2] + mapping[3] * mapping[3];
            float[] stripe = new float[4];
            if (mapped && len > 0) {
                stripe[0] = mapping[2] / len; stripe[1] = mapping[3] / len;
                stripe[2] = -(stripe[0] * mapping[0] + stripe[1] * mapping[1]); stripe[3] = 1;
            }
            int n = count(in, 1 << 22);
            if (n % 9 != 0) throw new IOException("Detailed triangle XYZ count");
            float[] xyz = floats(in, n);
            if (uv.length != 0 && uv.length != n / 3 * 2) throw new IOException("Detailed UV count");
            if (n > 0) {
                ByteBuffer b = ByteBuffer.allocate(Math.multiplyExact(n, 8)).order(ByteOrder.nativeOrder());
                for (int i = 0; i < n; i += 3) put(b, xyz, i, 0, 0, 0);
                out.add(new DetailedSurface(attrs, false, stripe, b.array(), styles, materialId, uv));
            }
            int strips = count(in, 1 << 20);
            ArrayList<float[]> lines = new ArrayList<>();
            int bytes = 0;
            for (int s = 0; s < strips; s++) {
                int size = count(in, 1 << 22);
                if (size % 3 != 0) throw new IOException("Detailed lane XYZ count");
                float[] line = floats(in, size);
                if (size >= 6) { lines.add(line); bytes = Math.addExact(bytes, Math.addExact(4, Math.multiplyExact(size, 4))); }
            }
            if (!lines.isEmpty()) {
                ByteBuffer packed = ByteBuffer.allocate(bytes).order(ByteOrder.nativeOrder());
                for (float[] line : lines) { packed.putInt(line.length / 3); for (float f : line) packed.putFloat(f); }
                out.add(new DetailedSurface(attrs, true, new float[4], packed.array(), styles, materialId, new float[0]));
            }
        }
        return out.toArray(EMPTY);
    }

    // Purpose: preserve the native group boundary through wire, cache and JNI.
    // Contract: counted strips, finite XYZ, no join/cap tessellation in Java; native
    // emits six vertices per segment. Validation also supplies exact GPU accounting.
    // Verification: actual24-strip cache/transport and native RibbonMesh host probe.
    private static int ribbonVertexCount(byte[] bytes) throws IOException {
        ByteBuffer in = ByteBuffer.wrap(bytes).order(ByteOrder.nativeOrder());
        int vertices = 0;
        while (in.hasRemaining()) {
            if (in.remaining() < 4) throw new IOException("Truncated ribbon count");
            int count = in.getInt();
            if (count < 2 || count > in.remaining() / 12) throw new IOException("Invalid ribbon points");
            for (int i = 0; i < count * 3; i++)
                if (!Float.isFinite(in.getFloat())) throw new IOException("Nonfinite ribbon point");
            vertices = Math.addExact(vertices, Math.multiplyExact(count - 1, 6));
        }
        return vertices;
    }
    private static void put(ByteBuffer b, float[] xyz, int i, float dx, float dy, float disk) {
        b.putFloat(xyz[i]).putFloat(xyz[i + 1]).putFloat(xyz[i + 2]);
        b.putFloat(dx).putFloat(dy).putFloat(disk);
    }
    private static int count(DataInputStream in, int max) throws IOException {
        int n = in.readInt();
        if (n < 0 || n > max) throw new IOException("Detailed surface count");
        return n;
    }
    private static float[] floats(DataInputStream in, int n) throws IOException {
        float[] a = new float[n];
        for (int i = 0; i < n; i++) {
            a[i] = in.readFloat();
            if (!Float.isFinite(a[i])) throw new IOException("Nonfinite detailed surface");
        }
        return a;
    }
    private static Map<Integer, Integer> attrs(DataInputStream in) throws IOException {
        Map<Integer, Integer> out = new TreeMap<>();
        int n = count(in, 40);
        for (int i = 0; i < n; i++) out.put(in.readInt(), in.readInt());
        return out;
    }

    // Purpose: persist native 3D material IDs, UVs and ribbon groups under CACHE_FORMAT 20.
    // Invocation: NativeMapGeometry cache read/write. Contract: same immutable packed
    // vertices/material/mapping, no duplicate reconstruction or rounded building format.
    static void writeCache(DataOutputStream out, DetailedSurface[] records) throws IOException {
        out.writeInt(records.length);
        for (DetailedSurface d : records) {
            out.writeLong(d.materialId); out.writeInt(d.uv.length);
            for (float f : d.uv) out.writeFloat(f);
            out.writeInt(d.attrs.size());
            for (Map.Entry<Integer, Integer> e : d.attrs.entrySet()) { out.writeInt(e.getKey()); out.writeInt(e.getValue()); }
            out.writeBoolean(d.lane);
            for (float f : d.stripe) out.writeFloat(f);
            out.writeInt(d.vertices.length); out.write(d.vertices);
        }
    }
    static DetailedSurface[] readCache(DataInputStream in, IosRoadStyles styles) throws IOException {
        DetailedSurface[] out = new DetailedSurface[count(in, 1 << 20)];
        for (int i = 0; i < out.length; i++) {
            long materialId = in.readLong(); float[] uv = floats(in, count(in, 1 << 22));
            Map<Integer, Integer> attrs = attrs(in);
            boolean lane = in.readBoolean(); float[] stripe = floats(in, 4);
            int n = count(in, 64 << 20);
            if (!lane && n % 72 != 0) throw new IOException("Cached detailed triangle stride");
            byte[] b = new byte[n]; in.readFully(b);
            if (uv.length != 0 && uv.length != n / 24 * 2) throw new IOException("Cached UV count");
            out[i] = new DetailedSurface(attrs, lane, stripe, b, styles, materialId, uv);
        }
        return out;
    }
}
