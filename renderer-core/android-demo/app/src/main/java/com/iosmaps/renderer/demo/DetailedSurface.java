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
    final float laneWidthM;   // lane dashes (2026-12-08): stripe width in metres from the lane material; 0 = STYL width (old)
    long materialId; // paint visibility uses the original binding, including after GPU release/cache restore

    private DetailedSurface(Map<Integer, Integer> attrs, boolean lane, float[] stripe,
                            byte[] vertices, IosRoadStyles styles) {
        this(attrs, lane, stripe, vertices, styles, 0);
    }
    private DetailedSurface(Map<Integer, Integer> attrs, boolean lane, float[] stripe,
                            byte[] vertices, IosRoadStyles styles, float laneWidthM) {
        this.laneWidthM = laneWidthM;
        this.attrs = new TreeMap<>(attrs);
        for (int[] client : IosRoadStyles.CLIENT) this.attrs.put(client[0], client[1]);
        this.style = styles.match(this.attrs);
        this.variant = style < 0 ? null : styles.variant(style, this.attrs);
        this.lane = lane; this.stripe = stripe; this.vertices = vertices;
    }

    // Purpose (Claude 2026-12-07, OOM step 2): same record without its vertex bytes, once they are on the GPU.
    // Style/variant/stripe metadata stays: drawDetailedPass reads it every frame. Vertices are only an upload source.
    private DetailedSurface(DetailedSurface s) {
        attrs = s.attrs; style = s.style; variant = s.variant; lane = s.lane; stripe = s.stripe; vertices = new byte[0];
        laneWidthM = s.laneWidthM;
        materialId = s.materialId;
    }
    // Ported from 21c2485 (Claude 2026-12-07): same record with vertices + stripe moved into a coarser tile.
    private DetailedSurface(DetailedSurface from, float[] stripe, byte[] vertices) {
        attrs = from.attrs; style = from.style; variant = from.variant; lane = from.lane; laneWidthM = from.laneWidthM;
        this.stripe = stripe; this.vertices = vertices;
        materialId = from.materialId;
    }
    /** This record placed inside a coarser tile: every 24-byte vertex's x, y, z (tile units, y up) ->
     *  x*scale+offX, y*scale+offY, z*scale; expansion/disk floats unchanged. A mapped stripe u = a*x+b*y+c keeps its
     *  world spacing. */
    DetailedSurface placed(float scale, float offX, float offY) {
        ByteBuffer src = ByteBuffer.wrap(vertices).order(ByteOrder.nativeOrder());
        ByteBuffer out = ByteBuffer.allocate(vertices.length).order(ByteOrder.nativeOrder());
        for (int at = 0; at + 24 <= vertices.length; at += 24) {
            out.putFloat(src.getFloat(at) * scale + offX).putFloat(src.getFloat(at + 4) * scale + offY)
                    .putFloat(src.getFloat(at + 8) * scale).putFloat(src.getFloat(at + 12))
                    .putFloat(src.getFloat(at + 16)).putFloat(src.getFloat(at + 20));
        }
        float[] s = stripe.clone();
        if (s[3] != 0) { s[2] -= (s[0] * offX + s[1] * offY) / scale; s[0] /= scale; s[1] /= scale; }
        return new DetailedSurface(this, s, out.array());
    }
    static DetailedSurface[] withoutVertices(DetailedSurface[] src) {
        DetailedSurface[] out = new DetailedSurface[src.length];
        for (int i = 0; i < src.length; i++) out[i] = new DetailedSurface(src[i]);
        return out;
    }

    static boolean selected(Map<Integer, Integer> attrs) {
        return Integer.valueOf(19).equals(attrs.get(5));
    }

    // Purpose: consume the append-only wire trailer, preserving each source record.
    // Contract: counts bounded before allocation, finite floats, unknown materials
    // consumed but not drawn; complete material matching uses the existing client attrs.
    // Lane dashes (2026-12-08): version >= 13 records carry their DvMt material id after the attrs; with laneCtx the
    // lane strips are cut into the material's dash/stripe pieces (LaneDash, same rule as the Map lanes) before
    // tessellation. incomplete[0] is set when a lane material's pattern was not available (lanes then stay solid).
    static DetailedSurface[] readWire(DataInputStream in, IosRoadStyles styles, int version, LaneDash.Context laneCtx,
                                      boolean[] incomplete) throws IOException {
        return readWire(in, styles, version, laneCtx, incomplete, null, true);
    }
    // Purpose: share the identical ground-height grid with projected decals, even in Map mode.
    // Invocation: NXYP/14 reader. Contract: build=false reads/validates records but retains
    // only the small grid, no tessellation. Verification: flat/3D z17 height comparison.
    static DetailedSurface[] readWire(DataInputStream in, IosRoadStyles styles, int version, LaneDash.Context laneCtx,
                                      boolean[] incomplete, float[][] groundOut, boolean build) throws IOException {
        ArrayList<DetailedSurface> out = new ArrayList<>();
        int records = count(in, 1 << 16);
        ArrayList<Map<Integer, Integer>> recAttrs = new ArrayList<>();
        ArrayList<float[]> recStripe = new ArrayList<>(), recXyz = new ArrayList<>();
        ArrayList<ArrayList<float[]>> recLanes = new ArrayList<>();
        ArrayList<Long> recMaterial = new ArrayList<>();
        for (int r = 0; r < records; r++) {
            Map<Integer, Integer> attrs = attrs(in);
            recMaterial.add(version >= 13 ? ((in.readInt() & 0xffffffffL) << 32) | (in.readInt() & 0xffffffffL) : 0L);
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
            ArrayList<float[]> lanes = new ArrayList<>();
            int strips = count(in, 1 << 20);
            for (int s = 0; s < strips; s++) {
                int size = count(in, 1 << 22);
                if (size % 3 != 0) throw new IOException("Detailed lane XYZ count");
                float[] line = floats(in, size);
                if (size >= 6) lanes.add(line);
            }
            recAttrs.add(attrs); recStripe.add(stripe); recXyz.add(xyz); recLanes.add(lanes);
        }
        float[] ground = groundGrid(recAttrs, recXyz);
        if (groundOut != null) groundOut[0] = ground;
        if (!build) return EMPTY;
        java.util.Map<Long, double[]> laneDistance = new java.util.HashMap<>();
        for (int r = 0; r < recAttrs.size(); r++) {
            float[] xyz = recXyz.get(r);
            onGround(xyz, ground);
            if (xyz.length > 0) {
                ByteBuffer b = ByteBuffer.allocate(Math.multiplyExact(xyz.length, 8)).order(ByteOrder.nativeOrder());
                for (int i = 0; i < xyz.length; i += 3) put(b, xyz, i, 0, 0, 0);
                DetailedSurface surface = new DetailedSurface(recAttrs.get(r), false, recStripe.get(r), b.array(), styles);
                surface.materialId = recMaterial.get(r); out.add(surface);
            }
            long material = recMaterial.get(r);
            LaneDash.Pattern pattern = null;
            if (!recLanes.get(r).isEmpty() && laneCtx != null && material != 0) {
                pattern = TreeAssets.INSTANCE.lanePattern(material, laneCtx.zoom);
                if (pattern == null) incomplete[0] = true;
            }
            java.util.List<java.util.List<float[]>> pieces = new ArrayList<>();
            if (pattern != null) for (int st = 0; st < pattern.stripes(); st++) pieces.add(new ArrayList<>());
            double[] acc = pattern == null ? null : laneDistance.computeIfAbsent(material, k -> new double[1]);
            for (float[] line : recLanes.get(r)) {
                onGround(line, ground);
                if (pattern == null) {
                    out.add(new DetailedSurface(recAttrs.get(r), true, new float[4], laneVertices(line), styles));
                    continue;
                }
                for (java.util.List<float[]> list : pieces) list.clear();
                LaneDash.split(line, 3, laneCtx.metresPerUnit, pattern, acc, pieces);
                for (int st = 0; st < pieces.size(); st++) for (float[] piece : pieces.get(st)) {
                    if (piece.length < 6) continue;
                    DetailedSurface surface = new DetailedSurface(recAttrs.get(r), true, new float[4], laneVertices(piece), styles,
                            pattern.width[st] * pattern.widthM);
                    surface.materialId = material; out.add(surface);
                }
            }
        }
        return out.toArray(EMPTY);
    }

    // Purpose (Claude 2026-12-05, user: "objects float so I can look under them"): stand the detailed ground on
    // the flat map. Source Z is height above sea level, but the rest of the map is drawn flat at 0, so every
    // record is re-based on a per-tile ground map: the lowest non-bridge (attr 100 != 12) vertex in each of
    // GROUND_CELLS^2 cells, empty cells filled from their neighbours (a river under a bridge takes its banks'
    // height). Ground then lands at ~0 and bridge decks / ramps keep their height above the street.
    // null = no ground samples in the tile (heights kept, sea-level datum ~ water level).
    static final int GROUND_CELLS = 64;
    static float[] groundGrid(java.util.List<Map<Integer, Integer>> attrs, java.util.List<float[]> xyz) {
        int n = GROUND_CELLS;
        float[] g = new float[n * n];
        java.util.Arrays.fill(g, Float.NaN);
        boolean any = false;
        for (int r = 0; r < attrs.size(); r++) {
            if (Integer.valueOf(12).equals(attrs.get(r).get(100))) continue;   // PINEBridge deck is not ground
            float[] p = xyz.get(r);
            for (int i = 0; i + 2 < p.length; i += 3) {
                int c = cell(p[i + 1], n) * n + cell(p[i], n);
                if (Float.isNaN(g[c]) || p[i + 2] < g[c]) g[c] = p[i + 2];
                any = true;
            }
        }
        if (!any) return null;
        for (boolean missing = true; missing; ) {   // fill holes from filled 4-neighbours, ring by ring
            missing = false;
            float[] next = g.clone();
            for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) {
                if (!Float.isNaN(g[y * n + x])) continue;
                float sum = 0; int k = 0;
                if (x > 0 && !Float.isNaN(g[y * n + x - 1])) { sum += g[y * n + x - 1]; k++; }
                if (x < n - 1 && !Float.isNaN(g[y * n + x + 1])) { sum += g[y * n + x + 1]; k++; }
                if (y > 0 && !Float.isNaN(g[(y - 1) * n + x])) { sum += g[(y - 1) * n + x]; k++; }
                if (y < n - 1 && !Float.isNaN(g[(y + 1) * n + x])) { sum += g[(y + 1) * n + x]; k++; }
                if (k > 0) next[y * n + x] = sum / k; else missing = true;
            }
            g = next;
        }
        return g;
    }
    private static int cell(float v, int n) { return Math.max(0, Math.min(n - 1, (int) Math.floor(v * n))); }
    /** Z of each XYZ triple becomes height above the bilinear ground map (never below 0). */
    static void onGround(float[] xyz, float[] g) {
        if (g == null) return;
        int n = GROUND_CELLS;
        for (int i = 0; i + 2 < xyz.length; i += 3) {
            float fx = Math.max(0, Math.min(n - 1, xyz[i] * n - 0.5f)), fy = Math.max(0, Math.min(n - 1, xyz[i + 1] * n - 0.5f));
            int x0 = Math.min(n - 2, (int) fx), y0 = Math.min(n - 2, (int) fy);
            float tx = fx - x0, ty = fy - y0;
            float a = g[y0 * n + x0] + (g[y0 * n + x0 + 1] - g[y0 * n + x0]) * tx;
            float b = g[(y0 + 1) * n + x0] + (g[(y0 + 1) * n + x0 + 1] - g[(y0 + 1) * n + x0]) * tx;
            xyz[i + 2] = Math.max(0, xyz[i + 2] - (a + (b - a) * ty));
        }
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

    // Purpose: persist all prepared 3D materials with the decoded tile, under CACHE_FORMAT 17.
    // Invocation: NativeMapGeometry cache read/write. Contract: same immutable packed
    // vertices/material/mapping, no duplicate reconstruction or rounded building format.
    static void writeCache(DataOutputStream out, DetailedSurface[] records) throws IOException {
        out.writeInt(records.length);
        for (DetailedSurface d : records) {
            out.writeInt(d.attrs.size());
            for (Map.Entry<Integer, Integer> e : d.attrs.entrySet()) { out.writeInt(e.getKey()); out.writeInt(e.getValue()); }
            out.writeBoolean(d.lane);
            for (float f : d.stripe) out.writeFloat(f);
            out.writeFloat(d.laneWidthM);
            out.writeLong(d.materialId);
            out.writeInt(d.vertices.length); out.write(d.vertices);
        }
    }
    static DetailedSurface[] readCache(DataInputStream in, IosRoadStyles styles) throws IOException {
        DetailedSurface[] out = new DetailedSurface[count(in, 1 << 20)];
        for (int i = 0; i < out.length; i++) {
            Map<Integer, Integer> attrs = attrs(in);
            boolean lane = in.readBoolean(); float[] stripe = floats(in, 4); float laneWidthM = in.readFloat();
            long materialId = in.readLong();
            int n = count(in, 64 << 20);
            if (n % 72 != 0) throw new IOException("Cached detailed triangle stride");
            byte[] b = new byte[n]; in.readFully(b);
            out[i] = new DetailedSurface(attrs, lane, stripe, b, styles, laneWidthM);
            out[i].materialId = materialId;
        }
        return out;
    }
    // Purpose (Claude 2026-12-07, Map-mode tile load): pass over the fresh-wire 3D surface section without building it.
    // Why: phone log db60d05 (DBG/decode section 8) - readWire was the largest part of every tile's Java parse
    // (86-698 ms) and Map mode discards its result (TileStore publishes without3d()). Reference: QGIS 789eccb skips
    // layers the renderer does not draw; mlt-core leaves undecoded columns raw until used. 3D re-reads the tile in full.
    // Contract: consumes exactly the bytes readWire consumes, with the same count checks, so the stream stays aligned.
    static void skipWire(DataInputStream in, int version) throws IOException {
        int records = count(in, 1 << 16);
        for (int r = 0; r < records; r++) {
            attrs(in);
            if (version >= 13) NativeMapGeometry.skipFully(in, 8);   // material id
            in.readInt(); NativeMapGeometry.skipFully(in, 16);
            int n = count(in, 1 << 22);
            if (n % 9 != 0) throw new IOException("Detailed triangle XYZ count");
            NativeMapGeometry.skipFully(in, 4L * n);
            int strips = count(in, 1 << 20);
            for (int s = 0; s < strips; s++) {
                int size = count(in, 1 << 22);
                if (size % 3 != 0) throw new IOException("Detailed lane XYZ count");
                NativeMapGeometry.skipFully(in, 4L * size);
            }
        }
    }
    // Purpose (Claude 2026-12-07, OOM fix): pass over the cached 3D surface section without keeping its vertex bytes.
    // Why: phone crashes 2026-12-06/07 (Java heap 512 MB full) — flat Map mode loaded every tile's 3D surfaces and
    // never drew them. Invocation: NativeMapGeometry.readCache when the map is not in 3D mode.
    // Contract: reads exactly the bytes readCache reads, with the same checks, so the stream stays aligned.
    static void skipCache(DataInputStream in) throws IOException {
        int records = count(in, 1 << 20);
        for (int i = 0; i < records; i++) {
            attrs(in); in.readBoolean(); floats(in, 4); in.readFloat(); in.readLong();
            int n = count(in, 64 << 20);
            if (n % 72 != 0) throw new IOException("Cached detailed triangle stride");
            NativeMapGeometry.skipFully(in, n);
        }
    }
}
