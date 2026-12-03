package com.iosmaps.renderer.demo;

import java.io.IOException;
import java.nio.BufferUnderflowException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;
import java.util.Map;

/**
 * Purpose: apply Apple's conditional colors, road widths, draw order and road-label eligibility to one matched feature.
 * Invocation: IosRoadStyles on tile workers, after its IRS2 matching graph selects a style.
 * Contract: IPC2/IPC3/IPC4 is tied to the exact IRS2 SHA-256; bounded arrays preserve inherited
 * source order and per-zoom property presence. No GL, UI, network or file writes.
 * Verification: decoded STYL/real-feature host comparison; Android runtime pending.
 */
final class IosPalette {
    private static final class Condition {
        int[] keys;
        int[][] values;
        final short[] mask = new short[24];
        final float[] inner = new float[24], half = new float[24], outer = new float[24];
        final byte[] onePoint = new byte[24];
        int widthMask;
        final int[] fill = new int[24], casing = new int[24], outerColor = new int[24];
        final byte[] order = new byte[24];
        final byte[] visible = new byte[24], text = new byte[24];
        final float[] rank = new float[24];

        boolean matches(Map<Integer, Integer> attrs) {
            for (int i = 0; i < keys.length; i++) {
                Integer value = attrs.get(keys[i]);
                if (value == null) return false;
                boolean found = false;
                for (int candidate : values[i]) if (candidate == value) { found = true; break; }
                if (!found) return false;
            }
            return true;
        }
    }

    // Purpose: retain PID403 outer-stroke colors with the existing palette.
    // Invocation: one worker load; renderer samples only when iOS appearance is ON.
    // Contract: IPC4 colors precede style offsets; older IPC2/3 assets remain transparent.
    // Visual: outer-only trails can remain visible with zero inner road width.
    // Verification: complete native-sheet comparison; real UI comparison pending.
    final int[] outerColors;
    private final int[] starts;
    private final short[] references;
    private final Condition[] conditions;

    boolean hasConditions(int style) { return starts[style] != starts[style + 1]; }

    IosPalette(byte[] bytes, int styles, byte[] roadDigest) throws IOException {
        ByteBuffer in = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
        try {
            int magic = in.getInt();
            boolean outerPalette = magic == 0x34435049;
            boolean extended = outerPalette || magic == 0x33435049;
            if (!extended && magic != 0x32435049) throw new IOException("Not an IPC2/IPC3/IPC4 palette");
            int count = in.getInt(), n = in.getInt(), refs = in.getInt();
            if (count != styles || n < 0 || n > 3418 || refs < 0 || refs >= (1 << 20))
                throw new IOException("Palette style counts differ");
            byte[] expected = new byte[32];
            in.get(expected);
            if (!MessageDigest.isEqual(expected, roadDigest))
                throw new IOException("Palette and IRS2 asset revisions differ");
            outerColors = new int[Math.multiplyExact(count, 24)];
            if (outerPalette) for (int i = 0; i < outerColors.length; i++) outerColors[i] = in.getInt();
            starts = new int[count + 1];
            for (int i = 0; i < starts.length; i++) {
                starts[i] = in.getInt();
                if (starts[i] < 0 || starts[i] > refs || (i > 0 && starts[i] < starts[i - 1]))
                    throw new IOException("Invalid palette style offset");
            }
            if (starts[count] != refs) throw new IOException("Incomplete palette references");
            references = new short[refs];
            for (int i = 0; i < refs; i++) {
                int id = in.getShort() & 0xffff;
                if (id >= n) throw new IOException("Invalid palette conditional reference");
                references[i] = (short) id;
            }
            conditions = new Condition[n];
            for (int i = 0; i < n; i++) {
                Condition c = new Condition();
                int clauses = in.get() & 0xff;
                if (clauses > 32) throw new IOException("Invalid palette condition count");
                c.keys = new int[clauses];
                c.values = new int[clauses][];
                for (int j = 0; j < clauses; j++) {
                    c.keys[j] = in.getInt();
                    int values = in.get() & 0xff;
                    if (values > 32) throw new IOException("Invalid palette value count");
                    c.values[j] = new int[values];
                    for (int k = 0; k < values; k++) c.values[j][k] = in.getShort() & 0xffff;
                }
                for (int z = 0; z < 24; z++) {
                    c.mask[z] = extended ? in.getShort() : (short) (in.get() & 0xff);
                    if ((c.mask[z] & ~(outerPalette ? 2047 : extended ? 1023 : 63)) != 0)
                        throw new IOException("Invalid palette property mask");
                    c.fill[z] = in.getInt(); c.casing[z] = in.getInt(); c.order[z] = in.get();
                    c.visible[z] = in.get(); c.text[z] = in.get(); c.rank[z] = in.getFloat();
                    if ((c.mask[z] & 64) != 0) c.inner[z] = in.getFloat();
                    if ((c.mask[z] & 128) != 0) c.half[z] = in.getFloat();
                    if ((c.mask[z] & 512) != 0) c.outer[z] = in.getFloat();
                    if ((c.mask[z] & 256) != 0) c.onePoint[z] = in.get();
                    if ((c.mask[z] & 1024) != 0) c.outerColor[z] = in.getInt();
                    c.widthMask |= c.mask[z] & 960;
                    if (!Float.isFinite(c.inner[z]) || !Float.isFinite(c.half[z])
                            || !Float.isFinite(c.outer[z]) || (c.onePoint[z] & ~1) != 0) throw new IOException("Invalid conditional width");
                    if ((c.visible[z] & ~1) != 0 || (c.text[z] & ~1) != 0
                            || !Float.isFinite(c.rank[z]) || c.rank[z] < 0 || c.rank[z] > 252)
                        throw new IOException("Invalid label style value");
                }
                conditions[i] = c;
            }
            if (in.hasRemaining()) throw new IOException("Trailing palette data");
        } catch (BufferUnderflowException bad) {
            throw new IOException("Truncated palette data", bad);
        }
    }

