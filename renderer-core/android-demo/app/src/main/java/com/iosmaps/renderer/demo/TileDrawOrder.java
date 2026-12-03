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
        Integer[] indices = new Integer[count];
        for (int i = 0; i < count; i++) indices[i] = i;
        Arrays.sort(indices, (a, b) -> Integer.compare(key.applyAsInt(a), key.applyAsInt(b)));
        int[] result = new int[count];
        for (int i = 0; i < count; i++) result[i] = indices[i];
        return result;
    }
}
