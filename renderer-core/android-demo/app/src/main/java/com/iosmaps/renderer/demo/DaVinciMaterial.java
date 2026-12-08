package com.iosmaps.renderer.demo;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** Purpose: resolve typed native DvMt diffuse factors and texture bindings.
 * Invocation: TreeAssets worker and host material probes, never the GL thread.
 * Contract: absent properties remain null; zero is a value. Most-specific matching
 * ordinary-day variant wins, followed by its one-based parent chain and sheet.
 * RGB27 uses independent alpha26 (default1); otherwise RGBA8, otherwise white.
 * Verification: actual DvMt fixtures with exact EOF; Android texture upload separate. */
final class DaVinciMaterial {
    final float[] factor;
    final byte[] texture;
    final int textureFormat;
    final float ssaoIntensity;
    final Float lineWidth; // key10 FULL metres; null remains absent until live default selection
    // Purpose: native maxVisibility key11, selected through the same zoom/parent
    // stores as width. Invocation: paint workers. Contract: absent=true, explicit
    // zero=false; no STYL override. Verification: lane/decal boundary fixtures.
    final boolean visible;

    private DaVinciMaterial(float[] factor, byte[] texture, int format, float ssao, Float lineWidth, boolean visible) {
        this.factor = factor; this.texture = texture; this.textureFormat = format;
        this.ssaoIntensity = ssao;
        this.lineWidth = lineWidth;
        this.visible = visible;
    }

    static DaVinciMaterial decode(byte[] bytes, float zoom, Map<Integer, Integer> attributes) throws IOException {
        return decode(bytes, zoom, attributes, 0);
    }
    // Purpose: ribbon client0=3 selects native line-width ranges without changing
    // existing ground/building client0=0. Same parent/sheet resolver, including zero.
    static DaVinciMaterial decode(byte[] bytes, float zoom, Map<Integer, Integer> attributes, int client) throws IOException {
        ByteBuffer in = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
        try {
            if (in.getInt() != 0x744d7644) throw new IOException("Not a DvMt material");
            int version = in.getInt(); in.getLong(); in.getShort();
            Map<Integer, Object> base = properties(in, version, zoom);
            int count = in.getShort() & 65535;
            int[] parent = new int[count];
            List<Map<Integer, Object>> records = new ArrayList<>(count);
            Map<Integer, Integer> selectors = new HashMap<>(attributes);
            selectors.put(0, client); selectors.put(1, 0); selectors.put(69, 1); selectors.put(81, 1);
            int selected = -1, specificity = -1;
            for (int i = 0; i < count; i++) {
                int link = version >= 19 ? in.getShort() & 65535 : 0;
                parent[i] = link == 0 || link == 65535 ? -1 : link - 1;
                if (parent[i] >= count) throw new IOException("Invalid DvMt parent");
                int pairs = in.getShort() & 65535;
                boolean matches = true;
                for (int k = 0; k < pairs; k++) {
                    int key = in.getShort() & 65535, value = in.getInt();
                    if (!Integer.valueOf(value).equals(selectors.get(key))) matches = false;
                }
                records.add(properties(in, version, zoom));
                if (version >= 20) varint(in);
                if (matches && pairs > specificity) { selected = i; specificity = pairs; }
            }
            float[] rgb = typed(resolve(27, selected, records, parent, base), 3);
            float[] rgba = typed(resolve(8, selected, records, parent, base), 4);
            Object alpha = resolve(26, selected, records, parent, base);
            // Purpose: preserve material35 separately from producer/global intensity.
            // Invocation: existing selected/parent resolver. Contract: float kind3,
            // absent -> 1, explicit zero -> no receiver. Verification: real road fixture.
            Object ssao = resolve(35, selected, records, parent, base);
            Object width = resolve(10, selected, records, parent, base);
            Object visibility = resolve(11, selected, records, parent, base);
            if (visibility != null && !(visibility instanceof Integer)) throw new IOException("Invalid DvMt visibility");
            if (width != null && (!(width instanceof Float) || !Float.isFinite((Float) width) || (Float) width < 0))
                throw new IOException("Invalid DvMt line width");
            if (ssao != null && (!(ssao instanceof Float) || !Float.isFinite((Float) ssao)))
                throw new IOException("Invalid DvMt SSAO intensity");
            if (alpha != null && !(alpha instanceof Float)) throw new IOException("Invalid DvMt alpha type");
            float[] factor = rgb != null ? new float[] {rgb[0], rgb[1], rgb[2], alpha == null ? 1f : (Float) alpha}
                    : rgba != null ? rgba : new float[] {1, 1, 1, 1};
            Object binding = resolve(1, selected, records, parent, base);
            if (binding != null && !(binding instanceof Integer)) throw new IOException("Invalid DvMt texture binding");
            int selectedTexture = binding == null ? -1 : (Integer) binding;
            int textures = in.get() & 255, format = 0;
            byte[] texture = null;
            for (int i = 0; i < textures; i++) {
                in.getInt(); int type = in.get() & 255; in.get();
                int size = varint(in);
                if (size > in.remaining()) throw new IOException("Truncated DvMt texture");
                if (i == selectedTexture) { texture = new byte[size]; in.get(texture); format = type; }
                else in.position(in.position() + size);
            }
            if (selectedTexture >= textures) throw new IOException("DvMt texture outside table");
            if (in.hasRemaining()) throw new IOException("Trailing DvMt data");
            for (float f : factor) if (!Float.isFinite(f)) throw new IOException("Nonfinite DvMt factor");
            return new DaVinciMaterial(factor, texture, format, ssao == null ? 1f : (Float) ssao, (Float) width,
                    visibility == null || (Integer) visibility != 0);
        } catch (java.nio.BufferUnderflowException | IllegalArgumentException bad) {
            throw new IOException("Malformed DvMt material", bad);
        }
    }

