package com.iosmaps.renderer.demo;

import java.util.List;

/** Purpose: call the shared C++ coverage selector from the native test viewport.
 * Invocation: TileStore.coverage after a successful native decode loaded the library.
 * Contract: arrays carry canonical XYZ triples; output has seven ints per draw:
 * request index, resident index, x0/y0/x1/y1/resolution in top-down source space.
 * No geometry crosses JNI; Java keeps strong references to each selected tile.
 * Verification: C++ adapter host tests and Java parse checks; Android JNI pending.
 */
final class NativeCoverage {
    private NativeCoverage() { }
    private static native int[] select(int[] requested, int[] resident);

    static int[] plan(List<TileKey> requested, List<TileKey> resident) {
        return select(pack(requested), pack(resident));
    }

    private static int[] pack(List<TileKey> keys) {
        int[] result = new int[Math.multiplyExact(keys.size(), 3)];
        for (int i = 0; i < keys.size(); i++) {
            TileKey key = keys.get(i);
            result[i * 3] = key.z;
            result[i * 3 + 1] = key.x;
            result[i * 3 + 2] = key.y;
        }
        return result;
    }
}
