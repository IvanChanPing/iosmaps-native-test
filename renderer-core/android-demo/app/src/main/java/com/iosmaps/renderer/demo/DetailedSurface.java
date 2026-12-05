package com.iosmaps.renderer.demo;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Map;
import java.util.TreeMap;

/** Purpose: retain the supplied bridge, roadbed, sidewalk, crosswalk and lane XYZ.
 * Invocation: NXYP/10 trailer on the tile worker; NativeGpuRenderer's 3D pass.
 * Contract: MAP keeps its original paths. GPU input is six native float32 values
 * per vertex: XYZ, width-expansion XY, analytic-disk flag. Native upload adds one
 * face normal per triangle. No height rounding, datum subtraction or slab extrusion.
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

    private DetailedSurface(Map<Integer, Integer> attrs, boolean lane, float[] stripe,
                            byte[] vertices, IosRoadStyles styles) {
        this.attrs = new TreeMap<>(attrs);
        for (int[] client : IosRoadStyles.CLIENT) this.attrs.put(client[0], client[1]);
        this.style = styles.match(this.attrs);
        this.variant = style < 0 ? null : styles.variant(style, this.attrs);
        this.lane = lane; this.stripe = stripe; this.vertices = vertices;
    }

    static boolean selected(Map<Integer, Integer> attrs) {
        if (!Integer.valueOf(19).equals(attrs.get(5))) return false;
        Integer m = attrs.get(100);
        return m != null && (m == 0 || m == 2 || m == 7 || m == 11 || m == 12);
    }

    // Purpose: consume the append-only wire trailer, preserving each source record.
    // Contract: counts bounded before allocation, finite floats, unknown materials
    // consumed but not drawn; complete material matching uses the existing client attrs.
    static DetailedSurface[] readWire(DataInputStream in, IosRoadStyles styles) throws IOException {
        ArrayList<DetailedSurface> out = new ArrayList<>();
        int records = count(in, 1 << 16);
        for (int r = 0; r < records; r++) {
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
            if (selected(attrs) && n > 0) {
                ByteBuffer b = ByteBuffer.allocate(Math.multiplyExact(n, 8)).order(ByteOrder.nativeOrder());
                for (int i = 0; i < n; i += 3) put(b, xyz, i, 0, 0, 0);
                out.add(new DetailedSurface(attrs, false, stripe, b.array(), styles));
            }
            int strips = count(in, 1 << 20);
            for (int s = 0; s < strips; s++) {
                int size = count(in, 1 << 22);
                if (size % 3 != 0) throw new IOException("Detailed lane XYZ count");
                float[] line = floats(in, size);
                if (selected(attrs) && size >= 6)
                    out.add(new DetailedSurface(attrs, true, new float[4], laneVertices(line), styles));
            }
        }
        return out.toArray(EMPTY);
    }

    // Purpose: reuse TilePath's canonical round-strip tessellator, not a new join rule.
    // Contract: an open strip packs four disk vertices then four segment vertices per
    // point (last point: disk only). Segment corners 2/3 belong to the next source
    // point. Expand its exact indices and preserve each anchor's Z, even for equal XY.
    // Width remains a live uniform. This is the port's lane tessellator, not a claim
    // that the unrecovered iOS CPU join/cap implementation has been reconstructed.
    private static byte[] laneVertices(float[] xyz) {
        TilePath p = new TilePath();
        p.moveTo(xyz[0], xyz[1]);
        for (int i = 3; i < xyz.length; i += 3) p.lineTo(xyz[i], xyz[i + 1]);
        p.prepare(true);
        ByteBuffer v = ByteBuffer.wrap(p.vertexBytes()).order(ByteOrder.nativeOrder());
        ByteBuffer indices = ByteBuffer.wrap(p.indexBytes()).order(ByteOrder.nativeOrder());
        int count = p.indexBytes().length / (p.wideIndices() ? 4 : 2);
        ByteBuffer out = ByteBuffer.allocate(Math.multiplyExact(count, 24)).order(ByteOrder.nativeOrder());
        while (indices.hasRemaining()) {
            int index = p.wideIndices() ? indices.getInt() : indices.getShort() & 65535;
            int point = index / 8 + (index % 8 >= 6 ? 1 : 0);
            int at = index * 12;
            out.putFloat(v.getFloat(at)).putFloat(v.getFloat(at + 4)).putFloat(xyz[point * 3 + 2]);
            out.putFloat(v.get(at + 8) / 127f).putFloat(v.get(at + 9) / 127f).putFloat(v.get(at + 10));
        }
        return out.array();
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

    // Purpose: persist prepared 3D geometry with the decoded tile, under CACHE_FORMAT 16.
    // Invocation: NativeMapGeometry cache read/write. Contract: same immutable packed
    // vertices/material/mapping, no duplicate reconstruction or rounded building format.
    static void writeCache(DataOutputStream out, DetailedSurface[] records) throws IOException {
        out.writeInt(records.length);
        for (DetailedSurface d : records) {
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
            Map<Integer, Integer> attrs = attrs(in);
            boolean lane = in.readBoolean(); float[] stripe = floats(in, 4);
            int n = count(in, 64 << 20);
            if (n % 72 != 0) throw new IOException("Cached detailed triangle stride");
            byte[] b = new byte[n]; in.readFully(b);
            out[i] = new DetailedSurface(attrs, lane, stripe, b, styles);
        }
        return out;
    }
}