    private static float[] typed(Object value, int size) throws IOException {
        if (value == null) return null;
        if (!(value instanceof float[]) || ((float[]) value).length != size)
            throw new IOException("Invalid DvMt factor type");
        return (float[]) value;
    }

    private static Object resolve(int key, int selected, List<Map<Integer, Object>> records,
            int[] parents, Map<Integer, Object> base) throws IOException {
        for (int hops = 0; selected >= 0; selected = parents[selected], hops++) {
            if (hops >= records.size()) throw new IOException("DvMt parent cycle");
            Object value = records.get(selected).get(key);
            if (value != null) return value;
        }
        return base.get(key);
    }

    /** Purpose: retain the exact typed value only in its declared zoom interval.
     * Invocation: sheet/variant decode. Contract: unflagged values have no zoom limit;
     * ranged values use [start,end), with no first-range fallback outside coverage.
     * Verification: real crosswalk alpha26 becomes absent at17, preserving default1. */
    private static Map<Integer, Object> properties(ByteBuffer in, int version, float zoom) throws IOException {
        Map<Integer, Object> result = new HashMap<>();
        for (int n = in.getShort() & 65535; n > 0; n--) {
            int kind = in.get() & 255;
            int size = version >= 21 ? varint(in) : 0;
            if (kind >= 10) {
                if (version < 21) throw new IOException("Unknown unbounded DvMt property");
                in.position(Math.addExact(in.position(), size)); continue;
            }
            int key = in.get() & 255, flag = in.get() & 255;
            int ranges = flag == 0 ? 1 : in.get() & 255;
            for (int r = 0; r < ranges; r++) {
                int low = flag == 0 ? 0 : in.get() & 255;
                int high = flag == 0 ? 0 : in.get() & 255;
                Object value = value(in, kind);
                if (flag == 0 || zoom >= low && zoom < high) {
                    if (value != null) result.put(key, value);
                }
            }
        }
        return result;
    }

    private static Object value(ByteBuffer in, int kind) throws IOException {
        switch (kind) {
            case 0: case 7: {
                float[] color = new float[kind == 0 ? 4 : 3];
                for (int i = 0; i < color.length; i++) color[i] = (in.get() & 255) / 255f;
                return color;
            }
            case 1: case 4: return in.get() & 255;
            case 2: return in.getInt();
            case 3: return in.getFloat();
            case 5: in.position(in.position() + 8); return null;
            case 9: in.position(in.position() + 12); return null;
            case 6: case 8: {
                int count = in.get() & 255;
                in.position(in.position() + count * (kind == 6 ? 8 : 7)); return null;
            }
            default: throw new IOException("Unknown DvMt property kind");
        }
    }

    private static int varint(ByteBuffer in) throws IOException {
        int value = 0;
        for (int shift = 0; shift <= 28; shift += 7) {
            int b = in.get() & 255;
            if (shift == 28 && (b & 0xf8) != 0) throw new IOException("Oversized DvMt length");
            value |= (b & 127) << shift;
            if (b < 128) return value;
        }
        throw new IOException("Unterminated DvMt length");
    }
}
