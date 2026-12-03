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
        // Claude 2026-12-03: one key call per element and no boxed Integer[] garbage. Packing (signed key << 32 | index)
        // orders by key, then by original index = exactly the previous stable sort, including key -1 (no order).
        long[] packed = new long[count];
        for (int i = 0; i < count; i++) packed[i] = ((long) key.applyAsInt(i) << 32) | i;
        Arrays.sort(packed);
        int[] result = new int[count];
        for (int i = 0; i < count; i++) result[i] = (int) packed[i];
        return result;
    }
}
