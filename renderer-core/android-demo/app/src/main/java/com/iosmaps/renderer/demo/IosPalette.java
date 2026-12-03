package com.iosmaps.renderer.demo;

import java.io.IOException;
import java.nio.BufferUnderflowException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;
import java.util.Map;

/**
 * Purpose: apply Apple's conditional colors, draw order and road-label eligibility to one matched feature.
 * Invocation: IosRoadStyles on tile workers, after its IRS2 matching graph selects a style.
 * Contract: IPC2 is tied to the exact IRS2 SHA-256; bounded arrays preserve inherited
 * source order and per-zoom property presence. No GL, UI, network or file writes.
 * Verification: decoded STYL/real-feature host comparison; Android runtime pending.
 */
final class IosPalette {
    private static final class Condition {
        int[] keys;
        int[][] values;
        final byte[] mask = new byte[24];
        final int[] fill = new int[24], casing = new int[24];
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

    private final int[] starts;
    private final short[] references;
    private final Condition[] conditions;

    boolean hasConditions(int style) { return starts[style] != starts[style + 1]; }

    IosPalette(byte[] bytes, int styles, byte[] roadDigest) throws IOException {
        ByteBuffer in = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
        try {
            if (in.getInt() != 0x32435049) throw new IOException("Not an IPC2 palette");
            int count = in.getInt(), n = in.getInt(), refs = in.getInt();
            if (count != styles || n < 0 || n > 3418 || refs < 0 || refs >= (1 << 20))
                throw new IOException("Palette style counts differ");
            byte[] expected = new byte[32];
            in.get(expected);
            if (!MessageDigest.isEqual(expected, roadDigest))
                throw new IOException("Palette and IRS2 asset revisions differ");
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
                    c.mask[z] = in.get();
                    if ((c.mask[z] & ~63) != 0) throw new IOException("Invalid palette property mask");
                    c.fill[z] = in.getInt(); c.casing[z] = in.getInt(); c.order[z] = in.get();
                    c.visible[z] = in.get(); c.text[z] = in.get(); c.rank[z] = in.getFloat();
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
    boolean apply(int style, Map<Integer, Integer> attrs, int[] fill, int[] casing, byte[] order) {
        boolean matched = false;
        for (int i = starts[style]; i < starts[style + 1]; i++) {
            Condition c = conditions[references[i] & 0xffff];
            if (!c.matches(attrs)) continue;
            matched = true;
            for (int z = 0; z < 24; z++) {
                int mask = c.mask[z] & 0xff;
                if ((mask & 1) != 0) fill[z] = c.fill[z];
                if ((mask & 2) != 0) casing[z] = c.casing[z];
                if ((mask & 4) != 0) order[z] = c.order[z];
            }
        }
        return matched;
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
                int bit = 1 << z, mask = c.mask[z] & 0xff;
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


    /**
     * Purpose: retain stylesheet width overrides independently of the IPC2 color/label asset.
     * Invocation: IosRoadStyles loads IWA1 on the tile worker, then resolves each road's attributes.
     * Contract: exact IRS2 digest, bounded arrays, all-clause matching and ordered present-only writes.
     * Visual: road fill/casing widths use the original feature's zoom curves; existing engines stay.
     * Verification: every source field roundtripped; real fixture comparisons passed; device UI pending.
     */
    static final class WidthTable {
        private static final class WidthCondition {
            final Condition predicate = new Condition();
            final byte[] mask = new byte[24], thin = new byte[24];
            final float[] inner = new float[24], casing = new float[24], outer = new float[24];
        }
        private final int[] starts;
        private final short[] references;
        private final WidthCondition[] conditions;

        WidthTable(byte[] bytes, int styles, byte[] roadDigest) throws IOException {
            ByteBuffer in = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
            try {
                if (in.getInt() != 0x31415749) throw new IOException("Not an IWA1 width asset");
                int count = in.getInt(), n = in.getInt(), refs = in.getInt();
                if (count != styles || n < 0 || n > 3418 || refs < 0 || refs >= (1 << 20))
                    throw new IOException("Width style counts differ");
                byte[] expected = new byte[32]; in.get(expected);
                if (!MessageDigest.isEqual(expected, roadDigest))
                    throw new IOException("Width and IRS2 revisions differ");
                starts = new int[count + 1];
                for (int i = 0; i < starts.length; i++) {
                    starts[i] = in.getInt();
                    if (starts[i] < 0 || starts[i] > refs || (i > 0 && starts[i] < starts[i - 1]))
                        throw new IOException("Invalid width style offset");
                }
                if (starts[0] != 0 || starts[count] != refs)
                    throw new IOException("Incomplete width references");
                references = new short[refs];
                for (int i = 0; i < refs; i++) {
                    int id = in.getShort() & 0xffff;
                    if (id >= n) throw new IOException("Invalid width conditional reference");
                    references[i] = (short) id;
                }
                conditions = new WidthCondition[n];
                for (int i = 0; i < n; i++) {
                    WidthCondition c = new WidthCondition();
                    int clauses = in.get() & 0xff;
                    if (clauses > 32) throw new IOException("Invalid width condition count");
                    c.predicate.keys = new int[clauses];
                    c.predicate.values = new int[clauses][];
                    for (int j = 0; j < clauses; j++) {
                        c.predicate.keys[j] = in.getInt();
                        int values = in.get() & 0xff;
                        if (values > 32) throw new IOException("Invalid width condition values");
                        c.predicate.values[j] = new int[values];
                        for (int k = 0; k < values; k++) c.predicate.values[j][k] = in.getShort() & 0xffff;
                    }
                    for (int z = 0; z < 24; z++) {
                        c.mask[z] = in.get();
                        c.inner[z] = in.getFloat(); c.casing[z] = in.getFloat(); c.outer[z] = in.getFloat();
                        c.thin[z] = in.get();
                        if ((c.mask[z] & ~15) != 0 || (c.thin[z] & ~1) != 0
                                || !Float.isFinite(c.inner[z]) || !Float.isFinite(c.casing[z])
                                || !Float.isFinite(c.outer[z]))
                            throw new IOException("Invalid width style value");
                    }
                    conditions[i] = c;
                }
                if (in.hasRemaining()) throw new IOException("Trailing width style data");
            } catch (BufferUnderflowException bad) {
                throw new IOException("Truncated width style data", bad);
            }
        }

        boolean hasConditions(int style) { return starts[style] != starts[style + 1]; }

        // Purpose: resolve width overrides once per immutable feature group on the tile worker.
        // Invocation: IosRoadStyles.variant, including decoded-cache reconstruction.
        // Contract: reuse Condition.matches; absent fields preserve base values and explicit zero overrides.
        // Verification: source resolver compared across 63 matched real attribute sets and 24 zooms.
        IosRoadStyles.WidthVariant apply(int style, Map<Integer, Integer> attrs,
                float[] inner, float[] casing, float[] outer, byte[] thin) {
            IosRoadStyles.WidthVariant result = null;
            for (int i = starts[style]; i < starts[style + 1]; i++) {
                WidthCondition c = conditions[references[i] & 0xffff];
                if (!c.predicate.matches(attrs)) continue;
                if (result == null) result = new IosRoadStyles.WidthVariant(style, inner, casing, outer, thin);
                for (int z = 0; z < 24; z++) {
                    int mask = c.mask[z] & 0xff;
                    if ((mask & 1) != 0) result.inner[z] = c.inner[z];
                    if ((mask & 2) != 0) result.casing[z] = c.casing[z];
                    if ((mask & 4) != 0) result.outer[z] = c.outer[z];
                    if ((mask & 8) != 0) result.thin[z] = c.thin[z];
                }
            }
            return result;
        }
    }

    private static int firstZoom(int mask) { return mask == 0 ? 252 : Integer.numberOfTrailingZeros(mask); }
    private static int endZoom(int mask) {
        return mask == 0 || (mask & (1 << 23)) != 0 ? 252 : 32 - Integer.numberOfLeadingZeros(mask);
    }
}
