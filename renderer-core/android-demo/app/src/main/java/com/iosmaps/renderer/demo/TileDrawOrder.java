package com.iosmaps.renderer.demo;

import java.util.Arrays;
import java.util.function.IntUnaryOperator;

/** Purpose: retain stable primitive draw indices instead of cloning geometry groups each frame.
 * Invocation: resident tile order cache rebuild on exact style/zoom change.
 * Contract: equal keys retain source order; returned indices hold no decoded geometry references.
 * Verification: compare against the original stable object-array sort on real style keys.
 */
final class TileDrawOrder {
    static int[] sorted(int count, IntUnaryOperator key) {
        // Primitive stable sort (Claude 2026-12-08, Codex frame-drop plan B3): pack (long) key << 32 | index into a
        // long and sort ascending (signed key in the high half keeps -1 < 0 < 255; the non-negative index in the low
        // half keeps equal keys in source order), exactly like the boxed stable sort below, without boxing or a
        // comparator lambda per compare. Hook TESTAPP_ORDER_PRIMITIVE (1 on, 0 old).
        if (com.iosmaps.rea.flyover.FlyoverRules.INSTANCE.dbl("TESTAPP_ORDER_PRIMITIVE", 1d) >= 0.5) {
            long[] packed = new long[count];
            for (int i = 0; i < count; i++) packed[i] = ((long) key.applyAsInt(i) << 32) | i;
            Arrays.sort(packed);
            int[] result = new int[count];
            for (int i = 0; i < count; i++) result[i] = (int) (packed[i] & 0xffffffffL);
            return result;
        }
        Integer[] indices = new Integer[count];
        for (int i = 0; i < count; i++) indices[i] = i;
        Arrays.sort(indices, (a, b) -> Integer.compare(key.applyAsInt(a), key.applyAsInt(b)));
        int[] result = new int[count];
        for (int i = 0; i < count; i++) result[i] = indices[i];
        return result;
    }
}