    // Purpose: resolve only the conditions inherited by this style and matched by all attributes.
    // Invocation: one feature group on the tile worker, never per GL frame.
    // Contract: later matching conditionals override earlier ones only where a PID is present.
    // Verification: compare all captured feature/zoom values with resolve_feature; device pending.
    boolean apply(int style, Map<Integer, Integer> attrs, int[] fill, int[] casing, int[] outerColor, byte[] order) {
        boolean matched = false;
        for (int i = starts[style]; i < starts[style + 1]; i++) {
            Condition c = conditions[references[i] & 0xffff];
            if (!c.matches(attrs)) continue;
            matched = true;
            for (int z = 0; z < 24; z++) {
                int mask = c.mask[z] & 0xffff;
                if ((mask & 1) != 0) fill[z] = c.fill[z];
                if ((mask & 2) != 0) casing[z] = c.casing[z];
                if ((mask & 4) != 0) order[z] = c.order[z];
                if ((mask & 1024) != 0) outerColor[z] = c.outerColor[z];
            }
        }
        return matched;
    }

    // Purpose: avoid allocating width curves for features without a matching width override.
    // Invocation: IosRoadStyles.variant on the existing tile worker, including decoded-cache reloads.
    // Contract: reuse the exact inherited conditions and matcher; presence bits distinguish zero from absent.
    // Visual: widths change only in the iOS appearance branch. Verification: IPC3 source reconciliation;
    // Android compilation and actual on/off pixels are checked separately.
    boolean hasWidthOverrides(int style, Map<Integer, Integer> attrs) {
        for (int i = starts[style]; i < starts[style + 1]; i++) {
            Condition c = conditions[references[i] & 0xffff];
            if (c.widthMask != 0 && c.matches(attrs)) return true;
        }
        return false;
    }

    // Purpose: apply PID94 inner, PID97 casing half-width, PID404 outer and PID105 one-point curves.
    // Invocation: worker-side feature variant creation after hasWidthOverrides; never GL/UI work.
    // Contract: later matching source conditions win only for present properties at that zoom.
    // Verification: all exported rows compared with the unchanged native-style compiler; UI pending.
    void applyWidths(int style, Map<Integer, Integer> attrs, float[] inner, float[] half, float[] outer, byte[] onePoint) {
        for (int i = starts[style]; i < starts[style + 1]; i++) {
            Condition c = conditions[references[i] & 0xffff];
            if (c.widthMask == 0 || !c.matches(attrs)) continue;
            for (int z = 0; z < 24; z++) {
                int mask = c.mask[z] & 0xffff;
                if ((mask & 64) != 0) inner[z] = c.inner[z];
                if ((mask & 128) != 0) half[z] = c.half[z];
                if ((mask & 256) != 0) onePoint[z] = c.onePoint[z];
                if ((mask & 512) != 0) outer[z] = c.outer[z];
            }
        }
    }

    // Purpose: resolve native road-text zoom bounds using the same ordered conditional owner as colors.
    // Invocation: tile worker after IRS2 matching; copied bounds survive decoded-tile persistence.
    // Contract: getZoomRange scans PID91/PID123 separately; native line knobs intersect both intervals
    // and floor the lower bound by PID120. 252 means no enabled zoom or an unbounded upper end.
    // Visual: street names stop appearing outside their own style interval; no global pitch cutoff.
    // Verification: retained native predicates/knobs and real STYL host comparison; phone UI unverified.
    float[] labelBounds(int style, Map<Integer, Integer> attrs, int visible, int text, float rank) {
        for (int i = starts[style]; i < starts[style + 1]; i++) {
            Condition c = conditions[references[i] & 0xffff];
            if (!c.matches(attrs)) continue;
            for (int z = 0; z < 24; z++) {
                int bit = 1 << z, mask = c.mask[z] & 0xffff;
                if ((mask & 8) != 0) visible = (visible & ~bit) | (c.visible[z] << z);
                if ((mask & 16) != 0) text = (text & ~bit) | (c.text[z] << z);
            }
        }
        return new float[] {Math.max(rank, Math.max(firstZoom(visible), firstZoom(text))),
                Math.min(endZoom(visible), endZoom(text))};
    }

    // Purpose: resolve PID120 in the native line component query, separate from base visibility predicates.
    // Invocation: IosRoadStyles.labelBounds with component0/non-alternate attributes on the tile worker.
    // Contract: same conditional order and invariant rank validation as the generated base values.
    // Verification: retained styleQueryForComponent/prepareStyleGroup owners; real-sheet host comparison.
    float labelRank(int style, Map<Integer, Integer> attrs, float rank) {
        for (int i = starts[style]; i < starts[style + 1]; i++) {
            Condition c = conditions[references[i] & 0xffff];
            if ((c.mask[0] & 32) != 0 && c.matches(attrs)) rank = c.rank[0];
        }
        return rank;
    }

    private static int firstZoom(int mask) { return mask == 0 ? 252 : Integer.numberOfTrailingZeros(mask); }
    private static int endZoom(int mask) {
        return mask == 0 || (mask & (1 << 23)) != 0 ? 252 : 32 - Integer.numberOfLeadingZeros(mask);
    }
}
